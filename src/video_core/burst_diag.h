// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#include "common/types.h"
#include "video_core/amdgpu/liverpool.h"

#ifdef __linux__
#include <cerrno>
#include <dirent.h>
#include <execinfo.h>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>
#endif

// Test only: catches a burst of anonymous memory from inside the process. A thread reads RssAnon
// every 100 ms; when it grew by StepKb since the last sample, or by SlowStepKb over the last
// second, the GPU thread and the two guest threads that stay busy in a frozen Miles Morales get a
// signal whose handler writes their return addresses, Rounds times RoundMs apart. Include from
// one translation unit only.
namespace BurstDiag {

#ifdef __linux__

inline constexpr long long StepKb = 64 * 1024;      ///< Growth between two samples
inline constexpr long long SlowStepKb = 128 * 1024; ///< Growth over the last SlowSamples samples
inline constexpr size_t SlowSamples = 10;
inline constexpr int SampleMs = 100;
inline constexpr int Rounds = 5;
inline constexpr int RoundMs = 20;
inline constexpr u32 MaxEvents = 20;

inline std::atomic<u32> g_event{0};
inline std::atomic<u32> g_round{0};

/// A realtime signal: SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGTRAP, SIGSYS, SIGFPE, SIGUSR1 and
/// SIGVTALRM belong to Core::Signals.
inline int Signal() {
    return SIGRTMIN + 6;
}

// The handler formats by hand and writes with write(2): stdio is not safe in a signal handler,
// the interrupted thread may hold the lock of stderr.
inline size_t PutStr(char* buf, size_t pos, size_t cap, const char* str) {
    while (*str != 0 && pos + 1 < cap) {
        buf[pos++] = *str++;
    }
    return pos;
}

inline size_t PutHex(char* buf, size_t pos, size_t cap, u64 value) {
    char digits[16];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value & 0xF];
        value >>= 4;
    } while (value != 0);
    pos = PutStr(buf, pos, cap, "0x");
    while (count > 0 && pos + 1 < cap) {
        buf[pos++] = digits[--count];
    }
    return pos;
}

inline size_t PutDec(char* buf, size_t pos, size_t cap, u64 value) {
    char digits[20];
    int count = 0;
    do {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count > 0 && pos + 1 < cap) {
        buf[pos++] = digits[--count];
    }
    return pos;
}

/// Reads memory without faulting: false when any of it is unmapped or protected.
inline bool SafeRead(u64 addr, void* out, size_t size) noexcept {
    struct iovec local {};
    local.iov_base = out;
    local.iov_len = size;
    struct iovec remote {};
    remote.iov_base = reinterpret_cast<void*>(addr);
    remote.iov_len = size;
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
}

/// One BURSTBT line: the interrupted registers, the return addresses the unwinder finds (it
/// stops at guest code) and those up the frame pointer chain of the interrupted code.
inline void Handler(int, siginfo_t*, void* raw_context) {
    const int saved_errno = errno;
    char line[2048];
    const size_t cap = sizeof(line);
    size_t pos = 0;
    pos = PutStr(line, pos, cap, "BURSTBT ev=");
    pos = PutDec(line, pos, cap, g_event.load(std::memory_order_relaxed));
    pos = PutStr(line, pos, cap, " round=");
    pos = PutDec(line, pos, cap, g_round.load(std::memory_order_relaxed));
    pos = PutStr(line, pos, cap, " tid=");
    pos = PutDec(line, pos, cap, static_cast<u64>(syscall(SYS_gettid)));

    u64 frame_pointer = 0;
#if defined(__x86_64__)
    const ucontext_t* context = static_cast<const ucontext_t*>(raw_context);
    frame_pointer = static_cast<u64>(context->uc_mcontext.gregs[REG_RBP]);
    pos = PutStr(line, pos, cap, " rip=");
    pos = PutHex(line, pos, cap, static_cast<u64>(context->uc_mcontext.gregs[REG_RIP]));
    pos = PutStr(line, pos, cap, " rsp=");
    pos = PutHex(line, pos, cap, static_cast<u64>(context->uc_mcontext.gregs[REG_RSP]));
    pos = PutStr(line, pos, cap, " rbp=");
    pos = PutHex(line, pos, cap, frame_pointer);
#else
    static_cast<void>(raw_context);
#endif

    void* frames[64];
    const int num_frames = backtrace(frames, 64);
    pos = PutStr(line, pos, cap, " bt=");
    for (int i = 0; i < num_frames; ++i) {
        if (i != 0) {
            pos = PutStr(line, pos, cap, ",");
        }
        pos = PutHex(line, pos, cap, reinterpret_cast<u64>(frames[i]));
    }

    pos = PutStr(line, pos, cap, " fp=");
    u64 fp = frame_pointer;
    for (int i = 0; i < 12 && fp != 0; ++i) {
        u64 frame[2];
        if (!SafeRead(fp, frame, sizeof(frame))) {
            break;
        }
        if (i != 0) {
            pos = PutStr(line, pos, cap, ",");
        }
        pos = PutHex(line, pos, cap, frame[1]);
        if (frame[0] <= fp) {
            break;
        }
        fp = frame[0];
    }

    line[pos++] = '\n';
    const ssize_t written = write(2, line, pos);
    static_cast<void>(written);
    errno = saved_errno;
}

inline long long ReadRssAnonKb() {
    const int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char buf[4096];
    const ssize_t len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0) {
        return -1;
    }
    buf[len] = 0;
    const char* field = std::strstr(buf, "RssAnon:");
    if (field == nullptr) {
        return -1;
    }
    return std::strtoll(field + 8, nullptr, 10);
}

/// The thread of this process whose name is comm, or -1.
inline int FindTid(const char* comm) {
    DIR* dir = opendir("/proc/self/task");
    if (dir == nullptr) {
        return -1;
    }
    int found = -1;
    while (struct dirent* entry = readdir(dir)) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/self/task/%.20s/comm", entry->d_name);
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        char name[32];
        const ssize_t len = read(fd, name, sizeof(name) - 1);
        close(fd);
        if (len <= 0) {
            continue;
        }
        name[len] = 0;
        if (name[len - 1] == '\n') {
            name[len - 1] = 0;
        }
        if (std::strcmp(name, comm) == 0) {
            found = std::atoi(entry->d_name);
            break;
        }
    }
    closedir(dir);
    return found;
}

/// dl_iterate_phdr reports the executable first.
inline int FirstObject(struct dl_phdr_info* info, size_t, void* data) {
    *static_cast<u64*>(data) = static_cast<u64>(info->dlpi_addr);
    return 1;
}

/// One BURSTLIB line per loaded object with the range its segments cover: a return address of
/// BURSTBT inside start-end belongs to that object, at offset address - base.
inline int PrintObject(struct dl_phdr_info* info, size_t, void*) {
    u64 low = ~0ULL;
    u64 high = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& phdr = info->dlpi_phdr[i];
        if (phdr.p_type != PT_LOAD) {
            continue;
        }
        low = std::min<u64>(low, static_cast<u64>(phdr.p_vaddr));
        high = std::max<u64>(high, static_cast<u64>(phdr.p_vaddr) + static_cast<u64>(phdr.p_memsz));
    }
    if (high == 0) {
        low = 0;
    }
    const u64 base = static_cast<u64>(info->dlpi_addr);
    const bool named = info->dlpi_name != nullptr && info->dlpi_name[0] != 0;
    std::fprintf(stderr, "BURSTLIB base=%#llx start=%#llx end=%#llx name=%s\n",
                 static_cast<unsigned long long>(base),
                 static_cast<unsigned long long>(base + low),
                 static_cast<unsigned long long>(base + high),
                 named ? info->dlpi_name : "(executable)");
    return 0;
}

inline void Run(AmdGpu::Liverpool* liverpool) {
    // The first call loads the unwinder: do it outside of any signal handler.
    void* warm_up[4];
    backtrace(warm_up, 4);

    const int sig = Signal();
    struct sigaction action {};
    action.sa_sigaction = Handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    const bool installed = sigaction(sig, &action, nullptr) == 0;

    u64 base = 0;
    dl_iterate_phdr(FirstObject, &base);
    std::fprintf(stderr,
                 "BURSTDIAG start base=%#llx pid=%d signal=%d installed=%d step_kb=%lld "
                 "slow_step_kb=%lld\n",
                 static_cast<unsigned long long>(base), static_cast<int>(getpid()), sig,
                 static_cast<int>(installed), StepKb, SlowStepKb);
    if (!installed) {
        return;
    }

    // The last SlowSamples samples, oldest at slow_next.
    long long last = ReadRssAnonKb();
    std::array<long long, SlowSamples> slow{};
    slow.fill(last);
    size_t slow_next = 0;
    u32 events = 0;
    while (events < MaxEvents) {
        std::this_thread::sleep_for(std::chrono::milliseconds(SampleMs));
        const long long now = ReadRssAnonKb();
        if (now < 0) {
            continue;
        }
        const long long step = last < 0 ? 0 : now - last;
        const long long oldest = slow[slow_next];
        const long long slow_step = oldest < 0 ? 0 : now - oldest;
        last = now;
        slow[slow_next] = now;
        slow_next = (slow_next + 1) % SlowSamples;
        if (step < StepKb && slow_step < SlowStepKb) {
            continue;
        }

        ++events;
        g_event.store(events, std::memory_order_relaxed);
        const int tids[3] = {
            FindTid("shadPS4:GpuComm"),
            FindTid("Game:Main"),
            FindTid("Render Thread"),
        };
        std::fprintf(stderr,
                     "BURST ev=%u t=%ld rss_anon_kb=%lld step_kb=%lld slow_step_kb=%lld "
                     "gpu_tid=%d main_tid=%d render_tid=%d\n",
                     events, static_cast<long>(std::time(nullptr)), now, step, slow_step, tids[0],
                     tids[1], tids[2]);
        for (int round = 0; round < Rounds; ++round) {
            g_round.store(static_cast<u32>(round), std::memory_order_relaxed);
            u32 num_submits = 0;
            u32 num_commands = 0;
            s32 gfx_queue = -1;
            liverpool->DiagCounts(num_submits, gfx_queue, num_commands);
            std::fprintf(stderr,
                         "BURSTCNT ev=%u round=%d num_submits=%u gfx_queue=%d num_commands=%u "
                         "rss_anon_kb=%lld\n",
                         events, round, num_submits, gfx_queue, num_commands, ReadRssAnonKb());
            for (const int tid : tids) {
                if (tid > 0) {
                    syscall(SYS_tgkill, static_cast<long>(getpid()), static_cast<long>(tid),
                            static_cast<long>(sig));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(RoundMs));
        }
        // Once, after the rounds so they are not delayed: where every object is loaded, the
        // driver included.
        if (events == 1) {
            dl_iterate_phdr(PrintObject, nullptr);
        }
        // The growth during the rounds belongs to this event.
        last = ReadRssAnonKb();
        slow.fill(last);
    }
}

/// Starts the watcher; it lives as long as the process.
inline void Start(AmdGpu::Liverpool* liverpool) {
    std::thread(Run, liverpool).detach();
}

#else

inline void Start(AmdGpu::Liverpool*) {}

#endif

} // namespace BurstDiag
