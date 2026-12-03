// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <fmt/format.h>
#include "common/adaptive_mutex.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/error.h"
#include "common/multi_level_page_table.h"
#include "common/signal_context.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "core/signals.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

#ifndef _WIN64
#include <sys/mman.h>
#include "common/adaptive_mutex.h"
#else
#include <windows.h>
#endif

#ifdef __linux__
#include <thread>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#else
#include "common/spin_lock.h"
#endif

namespace VideoCore {

struct PageManager::Impl {
    struct PageState {
        u8 num_write_watchers;
        u8 num_read_watchers;

        Core::MemoryPermission WritePerm() const noexcept {
            return num_write_watchers == 0 ? Core::MemoryPermission::Write
                                           : Core::MemoryPermission::None;
        }

        Core::MemoryPermission ReadPerm() const noexcept {
            return num_read_watchers == 0 ? Core::MemoryPermission::Read
                                          : Core::MemoryPermission::None;
        }

        Core::MemoryPermission Perms() const noexcept {
            return ReadPerm() | WritePerm();
        }

        template <bool is_read>
        u8 GetPage() const {
            if constexpr (is_read) {
                return num_read_watchers;
            } else {
                return num_write_watchers;
            }
        }

        constexpr Core::MemoryPermission Update(PageOp write_op, bool update_write = true,
                                                PageOp read_op = PageOp::None,
                                                bool update_read = false) {
            if (update_read) {
                if (read_op == PageOp::Track) {
                    ASSERT_MSG(num_read_watchers == 0, "Too many watchers");
                } else if (read_op == PageOp::Untrack) {
                    ASSERT_MSG(num_read_watchers > 0, "Not enough watchers");
                }
                num_read_watchers += std::to_underlying(read_op);
            }
            if (update_write) {
                if (write_op == PageOp::Track) {
                    ASSERT_MSG(num_write_watchers < 255, "Too many watchers");
                } else if (write_op == PageOp::Untrack) {
                    ASSERT_MSG(num_write_watchers > 0, "Not enough watchers");
                }
                num_write_watchers += std::to_underlying(write_op);
            }
            return Perms();
        }
    };

    // test: one change of a page's write watcher count
    struct DbgEvent {
        u64 a;     // image: guest address; buffer tracker: address of the request
        u32 b;     // image: uid; buffer tracker: size of the request
        u32 seq;   // number of the PageManager call that made it, 0 = none
        u32 tick;
        u32 frame;
        u8 tag;    // index in dbg_names
        u8 ctx;    // index in dbg_names
        u8 thread; // index in dbg_threads
        u8 kind;   // DbgWatchOwner::kind
        s8 op;     // +1 track, -1 untrack
        u8 after;  // write watchers of the page after it
        u8 mapped; // the page was inside the GPU mapped ranges
        u8 pad;
    };

    // test: the last changes of a page's write watcher count
    struct DbgPageLog {
        std::array<DbgEvent, 4> events;
        u32 num; // changes ever recorded
    };

    // test: a map or an unmap of GPU memory
    struct DbgRangeOp {
        VAddr addr;
        u64 size;
        std::array<u32, 4> seq;
        u64 order; // dbg_watch_order of an unmap
        u32 tick;
        u32 frame;
        u8 thread;
        bool is_map;
    };

    static constexpr size_t ADDRESS_BITS = 40;
    static constexpr size_t NUM_ADDRESS_PAGES = 1ULL << (40 - PM_PAGE_BITS);
    static constexpr size_t NUM_ADDRESS_LOCKS = NUM_ADDRESS_PAGES / NUM_REGION_PAGES;
    inline static Vulkan::Rasterizer* rasterizer;

    Impl() = default;
    virtual ~Impl() = default;

    virtual void OnMap(VAddr address, size_t size) {
        // No-op
        EnsurePages(address, address + size);
    }

    virtual void OnUnmap(VAddr address, size_t size) {
        // No-op
    }

    virtual void Protect(VAddr address, size_t size, Core::MemoryPermission perms) = 0;

    void ProtectMapped(VAddr address, size_t size, Core::MemoryPermission perms) {
        rasterizer->ForEachMappedRangeInRange(address, size, [&](const auto& range) {
            Protect(range.lower(), range.upper() - range.lower(), perms);
        });
    }

    void EnsurePages(VAddr begin, VAddr end) {
        end = std::min(end, VAddr{1} << ADDRESS_BITS) - 1;
        const size_t start_page = begin >> PM_PAGE_BITS;
        const size_t end_page = end >> PM_PAGE_BITS;
        cached_pages.reserve(start_page, end_page);
        locks.reserve(start_page, end_page);
    }

    // test: bytes of the range inside the GPU mapped ranges, first address outside them
    u64 DbgMappedBytes(VAddr addr, u64 size, VAddr* hole) {
        u64 mapped = 0;
        VAddr next = addr;
        VAddr first_hole = 0;
        rasterizer->ForEachMappedRangeInRange(addr, size, [&](const auto& range) {
            if (first_hole == 0 && range.lower() > next) {
                first_hole = next;
            }
            mapped += range.upper() - range.lower();
            next = range.upper();
        });
        if (first_hole == 0 && next < addr + size) {
            first_hole = next;
        }
        if (hole) {
            *hole = first_hole;
        }
        return mapped;
    }

    // test: the buffer tracker protecting pages outside the GPU mapped ranges, who asked for
    // it and the last unmap of the first of those pages
    void DbgBufferTrack(VAddr addr, u64 size, u64 pages, const DbgEvent& ev) {
        static std::atomic<u32> lines{0};
        if (lines >= 200 || rasterizer->IsMapped(addr, size)) {
            return;
        }
        ++lines;
        VAddr hole = 0;
        const u64 mapped = DbgMappedBytes(addr, size, &hole);
        VideoCore::TextureCache::DbgUnmap unmap{};
        rasterizer->GetTextureCache().DbgLastUnmap(addr, size, &unmap);
        const DbgWatchOwner owner = dbg_watch_owner;
        DbgRangeOp last_unmap{};
        DbgLastRangeOp(false, hole, &last_unmap);
        // queued=before: the submit the GPU thread is running was made before that unmap
        const u64 submit = dbg_watch_submit;
        const char* queued = "?";
        if (submit != 0 && last_unmap.order != 0) {
            queued = submit < last_unmap.order ? "before" : "after";
        }
        fmt::print(stderr,
                   "STALETRACK tag=buffer track={:x}+{:x} pages={} mapped={:x}/{:x} hole={:x} "
                   "unmap={:x}+{:x}@{} remapped={} fn={} ctx={} thr={}#{} req={:x}+{:x} seq={} "
                   "tick={} frame={} when={} uwin={}/{}/{}/{} utick={} uframe={} uthr={}#{} "
                   "sub={} usub={} queued={}\n",
                   addr, size, pages, mapped, size, hole, unmap.addr, unmap.size, unmap.tick,
                   unmap.remapped, DbgName(ev.tag), DbgName(ev.ctx), DbgThreadName(ev.thread),
                   static_cast<u32>(ev.thread), owner.a, owner.b, ev.seq, ev.tick, ev.frame,
                   DbgWhen(ev.seq, last_unmap), last_unmap.seq[0], last_unmap.seq[1],
                   last_unmap.seq[2], last_unmap.seq[3], last_unmap.tick, last_unmap.frame,
                   DbgThreadName(last_unmap.thread), static_cast<u32>(last_unmap.thread), submit,
                   last_unmap.order, queued);
    }

    // test: number of a tag, by the address of its literal
    u8 DbgIntern(const char* name) {
        for (u32 i = 0; i + 1 < dbg_names.size(); ++i) {
            const char* cur = dbg_names[i].load(std::memory_order_acquire);
            if (cur == name) {
                return static_cast<u8>(i);
            }
            if (!cur) {
                const char* expected = nullptr;
                if (dbg_names[i].compare_exchange_strong(expected, name) || expected == name) {
                    return static_cast<u8>(i);
                }
            }
        }
        return static_cast<u8>(dbg_names.size() - 1);
    }

    const char* DbgName(u8 id) {
        const char* name =
            id < dbg_names.size() ? dbg_names[id].load(std::memory_order_acquire) : nullptr;
        return name ? name : "?";
    }

    // test: number of the calling thread, its name is kept at the first call
    u8 DbgThread() {
        static thread_local s32 id = -1;
        if (id < 0) {
            const u32 slot = dbg_num_threads.fetch_add(1);
            if (slot >= dbg_threads.size() - 1) {
                // Too many threads: they share the last slot, its name stays empty.
                id = static_cast<s32>(dbg_threads.size() - 1);
                return static_cast<u8>(id);
            }
            const std::string name = Common::GetCurrentThreadName();
            auto& out = dbg_threads[slot];
            size_t len = 0;
            for (; len < name.size() && len + 1 < out.size(); ++len) {
                const char c = name[len];
                out[len] = (c <= ' ' || c == ',' || c == ';' || c > '~') ? '_' : c;
            }
            out[len] = 0;
            id = static_cast<s32>(slot);
        }
        return static_cast<u8>(id);
    }

    const char* DbgThreadName(u8 id) const {
        return dbg_threads[id][0] ? dbg_threads[id].data() : "?";
    }

    static const char* DbgKind(u8 kind) {
        return kind == 1 ? "image" : kind == 2 ? "buffer" : "other";
    }

    // test: the fields that all the pages of one call share
    DbgEvent DbgBeginCall(PageOp op) {
        const DbgWatchOwner owner = dbg_watch_owner;
        DbgEvent ev{};
        ev.a = owner.a;
        ev.b = static_cast<u32>(owner.b);
        ev.seq = ++dbg_seq;
        ev.tick = static_cast<u32>(rasterizer->GetScheduler().CurrentTick());
        ev.frame = DebugState.GetFrameNum();
        ev.tag = DbgIntern(owner.tag);
        ev.ctx = DbgIntern(dbg_watch_ctx);
        ev.thread = DbgThread();
        ev.kind = owner.kind;
        ev.op = static_cast<s8>(op);
        return ev;
    }

    // test: whether the page is inside the GPU mapped ranges, one lookup per mapped run
    bool DbgPageMapped(u64 page, u64& run_end) {
        if (page < run_end) {
            return true;
        }
        const u64 bytes = rasterizer->MappedSize(page << PM_PAGE_BITS, 1ULL << ADDRESS_BITS);
        run_end = page + (bytes >> PM_PAGE_BITS);
        return page < run_end;
    }

    // test: appends to the page's ring, with the page lock held
    void DbgRecord(u64 page, DbgEvent ev, u8 after, bool mapped) {
        dbg_logs.reserve(page, page);
        DbgPageLog* log = dbg_logs.find(page);
        ev.after = after;
        ev.mapped = mapped;
        log->events[log->num++ % log->events.size()] = ev;
    }

    void DbgNoteRange(bool is_map, VAddr addr, u64 size, const std::array<u32, 4>& seq, u64 order,
                      s32 thread) {
        DbgRangeOp op{};
        op.addr = addr;
        op.size = size;
        op.seq = seq;
        op.order = order;
        op.tick = static_cast<u32>(rasterizer->GetScheduler().CurrentTick());
        op.frame = DebugState.GetFrameNum();
        op.thread = thread < 0 ? DbgThread() : static_cast<u8>(thread);
        op.is_map = is_map;
        std::scoped_lock lk{dbg_ops_mutex};
        dbg_ops[dbg_num_ops++ % dbg_ops.size()] = op;
    }

    // test: the last map or unmap that covers the address, false if the ring holds none
    bool DbgLastRangeOp(bool is_map, VAddr addr, DbgRangeOp* out) {
        std::scoped_lock lk{dbg_ops_mutex};
        const u64 count = std::min<u64>(dbg_num_ops, dbg_ops.size());
        for (u64 i = 1; i <= count; ++i) {
            const DbgRangeOp& op = dbg_ops[(dbg_num_ops - i) % dbg_ops.size()];
            if (op.is_map == is_map && op.addr <= addr && addr < op.addr + op.size) {
                *out = op;
                return true;
            }
        }
        return false;
    }

    // test: the step of an unmap a watcher update falls in: before it began, while the buffer
    // cache ran, while the texture cache ran on the GPU thread, until the range left the
    // mapped ranges, after it
    static const char* DbgWhen(u32 seq, const DbgRangeOp& unmap) {
        if (seq == 0 || unmap.size == 0) {
            return "?";
        }
        if (seq <= unmap.seq[0]) {
            return "before";
        }
        if (seq <= unmap.seq[1]) {
            return "buffer";
        }
        if (seq <= unmap.seq[2]) {
            return "texture";
        }
        if (seq <= unmap.seq[3]) {
            return "erase";
        }
        return "after";
    }

    // test: an untrack releases the last track of the same owner
    static bool DbgSameOwner(const DbgEvent& track, const DbgEvent& untrack) {
        if (track.kind != untrack.kind) {
            return false;
        }
        // The buffer tracker is one owner per page, an image is its address and uid.
        return track.kind != 1 || (track.a == untrack.a && track.b == untrack.b);
    }

    std::string DbgFormatEvent(const DbgEvent& ev) {
        return fmt::format("{}{},{},{}/{},{}#{},{},{},{:x},{:x},m{},n{}", ev.op > 0 ? '+' : '-',
                           ev.seq, DbgKind(ev.kind), DbgName(ev.tag), DbgName(ev.ctx),
                           DbgThreadName(ev.thread), static_cast<u32>(ev.thread), ev.tick, ev.frame,
                           ev.a, ev.b, static_cast<u32>(ev.mapped), static_cast<u32>(ev.after));
    }

    // test: WATCHOWNER, one line per owner that still holds write watchers on the range
    void DbgWatchOwners(bool is_map, VAddr addr, u64 size) {
        static constexpr u32 MAX_LINES = 1500; // for the maps and for the unmaps
        static constexpr u32 MAX_GROUPS = 6;   // owners shown per map or unmap
        static std::array<std::atomic<u32>, 2> lines{};
        if (lines[is_map] >= MAX_LINES) {
            return;
        }

        // The pages whose watcher was taken by the same function, entry point and thread
        // (and image), in one call or in several.
        struct Group {
            DbgEvent owner; // of the first page; seq 0: taken before the events its ring holds
            DbgPageLog log; // ring of the first page
            u64 first;
            u64 last;
            u32 pages;
            u32 mapped; // pages that were GPU mapped when the watcher was taken
            u32 calls;
            u32 seq_min;
            u32 seq_max;
            u32 seq_last;
            u32 watchers; // of the first page
        };
        std::array<Group, MAX_GROUPS> groups{};
        u32 num_groups = 0;
        u32 dropped = 0;
        u32 watched = 0;
        const auto same = [](const DbgEvent& l, const DbgEvent& r) {
            if (l.seq == 0 || r.seq == 0) {
                return l.seq == r.seq;
            }
            return l.kind == r.kind && l.tag == r.tag && l.ctx == r.ctx && l.thread == r.thread &&
                   (l.kind != 1 || (l.a == r.a && l.b == r.b));
        };
        const auto add = [&](const DbgEvent& owner, u64 page, u32 watchers,
                             const DbgPageLog& log) {
            for (u32 i = 0; i < num_groups; ++i) {
                Group& group = groups[i];
                if (!same(group.owner, owner)) {
                    continue;
                }
                ++group.pages;
                group.mapped += owner.mapped;
                group.calls += owner.seq != group.seq_last;
                group.seq_last = owner.seq;
                group.seq_min = std::min(group.seq_min, owner.seq);
                group.seq_max = std::max(group.seq_max, owner.seq);
                group.last = page;
                return;
            }
            if (num_groups == MAX_GROUPS) {
                ++dropped;
                return;
            }
            groups[num_groups++] = Group{owner, log, page, page, 1, owner.mapped, 1, owner.seq,
                                         owner.seq, owner.seq, watchers};
        };

        const u64 page_start = addr >> PM_PAGE_BITS;
        const u64 page_end =
            std::min<u64>(Common::DivCeil(addr + size, PM_PAGE_SIZE), NUM_ADDRESS_PAGES);
        for (u64 page = page_start; page < page_end; ++page) {
            const PageState* state = cached_pages.find(page);
            if (!state || state->num_write_watchers == 0) {
                continue;
            }
            DbgPageLog log{};
            locks[page].lock();
            const u32 watchers = state->num_write_watchers;
            if (const DbgPageLog* page_log = dbg_logs.find(page)) {
                log = *page_log;
            }
            locks[page].unlock();
            if (watchers == 0) {
                continue;
            }
            ++watched;

            // Tracks of the ring that no later untrack of the same owner released.
            std::array<DbgEvent, 4> held{};
            u32 num_held = 0;
            const u32 num_events = static_cast<u32>(log.events.size());
            const u32 count = std::min(log.num, num_events);
            for (u32 i = 0; i < count; ++i) {
                const DbgEvent& ev = log.events[(log.num - count + i) % num_events];
                if (ev.op > 0) {
                    held[num_held++] = ev;
                    continue;
                }
                for (u32 j = num_held; j-- > 0;) {
                    if (DbgSameOwner(held[j], ev)) {
                        std::copy(held.begin() + j + 1, held.begin() + num_held, held.begin() + j);
                        --num_held;
                        break;
                    }
                }
            }
            // The newest of them hold the page, the watchers they do not explain are older.
            const u32 known = std::min(num_held, watchers);
            for (u32 i = num_held - known; i < num_held; ++i) {
                add(held[i], page, watchers, log);
            }
            if (known < watchers) {
                add(DbgEvent{}, page, watchers, log);
            }
        }
        if (watched == 0) {
            return;
        }

        const u32 seq = dbg_seq.load();
        const u64 tick = rasterizer->GetScheduler().CurrentTick();
        const u32 frame = DebugState.GetFrameNum();
        const u8 thread = DbgThread();
        for (u32 i = 0; i < num_groups; ++i) {
            if (lines[is_map]++ >= MAX_LINES) {
                return;
            }
            const Group& group = groups[i];
            const DbgEvent& owner = group.owner;
            const bool lost = owner.seq == 0;
            const VAddr first = group.first << PM_PAGE_BITS;
            DbgRangeOp last_unmap{};
            DbgRangeOp last_map{};
            DbgLastRangeOp(false, first, &last_unmap);
            DbgLastRangeOp(true, first, &last_map);

            std::string hist;
            const u32 num_events = static_cast<u32>(group.log.events.size());
            const u32 count = std::min(group.log.num, num_events);
            for (u32 n = 0; n < count; ++n) {
                if (n != 0) {
                    hist += ';';
                }
                hist += DbgFormatEvent(group.log.events[(group.log.num - count + n) % num_events]);
            }

            fmt::print(stderr,
                       "WATCHOWNER at={} range={:x}+{:x} seq={} tick={} frame={} thr={}#{} "
                       "watched={} own={} tag={} ctx={} othr={}#{} a={:x} b={:x} oseq={} "
                       "oseqmax={} when={}/{} calls={} otick={} oframe={} omapped={} pages={} "
                       "first={:x} last={:x} w={} events={} unmap={:x}+{:x}@{}/{}/{}/{} "
                       "uthr={}#{} map={:x}+{:x}@{} more={} hist={}\n",
                       is_map ? "map" : "unmap", addr, size, seq, tick, frame,
                       DbgThreadName(thread), static_cast<u32>(thread), watched,
                       lost ? "lost" : DbgKind(owner.kind), lost ? "?" : DbgName(owner.tag),
                       lost ? "?" : DbgName(owner.ctx),
                       lost ? "?" : DbgThreadName(owner.thread),
                       static_cast<u32>(owner.thread), owner.a, owner.b, group.seq_min,
                       group.seq_max, DbgWhen(group.seq_min, last_unmap),
                       DbgWhen(group.seq_max, last_unmap), group.calls, owner.tick, owner.frame,
                       group.mapped, group.pages, first, group.last << PM_PAGE_BITS, group.watchers,
                       group.log.num, last_unmap.addr, last_unmap.size, last_unmap.seq[0],
                       last_unmap.seq[1], last_unmap.seq[2], last_unmap.seq[3],
                       DbgThreadName(last_unmap.thread), static_cast<u32>(last_unmap.thread),
                       last_map.addr, last_map.size, last_map.seq[0], dropped, hist);
        }
    }

    void UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) {
        const u64 page_start = addr >> PM_PAGE_BITS;
        const u64 page_end = Common::DivCeil(addr + size, PM_PAGE_SIZE);

        Core::MemoryPermission perms{};
        u64 range_begin = page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;

        const auto release_pending = [&] {
            if (range_pages > 0) {
                ProtectMapped(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS, perms);
                range_pages = 0;
                potential_pages = 0;
            }
        };

        // Iterate requested pages
        const u64 aligned_addr = page_start << PM_PAGE_BITS;
        const u64 aligned_end = page_end << PM_PAGE_BITS;
        if (!rasterizer->IsMapped(aligned_addr, aligned_end - aligned_addr)) {
            LOG_WARNING(Render,
                        "Tracking memory region {:#x} - {:#x} which is not fully GPU mapped.",
                        aligned_addr, aligned_end);
            EnsurePages(aligned_addr, aligned_end);
        }
        DbgEvent dbg_ev{};
        u64 dbg_run_end = 0;

        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(page);
            if (!state) {
                continue;
            }

            locks[page].lock();

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const auto new_perms = state->Update(write_op);
            if (write_op != PageOp::None) {
                if (dbg_ev.seq == 0) {
                    dbg_ev = DbgBeginCall(write_op);
                }
                DbgRecord(page, dbg_ev, state->num_write_watchers,
                          DbgPageMapped(page, dbg_run_end));
            }
            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                ++potential_pages;
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = page;
                    potential_pages = 1;
                }
                // Extend current range up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        for (u64 page = page_start; page != page_end; ++page) {
            if (auto* lock = locks.find(page)) {
                lock->unlock();
            }
        }
    }

    void UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                     const RegionBits& write_mask, const RegionBits& read_mask,
                                     PageOp write_op, PageOp read_op) {
        const u64 base_page = base_addr >> PM_PAGE_BITS;
        const u64 page_start = bounds.start_word * PAGES_PER_WORD + bounds.start_page;
        const u64 page_end = bounds.end_word * PAGES_PER_WORD + bounds.end_page + 1;

        Core::MemoryPermission perms{};
        u64 range_begin = base_page + page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;
        u64 dbg_first = 0;
        u64 dbg_last = 0;
        u64 dbg_pages = 0;
        DbgEvent dbg_ev{};
        u64 dbg_run_end = 0;

        const auto release_pending = [&] {
            if (range_pages > 0) {
                ProtectMapped(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS, perms);
                range_pages = 0;
                potential_pages = 0;
            }
        };

        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(base_page + page);
            if (!state) {
                continue;
            }

            locks[base_page + page].lock();

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const bool update_write = write_op != PageOp::None && write_mask.GetPage(page);
            const bool update_read = read_op != PageOp::None && read_mask.GetPage(page);
            const auto new_perms = state->Update(write_op, update_write, read_op, update_read);
            if (update_write) {
                if (dbg_ev.seq == 0) {
                    dbg_ev = DbgBeginCall(write_op);
                }
                DbgRecord(base_page + page, dbg_ev, state->num_write_watchers,
                          DbgPageMapped(base_page + page, dbg_run_end));
            }
            if (update_write && write_op == PageOp::Track) {
                if (dbg_pages++ == 0) {
                    dbg_first = base_page + page;
                }
                dbg_last = base_page + page;
            }

            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                // If the protection did not change, extend the potential range
                ++potential_pages;
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = base_page + page;
                    potential_pages = 1;
                }
                // Extend current rango up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        for (u64 page = page_start; page != page_end; ++page) {
            if (auto* lock = locks.find(base_page + page)) {
                lock->unlock();
            }
        }

        if (dbg_pages != 0) {
            DbgBufferTrack(dbg_first << PM_PAGE_BITS, (dbg_last - dbg_first + 1) << PM_PAGE_BITS,
                           dbg_pages, dbg_ev);
        }
    }

    struct PageTraits {
        using Entry = PageState;
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<PageTraits> cached_pages;
    struct MutexTraits {
#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
        using Entry = Common::AdaptiveMutex;
#else
        using Entry = std::mutex;
#endif
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<MutexTraits> locks;

    // test: who changed the write watchers of each page
    struct DbgTraits {
        using Entry = DbgPageLog;
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<DbgTraits> dbg_logs;
    std::atomic<u32> dbg_seq{0};
    std::array<std::atomic<const char*>, 64> dbg_names{};
    std::array<std::array<char, 32>, 256> dbg_threads{};
    std::atomic<u32> dbg_num_threads{0};
    std::array<DbgRangeOp, 16384> dbg_ops{};
    u64 dbg_num_ops{};
    std::mutex dbg_ops_mutex;
};

#ifdef __linux__
struct UffdImpl : public PageManager::Impl {
private:
    std::jthread ufd_thread;
    int uffd;

public:
    UffdImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;
        uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        if (uffd == -1) {
            LOG_ERROR(Common_Memory,
                      "userfaultfd syscall failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            throw std::runtime_error("userfaultfd");
        }

        // Request uffdio features from kernel.
        uffdio_api api;
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_THREAD_ID;
        const int ret = ioctl(uffd, UFFDIO_API, &api);
        if (ret != 0) {
            LOG_ERROR(Common_Memory,
                      "uffdio_api call failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            throw std::runtime_error("uffdio_api");
        }

        // Create uffd handler thread
        ufd_thread = std::jthread([&](std::stop_token token) { UffdHandler(token); });
    }

    ~UffdImpl() = default;

    void OnMap(VAddr address, size_t size) override {
        PageManager::Impl::OnMap(address, size);
        uffdio_register reg;
        reg.range.start = address;
        reg.range.len = size;
        reg.mode = UFFDIO_REGISTER_MODE_WP;
        const int ret = ioctl(uffd, UFFDIO_REGISTER, &reg);
        ASSERT_MSG(ret != -1, "Uffdio register failed with error: {}", Common::GetLastErrorMsg());
    }

    void OnUnmap(VAddr address, size_t size) override {
        uffdio_range range;
        range.start = address;
        range.len = size;
        const int ret = ioctl(uffd, UFFDIO_UNREGISTER, &range);
        ASSERT_MSG(ret != -1, "Uffdio unregister failed with error: {}", Common::GetLastErrorMsg());
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        bool allow_write = True(perms & Core::MemoryPermission::Write);
        uffdio_writeprotect wp;
        wp.range.start = address;
        wp.range.len = size;
        wp.mode = allow_write ? UFFDIO_WRITEPROTECT_MODE_DONTWAKE : UFFDIO_WRITEPROTECT_MODE_WP;
        const int ret = ioctl(uffd, UFFDIO_WRITEPROTECT, &wp);
        ASSERT_MSG(ret != -1, "Uffdio writeprotect failed with error: {}",
                   Common::GetLastErrorMsg());
    }

    void UffdHandler(std::stop_token token) {
        Common::SetCurrentThreadName("shadPS4:Uffd");

        auto regions = Core::Memory::Instance()->GetAddressSpace().GetUsableRegions();
        for (auto& region : regions) {
            OnMap(region.lower(), region.upper());
        }
        LOG_INFO(Common_Memory, "registered reserved memory with userfaultfd");

        while (!token.stop_requested()) {
            pollfd pollfd;
            pollfd.fd = uffd;
            pollfd.events = POLLIN;

            // Block until the descriptor is ready for data reads.
            const int pollres = poll(&pollfd, 1, -1);
            switch (pollres) {
            case -1:
                perror("Poll userfaultfd");
                continue;
                break;
            case 0:
                continue;
            case 1:
                break;
            default:
                UNREACHABLE_MSG("Unexpected number of descriptors {} out of poll", pollres);
            }

            // We don't want an error condition to have occured.
            ASSERT_MSG(!(pollfd.revents & POLLERR), "POLLERR on userfaultfd");

            // We waited until there is data to read, we don't care about anything else.
            if (!(pollfd.revents & POLLIN)) {
                continue;
            }

            // Read message from kernel.
            uffd_msg msg;
            const int readret = read(uffd, &msg, sizeof(msg));
            if (readret == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                LOG_ERROR(Common_Memory, "Unexpected result of uffd read: {}",
                          Common::GetLastErrorMsg());
                break;
            }
            ASSERT_MSG(readret == sizeof(msg), "Unexpected short read, exiting");
            ASSERT(msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WP);

            // Notify rasterizer about the fault.
            const VAddr addr = msg.arg.pagefault.address;
            const auto ptid = msg.arg.pagefault.feat.ptid;
            rasterizer->InvalidateMemory(addr, 1,
                                         ptid == rasterizer->GetGpuCommandProcessorThreadId());

            // Some calls to InvalidateMemory never reach the UFFDIO_WRITEPROTECT ioctl in
            // ::Protect, therefore we use MODE_DONTWAKE and wake the thread with UFFDIO_WAKE here
            uffdio_range wake;
            wake.start = msg.arg.pagefault.address;
            wake.len = PageManager::PM_PAGE_SIZE;
            const int ret = ioctl(uffd, UFFDIO_WAKE, &wake);
            ASSERT_MSG(ret != -1, "Waking thread {} failed with: {}", ptid,
                       Common::GetLastErrorMsg());
        }
    }
};
#endif // __linux__

struct SignalImpl : public PageManager::Impl {
    SignalImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;

        // Should be called first.
        constexpr auto priority = std::numeric_limits<u32>::min();
        Core::Signals::Instance()->RegisterAccessViolationHandler(GuestFaultSignalHandler,
                                                                  priority);
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        RENDERER_TRACE;
        auto* memory = Core::Memory::Instance();
        auto& impl = memory->GetAddressSpace();
        ASSERT_MSG(perms != Core::MemoryPermission::Write,
                   "Attempted to protect region as write-only which is not a valid permission");
        impl.Protect(address, size, perms);
    }

    static bool GuestFaultSignalHandler(void* context, void* fault_address) {
        const auto addr = reinterpret_cast<VAddr>(fault_address);
        const auto size = std::min<u64>(8, PageManager::GetNextPageAddr(addr) - addr);
        const auto is_gpu_thread =
            std::this_thread::get_id() == rasterizer->GetGpuCommandProcessorThread();
        if (Common::IsWriteError(context)) {
            return rasterizer->InvalidateMemory(addr, size, is_gpu_thread);
        } else {
            return rasterizer->ReadMemory(addr, size, is_gpu_thread);
        }
        return false;
    }
};

PageManager::PageManager(Vulkan::Rasterizer* rasterizer_) {
#ifdef __linux__
    if (EmulatorSettings.IsUserfaultfdTracking()) {
        try {
            impl = std::make_unique<UffdImpl>(rasterizer_);
            LOG_INFO(Config, "Memory tracking method: userfaultfd");
            return;
        } catch (const std::runtime_error& e) {
            // if uffd is unsupported, falls back to SignalImpl
        }
    }
    LOG_INFO(Config, "Memory tracking method: signals");
#endif
    impl = std::make_unique<SignalImpl>(rasterizer_);
}

PageManager::~PageManager() = default;

void PageManager::OnGpuMap(VAddr address, size_t size) {
    impl->OnMap(address, size);
}

void PageManager::OnGpuUnmap(VAddr address, size_t size) {
    impl->OnUnmap(address, size);
}

void PageManager::UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) const {
    impl->UpdatePageWatchers(addr, size, write_op);
}

void PageManager::UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                              const RegionBits& write_mask,
                                              const RegionBits& read_mask, PageOp write_op,
                                              PageOp read_op) const {
    impl->UpdatePageWatchersForRegion(base_addr, bounds, write_mask, read_mask, write_op, read_op);
}

u32 PageManager::DbgSeq() const {
    return impl->dbg_seq.load();
}

void PageManager::DbgNoteRange(bool is_map, VAddr addr, u64 size, const std::array<u32, 4>& seq,
                               u64 order, s32 thread) const {
    impl->DbgNoteRange(is_map, addr, size, seq, order, thread);
}

u8 PageManager::DbgThreadId() const {
    return impl->DbgThread();
}

void PageManager::DbgWatchOwners(bool is_map, VAddr addr, u64 size) const {
    impl->DbgWatchOwners(is_map, addr, size);
}

u64 PageManager::DbgMappedBytes(VAddr addr, u64 size, VAddr* hole) const {
    return impl->DbgMappedBytes(addr, size, hole);
}

u32 PageManager::DbgWatchedPages(VAddr addr, u64 size, VAddr* first, u32* watchers) const {
    u32 pages = 0;
    const u64 page_start = addr >> PM_PAGE_BITS;
    const u64 page_end =
        std::min<u64>(Common::DivCeil(addr + size, PM_PAGE_SIZE), Impl::NUM_ADDRESS_PAGES);
    for (u64 page = page_start; page < page_end; ++page) {
        const auto* state = impl->cached_pages.find(page);
        if (!state || state->num_write_watchers == 0) {
            continue;
        }
        if (pages++ == 0) {
            *first = page << PM_PAGE_BITS;
            *watchers = state->num_write_watchers;
        }
    }
    return pages;
}

} // namespace VideoCore
