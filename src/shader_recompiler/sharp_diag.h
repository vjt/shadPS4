// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/uio.h>
#include <unistd.h>
#endif

#include "common/types.h"
#include "shader_recompiler/info.h"
#include "video_core/tess_diag.h"

// Test only: where a V#, T# or S# of a shader was read from and what is there now, for the SHKEY
// and BADFMT lines.
namespace Shader::SharpDiag {

/// Numbers the SHKEY and BADFMT events, so their SHSHARP and SHREREAD lines can be matched.
inline std::atomic<u32> next_id{0};

/// Reads memory without faulting: false when any of it is unmapped or protected.
inline bool SafeRead(u64 addr, void* out, size_t size) noexcept {
#ifdef __linux__
    struct iovec local {};
    local.iov_base = out;
    local.iov_len = size;
    struct iovec remote {};
    remote.iov_base = reinterpret_cast<void*>(addr);
    remote.iov_len = size;
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
#else
    return false;
#endif
}

/// One line of output, built in pieces and written with a single fprintf.
struct Line {
    char buf[3072];
    size_t len{};

    void Add(const char* fmt, ...) {
        if (len >= sizeof(buf) - 1) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        const int written = std::vsnprintf(buf + len, sizeof(buf) - len, fmt, args);
        va_end(args);
        if (written > 0) {
            len = std::min(len + static_cast<size_t>(written), sizeof(buf) - 1);
        }
    }

    void Flush() {
        std::fprintf(stderr, "%.*s\n", static_cast<int>(len), buf);
        len = 0;
    }
};

/// Adds what a re-read returned: "same", "unreadable" or the dwords.
inline void AddReread(Line& line, bool ok, const std::array<u32, 8>& values,
                      const std::array<u32, 8>& first, u32 num_dwords) {
    if (!ok) {
        line.Add("unreadable");
        return;
    }
    bool same = true;
    for (u32 i = 0; i < num_dwords; ++i) {
        same = same && values[i] == first[i];
    }
    if (same) {
        line.Add("same");
        return;
    }
    for (u32 i = 0; i < num_dwords; ++i) {
        line.Add("%s%08x", i != 0 ? "," : "", values[i]);
    }
}

/// Re-reads guest memory about 1, 10 and 100 ms after a dump, from its own thread: the GPU
/// thread never waits for it. Jobs that arrive together are read together; at most MaxJobs wait.
class ReReader {
public:
    void Push(u32 id, u64 addr, u32 num_dwords, const std::array<u32, 8>& first) {
        {
            std::unique_lock<std::mutex> lk{jobs_mutex};
            if (!started) {
                started = true;
                std::thread([this] { Run(); }).detach();
            }
            if (jobs.size() >= MaxJobs) {
                ++dropped;
                return;
            }
            jobs.push_back(Job{id, addr, num_dwords, first, std::chrono::steady_clock::now()});
        }
        jobs_cv.notify_one();
    }

private:
    static constexpr size_t MaxJobs = 64;

    struct Job {
        u32 id;
        u64 addr;
        u32 num_dwords;
        std::array<u32, 8> first;
        std::chrono::steady_clock::time_point queued;
    };

    struct Result {
        std::array<std::array<u32, 8>, 3> values{};
        std::array<long long, 3> delay_ms{};
        std::array<bool, 3> ok{};
    };

    void Run() {
        const int sleeps_ms[3] = {1, 9, 90};
        for (;;) {
            std::vector<Job> batch;
            u32 lost = 0;
            {
                std::unique_lock<std::mutex> lk{jobs_mutex};
                jobs_cv.wait(lk, [this] { return !jobs.empty(); });
                batch.swap(jobs);
                lost = dropped;
                dropped = 0;
            }
            std::vector<Result> results(batch.size());
            for (size_t step = 0; step < 3; ++step) {
                std::this_thread::sleep_for(std::chrono::milliseconds(sleeps_ms[step]));
                for (size_t i = 0; i < batch.size(); ++i) {
                    const Job& job = batch[i];
                    Result& result = results[i];
                    result.ok[step] = SafeRead(job.addr, result.values[step].data(),
                                               job.num_dwords * sizeof(u32));
                    result.delay_ms[step] =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - job.queued)
                            .count();
                }
            }
            for (size_t i = 0; i < batch.size(); ++i) {
                const Job& job = batch[i];
                const Result& result = results[i];
                Line line;
                line.Add("SHREREAD id=%u addr=%#llx n=%u", job.id,
                         static_cast<unsigned long long>(job.addr), job.num_dwords);
                for (size_t step = 0; step < 3; ++step) {
                    line.Add(" +%lldms=", result.delay_ms[step]);
                    AddReread(line, result.ok[step], result.values[step], job.first,
                              job.num_dwords);
                }
                if (i == 0 && lost != 0) {
                    line.Add(" dropped=%u", lost);
                }
                line.Flush();
            }
        }
    }

    std::mutex jobs_mutex;
    std::condition_variable jobs_cv;
    std::vector<Job> jobs;
    u32 dropped{};
    bool started{};
};

/// Never destroyed: its thread waits on it for the life of the process.
inline ReReader& GetReReader() {
    static ReReader* const instance = new ReReader;
    return *instance;
}

/// Where the walker copied a flatbuf dword from.
struct Source {
    bool known{};     ///< The walker reaches the dword through offsets fixed at compile time.
    bool readable{};  ///< Every pointer on the way could be read.
    s32 root_reg{-1}; ///< User data register of the stage holding the root pointer or the value.
    u32 depth{};      ///< Pointers followed from the user data registers.
    u64 table{};      ///< Table the dword sits in; 0 = the user data registers themselves.
    u64 addr{};       ///< Address the dword was copied from.
};

inline Source Resolve(const Info& info, u32 flat_off_dw) {
    Source out{};
    if (flat_off_dw < NUM_USER_DATA_REGS) {
        out.known = true;
        out.readable = true;
        out.root_reg = static_cast<s32>(flat_off_dw);
        out.addr = reinterpret_cast<u64>(info.user_data.data() + flat_off_dw);
        return out;
    }
    for (const SrtDiagSrc& src : info.srt_diag) {
        if (src.flat_off_dw != flat_off_dw) {
            continue;
        }
        out.depth = src.depth;
        if (src.depth == 0) {
            return out;
        }
        out.root_reg = static_cast<s32>(src.path[0]);
        if (src.dynamic) {
            return out;
        }
        out.known = true;
        // The same walk as the SRT walker: the root pointer sits in two user data registers.
        u64 table = 0;
        std::memcpy(&table, info.user_data.data() + src.path[0], sizeof(table));
        table &= 0xFFFFFFFFFFFFULL;
        out.readable = true;
        for (u32 i = 1; i < src.depth; ++i) {
            u64 next = 0;
            if (!SafeRead(table + u64(src.path[i]) * sizeof(u32), &next, sizeof(next))) {
                out.readable = false;
                break;
            }
            table = next & 0xFFFFFFFFFFFFULL;
        }
        if (out.readable) {
            out.table = table;
            out.addr = table + u64(src.src_off_dw) * sizeof(u32);
        }
        return out;
    }
    return out;
}

/// Prints one SHSHARP line for a sharp of info: its raw dwords as the flatbuf has them, where
/// they were copied from, what is there now, the packet that last wrote the user data register
/// leading to it, the parse context and the emulator's own writes over it. Then the re-reads,
/// one SHREREAD line: on this thread when sync_reread (the caller is about to assert), from the
/// re-read thread otherwise.
inline void DumpSharp(const char* tag, u32 id, const Info& info, const char* kind, u32 index,
                      const auto& fetch, bool sync_reread) {
    using ull = unsigned long long;
    const u32 num_dwords = static_cast<u32>(fetch.offsets.size());
    // SharpFetch::Summary: 0 = one contiguous load, 1 = dword by dword, 2 = invalid.
    const u32 summary = static_cast<u32>(fetch.summary);
    const auto& flat = info.flattened_ud_buf;

    std::array<u32, 8> raw{};
    s32 first_idx = -1; // first dword that comes from the flatbuf
    s32 first_off = -1; // and its flatbuf offset
    for (u32 i = 0; i < num_dwords && i < raw.size() && summary != 2; ++i) {
        const bool loaded = summary == 0 || ((fetch.load_mask >> i) & 1) != 0;
        if (!loaded) {
            raw[i] = fetch.immediates[i];
            continue;
        }
        const u32 off = summary == 0 ? u32(fetch.offsets[0]) + i : u32(fetch.offsets[i]);
        raw[i] = off < flat.size() ? flat[off] : 0xDEADDEADu;
        if (first_idx < 0) {
            first_idx = static_cast<s32>(i);
            first_off = static_cast<s32>(off);
        }
    }

    const Source src = first_off >= 0 ? Resolve(info, static_cast<u32>(first_off)) : Source{};
    const bool can_read = src.known && src.readable && src.addr != 0;
    // A contiguous load is re-read whole; otherwise only the first loaded dword.
    const u32 reread_n = summary == 0 ? num_dwords : 1;
    std::array<u32, 8> first{};
    for (u32 i = 0; i < reread_n && first_idx >= 0 && u32(first_idx) + i < raw.size(); ++i) {
        first[i] = raw[u32(first_idx) + i];
    }
    std::array<u32, 8> now{};
    const bool now_ok = can_read && SafeRead(src.addr, now.data(), reread_n * sizeof(u32));

    // The packet that last wrote the user data register.
    s64 sh_reg = -1;
    if (TessDiag::sh_reg_base != nullptr && src.root_reg >= 0) {
        sh_reg = (info.user_data.data() - TessDiag::sh_reg_base) + src.root_reg;
    }
    const bool reg_ok = sh_reg >= 0 && sh_reg < s64(TessDiag::NumShRegs);
    TessDiag::RegSource reg_src{};
    if (reg_ok) {
        reg_src = TessDiag::sh_source[static_cast<size_t>(sh_reg)];
    }

    // The emulator's own writes over the sharp, newest first.
    u32 ring_hits = 0;
    u32 newest_age = 0;
    TessDiag::WriteBack newest{};
    if (can_read) {
        const u32 next = TessDiag::ring_next.load(std::memory_order_relaxed);
        const u32 filled = next < TessDiag::RingSize ? next : TessDiag::RingSize;
        const u64 size = u64(reread_n) * sizeof(u32);
        for (u32 age = 0; age < filled; ++age) {
            const TessDiag::WriteBack e = TessDiag::ring[(next - 1 - age) % TessDiag::RingSize];
            if (e.addr < src.addr + size && src.addr < e.addr + e.size) {
                if (ring_hits == 0) {
                    newest = e;
                    newest_age = age;
                }
                ++ring_hits;
            }
        }
    }

    const u64 span_start = TessDiag::span_start;
    const u64 span_end = TessDiag::span_end;
    const auto in_span = [&](u64 addr) { return addr >= span_start && addr < span_end; };

    Line line;
    line.Add("SHSHARP tag=%s id=%u t=%ld pgm=%#llx hwstage=%u kind=%s idx=%u summary=%u raw=", tag,
             id, long(std::time(nullptr)), ull(info.pgm_hash), u32(info.hw_stage), kind, index,
             summary);
    for (u32 i = 0; i < num_dwords && i < raw.size(); ++i) {
        line.Add("%s%08x", i != 0 ? "," : "", raw[i]);
    }
    line.Add(" flat_off=%d root_reg=%d depth=%u known=%d readable=%d table=%#llx addr=%#llx now=",
             first_off, src.root_reg, src.depth, int(src.known), int(src.readable), ull(src.table),
             ull(src.addr));
    AddReread(line, now_ok, now, first, reread_n);
    line.Add(" seq=%u clear_seq=%u depth=%u span=%#llx-%#llx cursor=%#llx hdr=%#x addr_in_span=%d",
             TessDiag::submit_seq.load(std::memory_order_relaxed), TessDiag::clear_state_seq,
             TessDiag::depth, ull(span_start), ull(span_end), ull(TessDiag::cursor),
             TessDiag::cur_header, int(can_read && in_span(src.addr)));
    if (reg_ok) {
        line.Add(" sh_reg=%#llx reg_packet=%#llx reg_seq=%u reg_queue=%u reg_packet_in_span=%d",
                 ull(sh_reg), ull(reg_src.packet), reg_src.seq, reg_src.queue,
                 int(in_span(reg_src.packet)));
    } else {
        line.Add(" sh_reg=none");
    }
    line.Add(" ring_hits=%u", ring_hits);
    if (ring_hits != 0) {
        const char* ring_kind =
            newest.kind < TessDiag::KindNames.size() ? TessDiag::KindNames[newest.kind] : "torn";
        line.Add(" ring_newest=%s:%#llx+%#x:seq%u:age%u", ring_kind, ull(newest.addr), newest.size,
                 newest.seq, newest_age);
    }
    line.Flush();

    if (!can_read) {
        return;
    }
    if (!sync_reread) {
        GetReReader().Push(id, src.addr, reread_n, first);
        return;
    }
    const int sleeps_ms[3] = {1, 9, 90};
    const int total_ms[3] = {1, 10, 100};
    line.Add("SHREREAD id=%u addr=%#llx n=%u", id, ull(src.addr), reread_n);
    for (u32 step = 0; step < 3; ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(sleeps_ms[step]));
        std::array<u32, 8> values{};
        const bool ok = SafeRead(src.addr, values.data(), reread_n * sizeof(u32));
        line.Add(" +%dms=", total_ms[step]);
        AddReread(line, ok, values, first, reread_n);
    }
    line.Flush();
}

} // namespace Shader::SharpDiag
