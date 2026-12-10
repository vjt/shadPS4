// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <utility>
#include <vector>
#include "common/types.h"

// Test only: state for the TESSDIAG2 lines printed when the tessellation constants of a draw read
// as zero strides. Everything here is written on the GPU thread, except Log().
namespace TessDiag {

/// Who wrote into guest memory (or, for the *Gpu kinds, into the buffer cache only).
enum class Kind : u32 {
    BufDownload,  ///< BufferCache::DownloadMemory
    ImgDownload,  ///< TextureCache::DownloadImageMemory
    EdgePages,    ///< BufferCache::ReadEdgeImagePages
    FillRam,      ///< Rasterizer::FillBuffer, host memory
    FillGpu,      ///< Rasterizer::FillBuffer, buffer cache only
    CopyRam,      ///< Rasterizer::CopyBuffer, host memory
    CopyGpu,      ///< Rasterizer::CopyBuffer, buffer cache only
    WriteData,    ///< IT_WRITE_DATA
    Eop,          ///< IT_EVENT_WRITE_EOP
    Eos,          ///< IT_EVENT_WRITE_EOS
    ReleaseMem,   ///< IT_RELEASE_MEM
    DumpConstRam, ///< IT_DUMP_CONST_RAM
    ZpassDone,    ///< IT_EVENT_WRITE, occlusion counters
    Strmout,      ///< IT_STRMOUT_BUFFER_UPDATE
    Count,
};

inline constexpr std::array<const char*, static_cast<size_t>(Kind::Count)> KindNames = {
    "buf_download", "img_download", "edge_pages", "fill_ram",       "fill_gpu",
    "copy_ram",     "copy_gpu",     "write_data", "eop",            "eos",
    "release_mem",  "dump_const_ram", "zpass_done", "strmout",
};

struct WriteBack {
    u64 addr;
    u32 size;
    u32 kind;
    u32 seq;
};

inline constexpr u32 RingSize = 4096;
inline std::array<WriteBack, RingSize> ring{};
inline std::atomic<u32> ring_next{0};

/// Top level graphics submits started so far by the GPU thread.
inline std::atomic<u32> submit_seq{0};

/// How long the end-of-frame block of Liverpool::Process (OnSubmit and Flush) ran before the
/// GpuIdle signal being raised, in microseconds; 0 when it did not run.
inline std::atomic<s64> end_block_us{0};
/// GpuIdle signals raised with submits or commands already queued again: the IDLEDIAG lines.
inline std::atomic<u32> num_idle_busy{0};

/// Frames the guest has finished submitting: the sceGnmSubmitDone and
/// sceGnmRequestFlipAndSubmitDone calls so far.
inline std::atomic<u64> guest_frames{0};
/// guest_frames when the top level graphics task the GPU thread is running was submitted.
inline u64 cur_task_frame{};

/// Frames the guest has finished submitting since it submitted the graphics task being run. The
/// submission lock keeps it at 0 or 1; at 2 the guest may be rewriting the frame arena this task
/// reads (the game alternates two).
inline s64 Lag() noexcept {
    return static_cast<s64>(guest_frames.load(std::memory_order_relaxed) - cur_task_frame);
}

// Parse context of Liverpool::ProcessGraphics.
inline u32 depth{};
inline u64 span_start{};
inline u64 span_end{};
inline u64 cursor{};
inline u32 cur_header{};

/// One tessellated draw as the GPU thread saw it: where the V# of its constants sits, where it
/// points and what was there.
struct TessDrawRec {
    u64 frame;
    u32 seq;
    u64 cursor;
    u64 hs;
    u64 sharp;
    u64 base;
    std::array<u32, 9> consts;
};
/// The last 64 of them, printed in the TESSDIAG2 dump: was the same base read earlier in the
/// frame, and what did it hold then. GPU thread only.
inline std::array<TessDrawRec, 64> tess_ring{};
inline u32 tess_ring_next{};

// Miles Morales keeps the per-draw tables and constants of a frame in one of two 8 MiB blocks,
// back to back, alternating every frame. Fixed addresses: a test build for that game.
inline constexpr u64 ArenaBase = 0x14810e0000ULL;
inline constexpr u64 ArenaBlock = 8ULL << 20;
inline constexpr u64 ArenaHigh = 6ULL << 20;    ///< "High in the block"
inline constexpr u64 ArenaLow = 2ULL << 20;     ///< "Near its start"
inline constexpr u64 ArenaNotable = 15ULL << 19; ///< 7.5 MiB: a frame this full gets its own line

/// What the GPU thread saw of one guest frame. GPU thread only.
struct FrameStats {
    std::array<u64, 2> max_off{};  ///< Highest table pointer or constants base in each block
    std::array<u64, 2> task_max{}; ///< The same within the task being run
    u32 tables{};                  ///< Pointers into the blocks
    /// Pointers near the start of a block written by a task that had already gone high in it:
    /// one job fills a DCB with growing addresses, so this is the allocator starting over.
    u32 wrap_in_task{};
    u64 wrap_addr{};
    /// The same across the tasks of the frame. Weaker: DCB order is not allocation order.
    u32 low_after_high{};
    u32 draws{};
    u32 zpass{};           ///< ZpassDone PixelPipeStatDump events
    u32 zpass_begin{};     ///< Those at a 16 byte boundary: the begin counters of a query
    u32 zpass_end{};       ///< Those 8 bytes past one: the end counters
    u32 zpass_first{};     ///< Dumps to an address not seen before
    u32 zpass_kept{};      ///< Dumps whose address still held what the last dump there wrote
    u32 zpass_zeroed{};    ///< Dumps whose address held 0: the guest CPU cleared it
    u32 zpass_other{};     ///< Dumps whose address held something else
    u32 zpass_readers{};   ///< SET_PREDICATION and COND_EXEC packets pointing at a dump slot
    u64 zpass_addr{};
    u32 counter_pairs{};
    u32 checked{}; ///< Pointers compared with what the guest submitted, see OvwCheck
    u32 ovw{};     ///< Those whose 64 bytes had changed
    u32 ovw_head{}; ///< Those whose first 16 bytes had: no table is shorter, it is not a neighbour
    u32 desync{};  ///< Tasks whose pointers stopped matching the submitted DCB
    u32 tess{};    ///< Tessellated draws
    u64 tess_min{~0ULL}; ///< Lowest and highest offset of their constants in the block
    u64 tess_max{};
    u32 tess_out{};      ///< Those with the constants outside the two blocks
    /// Those with the constants near the start of a block that had already gone high: the draw
    /// that reads what the allocator may have handed out again.
    u32 tess_low_late{};
    u32 tess_chg{}; ///< Those whose constants differ from an earlier read at the same base
};
inline FrameStats frame_stats{};

/// The frames since the last ARENADIAG sum line.
struct FrameSum {
    u32 frames{};
    u32 notable{};
    u32 wrap_frames{};
    u64 max_off{};
    u32 draws_min{~0u};
    u32 draws_max{};
    u64 draws_total{};
    u32 zpass_max{};
    u64 zpass_total{};
    u64 zpass_first{};
    u64 zpass_kept{};
    u64 zpass_zeroed{};
    u64 zpass_other{};
    u64 zpass_readers{};
    u64 checked{};
    u64 ovw{};
    u64 ovw_head{};
    u64 desync{};
    u64 tess{};
    u64 tess_low_late{};
    u64 tess_chg{};
};
inline FrameSum frame_sum{};
inline u32 tcbchg_lines{};
inline u32 arena_lines{};
inline std::chrono::steady_clock::time_point arena_printed{};

/// What one top level graphics task (one submitted DCB) did. GPU thread only.
struct TaskStat {
    u32 seq{};          ///< submit_seq: its number among the tasks the GPU thread started
    u64 dcb{};
    u32 dwords{};
    s64 lag{};          ///< Lag() when it started
    u32 draws{};
    u32 tess{};         ///< Tessellated draws
    u32 tess_low_late{}; ///< See FrameStats
    u32 tables{};       ///< Pointers into the blocks
    u32 blocks{};       ///< Bit 0: it pointed into block A, bit 1: into block B
    u64 ptr_min{~0ULL}; ///< Lowest and highest offset of those pointers in their block
    u64 ptr_max{};
    u32 low_late{};     ///< Pointers near the start of a block that had already gone high
    u32 snaps{};        ///< Pointers SubmitGfx found in the DCB
    u32 checked{};      ///< Pointers ProcessGraphics compared with them
    u32 ovw{};          ///< Those whose 64 bytes had changed
    u32 ovw_head{};     ///< Those whose first 16 bytes had
    u32 desync{};       ///< 1 when the pointers stopped matching the submitted DCB
    u64 color{};        ///< Color target 0 and depth target when the task ended
    u32 color_w{};
    u32 color_h{};
    u64 depth{};
    u32 depth_w{};
    u32 depth_h{};
};
/// The tasks of the guest frame being run, in the order the GPU thread ran them.
inline std::array<TaskStat, 128> frame_tasks{};
inline u32 frame_task_count{};
inline TaskStat task_spare{};
inline TaskStat* cur_task{&task_spare};
inline u32 task_lines_notable{};
inline u32 task_lines_sample{};

/// What the last occlusion counter dump wrote at each address, keyed by the whole address: the
/// begin dump of a query at addr and its end dump at addr + 8 are two entries. Open addressing,
/// emptied when three quarters full.
struct ZpassSlot {
    u64 addr;
    u64 value;
};
inline std::array<ZpassSlot, 4096> zpass_slots{};
inline u32 zpass_used{};

/// MILES_ZPASS_ZERO=1 in the environment: the counter the dumps write does not advance, so every
/// occlusion query reads 0 samples passed instead of always some.
inline bool zpass_zero{};

/// Reads the knob and says in the log which way this run goes. Called before the GPU thread
/// starts.
inline void InitZpassZero() {
    const char* const env = std::getenv("MILES_ZPASS_ZERO");
    zpass_zero = env != nullptr && env[0] == '1';
    std::fprintf(stderr, "ZPASSDIAG zero=%d\n", static_cast<int>(zpass_zero));
}

/// The entry of addr, or the free one it would take.
inline ZpassSlot& FindZpass(u64 addr) noexcept {
    u32 i = static_cast<u32>(((addr >> 3) * 0x9E3779B97F4A7C15ULL) >> 52);
    while (zpass_slots[i].addr != addr && zpass_slots[i].addr != 0) {
        i = (i + 1) % static_cast<u32>(zpass_slots.size());
    }
    return zpass_slots[i];
}

/// A ZpassDone PixelPipeStatDump: before is what the first counter at addr held, written what
/// goes into it. What the address holds when the next dump comes tells whether the guest CPU
/// touched the results in between.
inline void NoteZpass(u64 addr, u64 before, u32 pairs, u64 written) noexcept {
    FrameStats& s = frame_stats;
    ++s.zpass;
    s.zpass_addr = addr;
    s.counter_pairs = pairs;
    if ((addr & 8) != 0) {
        ++s.zpass_end;
    } else {
        ++s.zpass_begin;
    }
    if (zpass_used >= zpass_slots.size() / 4 * 3) {
        zpass_slots.fill(ZpassSlot{});
        zpass_used = 0;
    }
    ZpassSlot& slot = FindZpass(addr);
    if (slot.addr != addr) {
        slot.addr = addr;
        ++zpass_used;
        ++s.zpass_first;
    } else if (before == slot.value) {
        ++s.zpass_kept;
    } else if (before == 0) {
        ++s.zpass_zeroed;
    } else {
        ++s.zpass_other;
    }
    slot.value = written;
}

/// A packet that makes the GPU read addr (SET_PREDICATION, COND_EXEC): were the begin or the end
/// counters of a query dumped there?
inline void NoteZpassReader(u64 addr) noexcept {
    const u64 begin = addr & ~0xFULL;
    if (FindZpass(begin).addr == begin || FindZpass(begin + 8).addr == begin + 8) {
        ++frame_stats.zpass_readers;
    }
}

/// A pointer the guest gave the GPU: a user data register pair written by SET_SH_REG, or the
/// base of the tessellation constants.
inline void NoteArenaPtr(u64 addr) noexcept {
    if (addr < ArenaBase || addr >= ArenaBase + 2 * ArenaBlock) {
        return;
    }
    const u64 rel = addr - ArenaBase;
    const u32 block = rel >= ArenaBlock ? 1 : 0;
    const u64 off = rel - block * ArenaBlock;
    FrameStats& s = frame_stats;
    TaskStat& t = *cur_task;
    ++s.tables;
    ++t.tables;
    t.blocks |= 1u << block;
    if (off < t.ptr_min) {
        t.ptr_min = off;
    }
    if (off > t.ptr_max) {
        t.ptr_max = off;
    }
    if (off < ArenaLow) {
        if (s.task_max[block] >= ArenaHigh) {
            ++s.wrap_in_task;
            s.wrap_addr = addr;
            ++t.low_late;
        } else if (s.max_off[block] >= ArenaHigh) {
            ++s.low_after_high;
            ++t.low_late;
        }
    }
    if (off > s.task_max[block]) {
        s.task_max[block] = off;
    }
    if (off > s.max_off[block]) {
        s.max_off[block] = off;
    }
}

/// One ARENATASK line per task of the frame that just ended: which DCB, how late, how many draws,
/// the range of its pointers in the block, the targets bound when it ended.
inline void PrintTasks(const char* why) {
    using ull = unsigned long long;
    static constexpr std::array<const char*, 4> BlockNames = {"-", "A", "B", "AB"};
    const u32 stored = static_cast<u32>(frame_tasks.size());
    const u32 num = frame_task_count < stored ? frame_task_count : stored;
    for (u32 i = 0; i < num; ++i) {
        const TaskStat& t = frame_tasks[i];
        std::fprintf(stderr,
                     "ARENATASK frame=%llu why=%s i=%u n=%u seq=%u dcb=%#llx dwords=%u lag=%lld "
                     "draws=%u tess=%u tess_low_late=%u tables=%u blk=%s ptr_min_kb=%llu "
                     "ptr_max_kb=%llu low_late=%u "
                     "snaps=%u checked=%u ovw=%u ovw_head=%u desync=%u color=%#llx:%ux%u "
                     "depth=%#llx:%ux%u\n",
                     ull(cur_task_frame), why, i, frame_task_count, t.seq, ull(t.dcb), t.dwords,
                     static_cast<long long>(t.lag), t.draws, t.tess, t.tess_low_late, t.tables,
                     BlockNames[t.blocks & 3],
                     ull(t.tables != 0 ? t.ptr_min >> 10 : 0), ull(t.ptr_max >> 10), t.low_late,
                     t.snaps, t.checked, t.ovw, t.ovw_head, t.desync, ull(t.color), t.color_w,
                     t.color_h, ull(t.depth), t.depth_w, t.depth_h);
    }
}

/// Called at the start of every top level graphics task: closes the guest frame when the task
/// belongs to a new one. Prints ARENADIAG frame for a frame that wrapped or filled a block past
/// 7.5 MiB (first 200), and ARENADIAG sum every 10 s. ARENATASK lines for the first 60 of those
/// frames and, as a reference, for the frame that ends when a sum line is due (first 40).
inline void EndFrameIfNew(u64 task_frame) {
    FrameStats& s = frame_stats;
    s.task_max = {};
    if (task_frame == cur_task_frame) {
        return;
    }
    FrameSum& sum = frame_sum;
    const u64 max_off = s.max_off[0] > s.max_off[1] ? s.max_off[0] : s.max_off[1];
    const bool notable =
        s.wrap_in_task != 0 || max_off >= ArenaNotable || s.ovw_head != 0 || s.tess_chg != 0;
    ++sum.frames;
    sum.notable += notable ? 1 : 0;
    sum.wrap_frames += s.wrap_in_task != 0 ? 1 : 0;
    if (max_off > sum.max_off) {
        sum.max_off = max_off;
    }
    if (s.draws < sum.draws_min) {
        sum.draws_min = s.draws;
    }
    if (s.draws > sum.draws_max) {
        sum.draws_max = s.draws;
    }
    sum.draws_total += s.draws;
    if (s.zpass > sum.zpass_max) {
        sum.zpass_max = s.zpass;
    }
    sum.zpass_total += s.zpass;
    sum.zpass_first += s.zpass_first;
    sum.zpass_kept += s.zpass_kept;
    sum.zpass_zeroed += s.zpass_zeroed;
    sum.zpass_other += s.zpass_other;
    sum.zpass_readers += s.zpass_readers;
    sum.checked += s.checked;
    sum.ovw += s.ovw;
    sum.ovw_head += s.ovw_head;
    sum.desync += s.desync;
    sum.tess += s.tess;
    sum.tess_low_late += s.tess_low_late;
    sum.tess_chg += s.tess_chg;
    using ull = unsigned long long;
    if (notable && arena_lines < 200) {
        ++arena_lines;
        std::fprintf(stderr,
                     "ARENADIAG frame=%llu max_a_kb=%llu max_b_kb=%llu tables=%u wrap_in_task=%u "
                     "wrap_addr=%#llx low_after_high=%u draws=%u zpass=%u zpass_begin=%u "
                     "zpass_end=%u zpass_first=%u zpass_kept=%u zpass_zeroed=%u zpass_other=%u "
                     "zpass_readers=%u zpass_addr=%#llx counter_pairs=%u "
                     "checked=%u ovw=%u ovw_head=%u desync=%u tess=%u tess_min_kb=%llu "
                     "tess_max_kb=%llu tess_out=%u tess_low_late=%u tess_chg=%u\n",
                     ull(cur_task_frame), ull(s.max_off[0] >> 10), ull(s.max_off[1] >> 10),
                     s.tables, s.wrap_in_task, ull(s.wrap_addr), s.low_after_high, s.draws,
                     s.zpass, s.zpass_begin, s.zpass_end, s.zpass_first, s.zpass_kept,
                     s.zpass_zeroed, s.zpass_other, s.zpass_readers, ull(s.zpass_addr),
                     s.counter_pairs, s.checked, s.ovw, s.ovw_head, s.desync, s.tess,
                     ull(s.tess_min == ~0ULL ? 0 : s.tess_min >> 10), ull(s.tess_max >> 10),
                     s.tess_out, s.tess_low_late, s.tess_chg);
    }
    const auto now = std::chrono::steady_clock::now();
    const bool sum_due = now - arena_printed >= std::chrono::seconds(10);
    if (notable && task_lines_notable < 60) {
        ++task_lines_notable;
        PrintTasks("notable");
    } else if (sum_due && task_lines_sample < 40) {
        ++task_lines_sample;
        PrintTasks("sample");
    }
    if (sum_due) {
        arena_printed = now;
        std::fprintf(stderr,
                     "ARENADIAG sum t=%ld frames=%u notable=%u wrap_frames=%u max_off_kb=%llu "
                     "draws_min=%u draws_avg=%llu draws_max=%u zpass_frame_max=%u zpass=%llu "
                     "zpass_first=%llu zpass_kept=%llu zpass_zeroed=%llu zpass_other=%llu "
                     "zpass_readers=%llu checked=%llu "
                     "ovw=%llu ovw_head=%llu desync=%llu tess=%llu tess_low_late=%llu "
                     "tess_chg=%llu\n",
                     static_cast<long>(std::time(nullptr)), sum.frames, sum.notable,
                     sum.wrap_frames, ull(sum.max_off >> 10), sum.draws_min,
                     ull(sum.draws_total / sum.frames), sum.draws_max, sum.zpass_max,
                     ull(sum.zpass_total), ull(sum.zpass_first), ull(sum.zpass_kept),
                     ull(sum.zpass_zeroed), ull(sum.zpass_other),
                     ull(sum.zpass_readers), ull(sum.checked), ull(sum.ovw), ull(sum.ovw_head),
                     ull(sum.desync),
                     ull(sum.tess), ull(sum.tess_low_late), ull(sum.tess_chg));
        sum = FrameSum{};
    }
    s = FrameStats{};
    frame_task_count = 0;
    cur_task = &task_spare;
}

// OVWDIAG: does the memory a submitted DCB points at change before the GPU thread reads it?

/// The first 64 bytes behind one pointer into the frame blocks.
struct PtrSnap {
    u64 addr;
    std::array<u32, 16> data;
};

/// The pointers OVWDIAG follows: the 64 bytes behind them are inside the two blocks.
constexpr bool IsSnapAddr(u64 addr) noexcept {
    return addr >= ArenaBase && addr <= ArenaBase + 2 * ArenaBlock - sizeof(PtrSnap::data);
}

/// One SubmitGfx call: the pointers of its DCB in the order ProcessGraphics meets them, and what
/// was behind each when the guest submitted it.
struct SubmitRec {
    u32 idx{}; ///< Which SubmitGfx call, from 1; 0 = empty
    u64 frame{};
    u64 dcb{};
    std::vector<PtrSnap> ptrs;
};

struct OvwState {
    std::mutex mutex;
    // Guarded by mutex.
    u32 num_submits{};
    std::array<SubmitRec, 256> ring{};
    /// Per 64 bytes of the two blocks, the last submit with a pointer there and that pointer:
    /// (idx << 32) | (pointer - ArenaBase).
    std::array<u64, 2 * (ArenaBlock >> 6)> last_ref{};
    // GPU thread only.
    std::vector<PtrSnap> cur; ///< The snapshots of the task being run
    u32 cur_idx{};
    u32 next{}; ///< The one the next pointer of the task is compared with
    bool tracking{};
    u32 lines{};
    u32 tail_lines{};
};

/// Never destroyed: the GPU thread may outlive the statics.
inline OvwState& Ovw() {
    static OvwState* const state = new OvwState;
    return *state;
}

/// Guest thread, in SubmitGfx: files the snapshots of a DCB and returns its submit number.
inline u32 OvwSubmit(u64 frame, u64 dcb, std::vector<PtrSnap>&& ptrs) {
    OvwState& o = Ovw();
    std::scoped_lock lock{o.mutex};
    const u32 idx = ++o.num_submits;
    for (const PtrSnap& snap : ptrs) {
        const u64 rel = snap.addr - ArenaBase;
        o.last_ref[rel >> 6] = (u64(idx) << 32) | rel;
    }
    SubmitRec& rec = o.ring[idx % o.ring.size()];
    rec.idx = idx;
    rec.frame = frame;
    rec.dcb = dcb;
    rec.ptrs = std::move(ptrs);
    return idx;
}

/// GPU thread, when a top level graphics task starts: takes the snapshots of its DCB.
inline void OvwTaskStart(u32 idx) {
    OvwState& o = Ovw();
    o.cur.clear();
    o.cur_idx = idx;
    o.next = 0;
    o.tracking = false;
    std::scoped_lock lock{o.mutex};
    SubmitRec& rec = o.ring[idx % o.ring.size()];
    if (idx == 0 || rec.idx != idx) {
        return; // More than 256 submits were queued: not compared
    }
    o.cur.swap(rec.ptrs);
    o.tracking = true;
    cur_task->snaps = static_cast<u32>(o.cur.size());
}

/// GPU thread, for every pointer ProcessGraphics meets in a SET_SH_REG of the task: the walk
/// SubmitGfx did, so the n-th pointer here is the n-th snapshot. Prints OVWDIAG kind=changed when
/// the 64 bytes behind it are no longer what the guest submitted: where, the first dwords that
/// differ, and the nearest pointer of a DCB submitted later that starts before the end of those
/// 64 bytes and at most 4 KiB below (by_submit=0: none). kind=tail when the first 16 bytes are
/// intact: a table shorter than 64 bytes has a neighbour there, which a later DCB may fill
/// without any overwrite. kind=desync when the pointers stop matching the submitted DCB; the task
/// is not compared further. First 300 changed and desync lines, first 50 tail lines; the counts
/// are in the ARENADIAG and ARENATASK lines.
inline void OvwCheck(u64 addr) {
    if (!IsSnapAddr(addr)) {
        return;
    }
    OvwState& o = Ovw();
    if (!o.tracking) {
        return;
    }
    using ull = unsigned long long;
    TaskStat& t = *cur_task;
    if (o.next >= o.cur.size() || o.cur[o.next].addr != addr) {
        o.tracking = false;
        t.desync = 1;
        ++frame_stats.desync;
        if (o.lines < 300) {
            ++o.lines;
            std::fprintf(stderr,
                         "OVWDIAG kind=desync frame=%llu lag=%lld submit=%u dcb=%#llx i=%u "
                         "snaps=%u cursor=%#llx addr=%#llx expected=%#llx\n",
                         ull(cur_task_frame), static_cast<long long>(Lag()), o.cur_idx,
                         ull(t.dcb), o.next, static_cast<u32>(o.cur.size()), ull(cursor),
                         ull(addr), ull(o.next < o.cur.size() ? o.cur[o.next].addr : 0));
        }
        return;
    }
    const PtrSnap& snap = o.cur[o.next++];
    ++t.checked;
    ++frame_stats.checked;
    std::array<u32, 16> now;
    std::memcpy(now.data(), reinterpret_cast<const void*>(addr), sizeof(now));
    if (now == snap.data) {
        return;
    }
    ++t.ovw;
    ++frame_stats.ovw;
    u32 diff = 0;
    while (diff < 15 && now[diff] == snap.data[diff]) {
        ++diff;
    }
    const bool head = diff < 4;
    if (head) {
        ++t.ovw_head;
        ++frame_stats.ovw_head;
    }
    u32& lines = head ? o.lines : o.tail_lines;
    if (lines >= (head ? 300u : 50u)) {
        return;
    }
    ++lines;
    const u32 from = diff > 12 ? 12 : diff;
    u32 submits = 0;
    u32 by_submit = 0;
    u64 by_addr = 0;
    u64 by_frame = 0;
    u64 by_dcb = 0;
    {
        std::scoped_lock lock{o.mutex};
        submits = o.num_submits;
        const u64 rel = addr - ArenaBase;
        const u64 first = (rel + sizeof(now) - 1) >> 6;
        for (u64 back = 0; back <= 65 && back <= first; ++back) {
            const u64 ref = o.last_ref[first - back];
            const u32 ref_idx = static_cast<u32>(ref >> 32);
            if (ref_idx <= o.cur_idx || (ref & 0xFFFFFFFFULL) >= rel + sizeof(now)) {
                continue;
            }
            by_submit = ref_idx;
            by_addr = ArenaBase + (ref & 0xFFFFFFFFULL);
            const SubmitRec& rec = o.ring[ref_idx % o.ring.size()];
            if (rec.idx == ref_idx) {
                by_frame = rec.frame;
                by_dcb = rec.dcb;
            }
            break;
        }
    }
    const u64 block_off = (addr - ArenaBase) % ArenaBlock;
    std::fprintf(stderr,
                 "OVWDIAG kind=%s frame=%llu lag=%lld submit=%u submits=%u dcb=%#llx i=%u "
                 "cursor=%#llx addr=%#llx blk=%c off_kb=%llu diff_dw=%u old=%08x,%08x,%08x,%08x "
                 "new=%08x,%08x,%08x,%08x by_submit=%u by_frame=%llu by_dcb=%#llx by_addr=%#llx\n",
                 head ? "changed" : "tail", ull(cur_task_frame), static_cast<long long>(Lag()),
                 o.cur_idx, submits, ull(t.dcb), o.next - 1, ull(cursor), ull(addr),
                 addr - ArenaBase < ArenaBlock ? 'A' : 'B', ull(block_off >> 10), diff,
                 snap.data[from], snap.data[from + 1], snap.data[from + 2], snap.data[from + 3],
                 now[from], now[from + 1], now[from + 2], now[from + 3], by_submit, ull(by_frame),
                 ull(by_dcb), ull(by_addr));
}

// The lag of the tasks started since the last LAGDIAG line. GPU thread only.
inline std::array<u32, 4> lag_hist{};
inline u64 lag_max{};
inline u32 lag_tasks{};
inline std::chrono::steady_clock::time_point lag_printed{};

/// Called when the GPU thread starts a top level graphics task, submitted at guest frame
/// task_frame. Every 10 s prints LAGDIAG: how many tasks started at lag 0, 1, 2 and 3 or more,
/// the largest lag, and the running count of IDLEDIAG events.
inline void NoteTaskStart(u64 task_frame, u64 dcb, u32 dwords) {
    EndFrameIfNew(task_frame);
    cur_task_frame = task_frame;
    const u64 lag = guest_frames.load(std::memory_order_relaxed) - task_frame;
    cur_task = &task_spare;
    if (frame_task_count < frame_tasks.size()) {
        cur_task = &frame_tasks[frame_task_count];
    }
    ++frame_task_count;
    *cur_task = TaskStat{};
    cur_task->seq = submit_seq.load(std::memory_order_relaxed);
    cur_task->dcb = dcb;
    cur_task->dwords = dwords;
    cur_task->lag = static_cast<s64>(lag);
    ++lag_hist[lag < 3 ? lag : 3];
    if (lag > lag_max) {
        lag_max = lag;
    }
    ++lag_tasks;
    const auto now = std::chrono::steady_clock::now();
    if (now - lag_printed < std::chrono::seconds(10)) {
        return;
    }
    lag_printed = now;
    std::fprintf(stderr,
                 "LAGDIAG t=%ld tasks=%u lag0=%u lag1=%u lag2=%u lag3p=%u max=%llu "
                 "guest_frames=%llu idle_busy=%u\n",
                 static_cast<long>(std::time(nullptr)), lag_tasks, lag_hist[0], lag_hist[1],
                 lag_hist[2], lag_hist[3], static_cast<unsigned long long>(lag_max),
                 static_cast<unsigned long long>(guest_frames.load(std::memory_order_relaxed)),
                 num_idle_busy.load(std::memory_order_relaxed));
    lag_hist.fill(0);
    lag_max = 0;
    lag_tasks = 0;
}

/// Called when a top level graphics task ends, with the targets its last draw had bound.
inline void NoteTaskEnd(u64 color, u32 color_w, u32 color_h, u64 depth, u32 depth_w,
                        u32 depth_h) noexcept {
    TaskStat& t = *cur_task;
    t.color = color;
    t.color_w = color_w;
    t.color_h = color_h;
    t.depth = depth;
    t.depth_w = depth_w;
    t.depth_h = depth_h;
}
/// submit_seq of the last IT_CLEAR_STATE: registers written before it are gone.
inline u32 clear_state_seq{};

/// May run on any thread: a torn entry is accepted.
inline void Log(u64 addr, u64 size, Kind kind) noexcept {
    const u32 slot = ring_next.fetch_add(1, std::memory_order_relaxed) % RingSize;
    ring[slot] = WriteBack{addr, static_cast<u32>(size), static_cast<u32>(kind),
                           submit_seq.load(std::memory_order_relaxed)};
}

/// The packet that last wrote a shader register.
struct RegSource {
    u64 packet;
    u32 seq;
    u32 queue; ///< 0 = graphics, n = compute queue n
};

inline constexpr u32 NumShRegs = 0x400;
inline std::array<RegSource, NumShRegs> sh_source{};
/// First SH register in Liverpool::regs.reg_array: a user data pointer minus this is the index
/// of its register in sh_source.
inline const u32* sh_reg_base{};

inline void NoteShRegs(u32 reg_offset, u32 num_regs, u64 packet, u32 queue) noexcept {
    const u32 seq = submit_seq.load(std::memory_order_relaxed);
    for (u32 i = 0; i < num_regs && reg_offset + i < NumShRegs; ++i) {
        sh_source[reg_offset + i] = RegSource{packet, seq, queue};
    }
}

inline u32 num_cond_exec{};
inline u32 num_cond_skip{};
inline u32 num_set_predication{};
inline u32 num_predicate_draws{};
inline u32 num_copy_data{};
inline u32 num_rewind{};
inline u32 num_rewind_waits{};

/// Called where the tessellation constants read as zero strides. ptr_index is the user data
/// register holding the pointer to the table with the V#, or -1 when the V# sits in the user data
/// registers themselves; dword_offset is the offset of the V# in that table or in the registers.
using KeyZeroHook = void (*)(const u32* user_data, s32 ptr_index, u32 dword_offset, u64 pgm_hash,
                             u32 sw_stage);
inline KeyZeroHook on_key_zero{};

/// The most a control point can take: 32 attributes of 16 bytes.
inline constexpr u32 MaxTessStride = 512;

/// Which test on the tessellation strides makes on_key_zero fire: "zero" (the compile would
/// divide by it), "big" (no control point is that large, the constants are something else), or
/// nullptr when both look right.
constexpr const char* StrideTrigger(u32 ls_stride, u32 hs_cp_stride) {
    if (ls_stride == 0 || hs_cp_stride == 0) {
        return "zero";
    }
    if (ls_stride > MaxTessStride || hs_cp_stride > MaxTessStride) {
        return "big";
    }
    return nullptr;
}

/// Set by the caller of on_key_zero right before the call; printed in the draw line.
inline const char* key_trigger{"zero"};

/// Records a tessellated draw in tess_ring and counts it. Called for the hull stage of every
/// such draw. Prints TCBCHG (first 50) when one of the last 64 tessellated draws read other
/// constants at the same base for the same hull shader in this frame.
inline void NoteTessDraw(u64 hs, u64 sharp, u64 base, const u32* consts) noexcept {
    using ull = unsigned long long;
    FrameStats& s = frame_stats;
    TaskStat& t = *cur_task;
    ++s.tess;
    ++t.tess;
    if (base >= ArenaBase && base < ArenaBase + 2 * ArenaBlock) {
        const u64 rel = base - ArenaBase;
        const u32 block = rel >= ArenaBlock ? 1 : 0;
        const u64 off = rel - block * ArenaBlock;
        if (off < s.tess_min) {
            s.tess_min = off;
        }
        if (off > s.tess_max) {
            s.tess_max = off;
        }
        if (off < ArenaLow && s.max_off[block] >= ArenaHigh) {
            ++s.tess_low_late;
            ++t.tess_low_late;
        }
    } else {
        ++s.tess_out;
    }
    for (const TessDrawRec& prev : tess_ring) {
        if (prev.frame != cur_task_frame || prev.base != base || prev.hs != hs ||
            std::memcmp(prev.consts.data(), consts, sizeof(prev.consts)) == 0) {
            continue;
        }
        ++s.tess_chg;
        if (tcbchg_lines < 50) {
            ++tcbchg_lines;
            std::fprintf(stderr,
                         "TCBCHG frame=%llu lag=%lld hs=%#llx base=%#llx seq_then=%u "
                         "cursor_then=%#llx seq_now=%u cursor_now=%#llx "
                         "then=%x,%x,%x,%x,%x,%x,%x,%x,%x now=%x,%x,%x,%x,%x,%x,%x,%x,%x\n",
                         ull(cur_task_frame), static_cast<long long>(Lag()), ull(hs), ull(base),
                         prev.seq, ull(prev.cursor), submit_seq.load(std::memory_order_relaxed),
                         ull(cursor), prev.consts[0], prev.consts[1], prev.consts[2],
                         prev.consts[3], prev.consts[4], prev.consts[5], prev.consts[6],
                         prev.consts[7], prev.consts[8], consts[0], consts[1], consts[2],
                         consts[3], consts[4], consts[5], consts[6], consts[7], consts[8]);
        }
        break;
    }
    TessDrawRec& rec = tess_ring[tess_ring_next++ % tess_ring.size()];
    rec.frame = cur_task_frame;
    rec.seq = submit_seq.load(std::memory_order_relaxed);
    rec.cursor = cursor;
    rec.hs = hs;
    rec.sharp = sharp;
    rec.base = base;
    std::memcpy(rec.consts.data(), consts, sizeof(rec.consts));
    NoteArenaPtr(base);
}

/// One BADFMT line with the descriptor MapNumberConversion is about to assert on (SnormNz with a
/// data format it has no conversion for) and the parse context, wherever the descriptor is used.
inline void BadFmt(const char* what, const u32* dwords, u32 num_dwords) noexcept {
    char buf[512];
    int len = std::snprintf(buf, sizeof(buf),
                            "BADFMT what=%s seq=%u depth=%u span=%#llx-%#llx cursor=%#llx "
                            "hdr=%#x dw=",
                            what, submit_seq.load(std::memory_order_relaxed), depth,
                            static_cast<unsigned long long>(span_start),
                            static_cast<unsigned long long>(span_end),
                            static_cast<unsigned long long>(cursor), cur_header);
    for (u32 i = 0; i < num_dwords && len > 0 && len < static_cast<int>(sizeof(buf)) - 10; ++i) {
        len += std::snprintf(buf + len, sizeof(buf) - static_cast<size_t>(len), "%s%08x",
                             i != 0 ? "," : "", dwords[i]);
    }
    std::fprintf(stderr, "%s\n", buf);
}

/// A wait of the GPU thread on something the guest has to change. Declared where the wait loop
/// is, so it lives in the coroutine frame of the task and every wait has its own.
struct WaitState {
    std::chrono::steady_clock::time_point start{};
    bool started{};
    bool reported{};
};

/// The IndirectBuffer packet each nesting level of the graphics task was entered from;
/// ib_stack[1] is the packet of the top level task that leads to level 2, and so on.
inline std::array<u64, 8> ib_stack{};

/// The wait the GPU thread turned in last, for the STALLDIAG line.
inline const char* last_wait_queue{"none"};
inline const char* last_wait_kind{"none"};
inline u64 last_wait_packet{};

/// Called on every turn of a wait loop of the GPU thread. Prints one WAITDIAG line when the wait
/// has lasted 2 s: which wait, its packet and up to 8 dwords of it, the span being parsed, what
/// it polls and the value there now. For the counter waits poll is ce_count and poll_val
/// de_count.
inline void NoteWait(WaitState& state, const char* queue, const char* kind, const void* packet,
                     u64 wait_span_start, u64 wait_span_end, u64 poll, u64 poll_val) {
    last_wait_queue = queue;
    last_wait_kind = kind;
    last_wait_packet = reinterpret_cast<u64>(packet);
    const auto now = std::chrono::steady_clock::now();
    if (!state.started) {
        state.started = true;
        state.start = now;
        return;
    }
    if (state.reported || now - state.start < std::chrono::seconds(2)) {
        return;
    }
    state.reported = true;

    // Never read past the span: the packet may be the last thing mapped.
    const u64 addr = reinterpret_cast<u64>(packet);
    const bool in_span = addr >= wait_span_start && addr < wait_span_end;
    u64 num_dw = in_span ? (wait_span_end - addr) / sizeof(u32) : 2;
    if (num_dw > 8) {
        num_dw = 8;
    }
    u32 dw[8]{};
    std::memcpy(dw, packet, num_dw * sizeof(u32));
    const long long waited_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - state.start).count();
    std::fprintf(stderr,
                 "WAITDIAG t=%ld queue=%s kind=%s waited_ms=%lld seq=%u depth=%u packet=%#llx "
                 "span=%#llx-%#llx packet_in_span=%d poll=%#llx poll_val=%#llx "
                 "ib=%#llx,%#llx,%#llx ndw=%u dw=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                 static_cast<long>(std::time(nullptr)), queue, kind, waited_ms,
                 submit_seq.load(std::memory_order_relaxed), depth,
                 static_cast<unsigned long long>(addr),
                 static_cast<unsigned long long>(wait_span_start),
                 static_cast<unsigned long long>(wait_span_end), static_cast<int>(in_span),
                 static_cast<unsigned long long>(poll), static_cast<unsigned long long>(poll_val),
                 static_cast<unsigned long long>(ib_stack[1]),
                 static_cast<unsigned long long>(ib_stack[2]),
                 static_cast<unsigned long long>(ib_stack[3]), static_cast<u32>(num_dw), dw[0],
                 dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7]);
}

} // namespace TessDiag
