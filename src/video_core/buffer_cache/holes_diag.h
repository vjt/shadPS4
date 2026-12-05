// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Diagnostics only: what buffers that meet an unmapped hole cost. Not for upstream.
//
// HOLES_MODE=prt (default) binds past holes inside PRT apertures, =all everywhere, =none nowhere.
// Every 10 s, on stderr (counters are per interval, a/b/c = plain obtain / first run of a buffer
// with holes / its runs past the first hole):
//   DIAGHOLES t mode submits obtains stream hole_obtains hole_runs up_mb up_ranges resident_mb
//             faults faults_rest protects clamped(buffers/vertex/index)
//   DIAGSHARP the 24 most bound sharps that met a hole: kind (0 buffer, 1 vertex, 2 index), shader
//             hash and ssbo number (the cached SPIR-V names them the same), V# fields, last address,
//             first = bytes up to the first hole, bound = bytes bound, all = bytes up to the last
//             mapped address in the sharp.
// faults = CPU write faults on tracked GPU memory; faults_rest = those at addresses that lie past
// the first hole of some sharp (registered in every mode, so that modes compare).

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <boost/icl/interval_set.hpp>
#include <fmt/core.h>

#include "common/types.h"

namespace HolesDiag {

enum Ctx : u32 { Plain, HoleFirst, HoleRest, NumCtx };
enum Mode : u32 { ModePrt, ModeAll, ModeNone };

inline Mode GetMode() {
    static const Mode mode = [] {
        const char* env = std::getenv("HOLES_MODE");
        const std::string_view value = env ? env : "prt";
        return value == "all" ? ModeAll : value == "none" ? ModeNone : ModePrt;
    }();
    return mode;
}

struct Counters {
    std::atomic<u64> submits{};
    std::atomic<u64> obtains{};
    std::atomic<u64> stream{};
    std::atomic<u64> hole_obtains{};
    std::atomic<u64> hole_runs{};
    std::atomic<u64> upload_bytes[NumCtx]{};
    std::atomic<u64> upload_ranges[NumCtx]{};
    std::atomic<u64> resident_bytes[NumCtx]{};
    std::atomic<u64> faults{};
    std::atomic<u64> faults_rest{};
    std::atomic<u64> protects{};
    std::atomic<u64> clamped[3]{};
};
inline Counters g;

// Set by BufferCache::ObtainBuffer on the GPU thread.
inline thread_local Ctx ctx = Plain;

// Set by every Rasterizer::MappedSize call, read by its caller.
struct Last {
    bool clamped{};
    u64 first{};
    u64 bound{};
    u64 all{};
};
inline thread_local Last last;

inline std::shared_mutex rest_mutex;
inline boost::icl::interval_set<VAddr> rest_ranges;

inline void AddRest(VAddr addr, u64 size) {
    const auto range = boost::icl::interval_set<VAddr>::interval_type::right_open(addr, addr + size);
    {
        std::shared_lock lk{rest_mutex};
        if (boost::icl::contains(rest_ranges, range)) {
            return;
        }
    }
    std::unique_lock lk{rest_mutex};
    rest_ranges += range;
}

inline void Fault(VAddr addr) {
    ++g.faults;
    std::shared_lock lk{rest_mutex};
    if (rest_ranges.find(addr) != rest_ranges.end()) {
        ++g.faults_rest;
    }
}

struct SharpStat {
    u64 n{};
    u32 stage{};
    u32 stride{};
    u32 records{};
    bool written{};
    VAddr addr{};
    Last last{};
};
using SharpKey = std::tuple<u32, u64, u32>;
inline std::mutex sharp_mutex;
inline std::map<SharpKey, SharpStat> sharps;

inline void Sharp(u32 kind, u64 hash, u32 binding, u32 stage, u32 stride, u32 records,
                  bool written, VAddr addr) {
    ++g.clamped[kind];
    std::scoped_lock lk{sharp_mutex};
    auto& stat = sharps[SharpKey{kind, hash, binding}];
    ++stat.n;
    stat.stage = stage;
    stat.stride = stride;
    stat.records = records;
    stat.written = written;
    stat.addr = addr;
    stat.last = last;
}

inline void Dump() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point start = Clock::now();
    static Clock::time_point next = start + std::chrono::seconds(10);
    const auto now = Clock::now();
    if (now < next) {
        return;
    }
    next = now + std::chrono::seconds(10);
    const auto take = [](std::atomic<u64>& value) { return value.exchange(0); };
    const auto mb = [](std::atomic<u64>& value) { return value.exchange(0) >> 20; };
    const u64 seconds = std::chrono::duration_cast<std::chrono::seconds>(now - start).count();
    fmt::print(stderr,
               "DIAGHOLES t={} mode={} submits={} obtains={} stream={} hole_obtains={} "
               "hole_runs={} up_mb={}/{}/{} up_ranges={}/{}/{} resident_mb={}/{}/{} faults={} "
               "faults_rest={} protects={} clamped={}/{}/{}\n",
               seconds, u32(GetMode()), take(g.submits), take(g.obtains), take(g.stream),
               take(g.hole_obtains), take(g.hole_runs), mb(g.upload_bytes[0]),
               mb(g.upload_bytes[1]), mb(g.upload_bytes[2]), take(g.upload_ranges[0]),
               take(g.upload_ranges[1]), take(g.upload_ranges[2]), mb(g.resident_bytes[0]),
               mb(g.resident_bytes[1]), mb(g.resident_bytes[2]), take(g.faults),
               take(g.faults_rest), take(g.protects), take(g.clamped[0]), take(g.clamped[1]),
               take(g.clamped[2]));

    std::vector<std::pair<SharpKey, SharpStat>> top;
    {
        std::scoped_lock lk{sharp_mutex};
        top.assign(sharps.begin(), sharps.end());
    }
    const size_t distinct = top.size();
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
    if (top.size() > 24) {
        top.resize(24);
    }
    for (const auto& [key, stat] : top) {
        fmt::print(stderr,
                   "DIAGSHARP kind={} hash={:#018x} ssbo={} stage={} n={} stride={} records={:#x} "
                   "written={} addr={:#x} first={:#x} bound={:#x} all={:#x}\n",
                   std::get<0>(key), std::get<1>(key), std::get<2>(key), stat.stage, stat.n,
                   stat.stride, stat.records, stat.written, stat.addr, stat.last.first,
                   stat.last.bound, stat.last.all);
    }
    fmt::print(stderr, "DIAGSHARP distinct={}\n", distinct);
}

} // namespace HolesDiag
