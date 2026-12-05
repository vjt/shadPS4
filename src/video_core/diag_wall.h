// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string_view>
#include <utility>
#include <fmt/format.h>
#include "common/types.h"

// test: images and page watchers over memory that gets GPU mapped. DIAGWALL lines on stderr.
namespace DiagWall {

/// What Rasterizer::MapMemory does to the range, from the environment (SHADPS4_DIAGWALL).
enum class Mode : u32 {
    Observe, ///< Nothing.
    Tex,     ///< TextureCache::InvalidateMemory: images dirty from the CPU and untracked.
    Untrack, ///< Images untracked, not dirty.
    Dirty,   ///< Images dirty from the CPU, not untracked.
    Protect, ///< The pages get the protection their watchers ask for; images untouched.
};

inline Mode GetMode() {
    static const Mode mode = [] {
        const char* env = std::getenv("SHADPS4_DIAGWALL");
        const std::string_view value = env ? env : "";
        if (value == "tex") {
            return Mode::Tex;
        }
        if (value == "untrack") {
            return Mode::Untrack;
        }
        if (value == "dirty") {
            return Mode::Dirty;
        }
        if (value == "protect") {
            return Mode::Protect;
        }
        return Mode::Observe;
    }();
    return mode;
}

inline const char* ModeName() {
    switch (GetMode()) {
    case Mode::Tex:
        return "tex";
    case Mode::Untrack:
        return "untrack";
    case Mode::Dirty:
        return "dirty";
    case Mode::Protect:
        return "protect";
    default:
        return "observe";
    }
}

/// Milliseconds since the first line.
inline u64 Ms() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start)
        .count();
}

/// True for the first `limit` calls.
inline bool Allow(std::atomic<u32>& lines, u32 limit) {
    return lines.fetch_add(1, std::memory_order_relaxed) < limit;
}

struct Counters {
    std::atomic<u64> maps{};              ///< Rasterizer::MapMemory calls
    std::atomic<u64> map_bytes{};         ///< their bytes
    std::atomic<u64> maps_again{};        ///< with bytes that were GPU mapped already
    std::atomic<u64> maps_images{};       ///< with images registered on the range
    std::atomic<u64> images_at_map{};     ///< those images
    std::atomic<u64> tracked_at_map{};    ///< of them, tracked
    std::atomic<u64> clean_at_map{};      ///< of them, not dirty
    std::atomic<u64> maps_watched{};      ///< with write watchers on the range
    std::atomic<u64> pages_at_map{};      ///< those pages
    std::atomic<u64> unmaps{};            ///< Rasterizer::UnmapMemory calls
    std::atomic<u64> unmap_bytes{};       ///< their bytes
    std::atomic<u64> unmap_images{};      ///< images they freed
    std::atomic<u64> unmap_pages_left{};  ///< pages still watched after them
    std::atomic<u64> tracks_unmapped{};   ///< TrackImage of a range not fully GPU mapped
    std::atomic<u64> buffer_unmapped{};   ///< buffer tracker watching pages not GPU mapped
    std::atomic<u64> heals{};             ///< faults that invalidated an image tracked unmapped
    std::atomic<u64> heals_gpu{};         ///< of them, on a page modified from the GPU
    std::atomic<u64> stale_images{};      ///< clean images whose guest memory changed
    std::atomic<u64> invalidate_skips{};  ///< InvalidateMemory dropped: range partly mapped
    std::atomic<u64> write_faults{};      ///< InvalidateMemory calls of one page or less
    std::atomic<u64> write_faults_gpu{};  ///< of them, on a page modified from the GPU
    std::atomic<u64> read_faults{};       ///< Rasterizer::ReadMemory calls
    std::atomic<u64> dmem_alias{};        ///< direct memory mapped while mapped elsewhere
    std::atomic<u64> dmem_again{};        ///< direct memory mapped again after an unmap
};
inline Counters counters;

template <typename... Args>
void Print(fmt::format_string<Args...> format, Args&&... args) {
    fmt::print(stderr, "DIAGWALL t={} {}\n", Ms(),
               fmt::format(format, std::forward<Args>(args)...));
}

} // namespace DiagWall
