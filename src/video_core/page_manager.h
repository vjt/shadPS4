// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include "common/alignment.h"
#include "common/types.h"
#include "video_core/buffer_cache/region_definitions.h"

namespace Vulkan {
class Rasterizer;
}

namespace VideoCore {

struct UffdImpl;
struct SignalImpl;

enum class PageOp : s8 {
    None = 0,
    Track = 1,
    Untrack = -1,
};

/// test: who is changing page watchers on this thread, for WATCHOWNER.
struct DbgWatchOwner {
    const char* tag = "?"; ///< Function that takes or releases the watcher.
    u64 a = 0;             ///< Image: guest address. Buffer tracker: address of the request.
    u64 b = 0;             ///< Image: uid. Buffer tracker: size of the request.
    u8 kind = 0;           ///< 0 other, 1 image, 2 buffer tracker.
};
inline thread_local DbgWatchOwner dbg_watch_owner;
/// test: the entry point the thread is in (unmap, fault, buffer bind), for WATCHOWNER.
inline thread_local const char* dbg_watch_ctx = "-";

/// test: order of the GPU submits and of the unmaps as the guest makes them, and the submit
/// the GPU thread is running (0 = none).
inline std::atomic<u64> dbg_watch_order{0};
inline thread_local u64 dbg_watch_submit = 0;

struct DbgWatchScope {
    DbgWatchScope(u8 kind, const char* tag, u64 a, u64 b) : prev(dbg_watch_owner) {
        dbg_watch_owner = DbgWatchOwner{tag, a, b, kind};
    }
    ~DbgWatchScope() {
        dbg_watch_owner = prev;
    }
    DbgWatchOwner prev;
};

struct DbgWatchCtx {
    explicit DbgWatchCtx(const char* ctx) : prev(dbg_watch_ctx) {
        dbg_watch_ctx = ctx;
    }
    ~DbgWatchCtx() {
        dbg_watch_ctx = prev;
    }
    const char* prev;
};

class PageManager {
    static constexpr size_t PM_PAGE_BITS = 12;
    static constexpr size_t PM_PAGE_SIZE = 1ULL << PM_PAGE_BITS;

public:
    explicit PageManager(Vulkan::Rasterizer* rasterizer);
    ~PageManager();

    /// Register a range of mapped gpu memory.
    void OnGpuMap(VAddr address, size_t size);

    /// Unregister a range of gpu memory that was unmapped.
    void OnGpuUnmap(VAddr address, size_t size);

    /// Updates watches in the pages touching the specified region.
    void UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) const;

    /// Updates watches in the pages touching the inclusive bounds using a mask.
    void UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                     const RegionBits& write_mask, const RegionBits& read_mask,
                                     PageOp write_op, PageOp read_op) const;

    /// test: bytes of the range inside the GPU mapped ranges, first address outside them.
    u64 DbgMappedBytes(VAddr addr, u64 size, VAddr* hole) const;

    /// test: pages of the range with write watchers, the first one and its count.
    u32 DbgWatchedPages(VAddr addr, u64 size, VAddr* first, u32* watchers) const;

    /// test: number of the last PageManager call that changed write watchers.
    u32 DbgSeq() const;

    /// test: remembers a map or an unmap of GPU memory. seq = DbgSeq() on entry to the unmap,
    /// after the buffer cache, after the texture cache, after the range left the mapped ranges.
    /// order = its dbg_watch_order, thread = DbgThreadId() of its caller (-1 = this thread).
    void DbgNoteRange(bool is_map, VAddr addr, u64 size, const std::array<u32, 4>& seq,
                      u64 order = 0, s32 thread = -1) const;

    /// test: number of the calling thread in the WATCHOWNER and STALETRACK lines.
    u8 DbgThreadId() const;

    /// test: WATCHOWNER, who holds the write watchers found on a range being mapped or
    /// left on a range just unmapped.
    void DbgWatchOwners(bool is_map, VAddr addr, u64 size) const;

    /// Returns page aligned address.
    static constexpr VAddr GetPageAddr(VAddr addr) {
        return Common::AlignDown(addr, PM_PAGE_SIZE);
    }

    /// Returns address of the next page.
    static constexpr VAddr GetNextPageAddr(VAddr addr) {
        return Common::AlignUp(addr + 1, PM_PAGE_SIZE);
    }

    static constexpr size_t GetPageSize() {
        return PM_PAGE_SIZE;
    }

private:
    friend struct UffdImpl;
    friend struct SignalImpl;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace VideoCore
