// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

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
    u64 DbgMappedBytes(VAddr addr, u64 size, VAddr* hole = nullptr) const;

    struct DbgWatch {
        u32 write_pages{}; ///< Pages with write watchers.
        u32 read_pages{};  ///< Pages with read watchers.
        u32 max_write{};   ///< Highest write watcher count.
        VAddr first{};     ///< First page with write watchers.
        u32 first_write{}; ///< Its count.
    };

    /// test: the watchers on the pages of the range.
    DbgWatch DbgWatchers(VAddr addr, u64 size) const;

    /// test: gives the mapped pages of the range the protection their watchers ask for.
    /// Returns the pages protected.
    u64 DbgReprotect(VAddr addr, u64 size) const;

    struct DbgAudit {
        u64 watched{};     ///< GPU mapped pages with write watchers.
        u64 writable{};    ///< Of them, the ones the host leaves writable.
        VAddr first{};     ///< Lowest writable one.
        VAddr last{};      ///< Highest writable one.
        u32 first_write{}; ///< Watchers of the lowest one.
        u64 vmas{};        ///< Lines of /proc/self/maps.
    };

    /// test: compares the write watchers of the GPU mapped pages with the protection the host
    /// has on them (/proc/self/maps; the watchers must protect through mprotect).
    DbgAudit DbgAuditProtection() const;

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
