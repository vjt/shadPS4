// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdio>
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
/// submit_seq of the last IT_CLEAR_STATE: registers written before it are gone.
inline u32 clear_state_seq{};

/// May run on any thread: a torn entry is accepted.
inline void Log(u64 addr, u64 size, Kind kind) noexcept {
    const u32 slot = ring_next.fetch_add(1, std::memory_order_relaxed) % RingSize;
    ring[slot] = WriteBack{addr, static_cast<u32>(size), static_cast<u32>(kind),
                           submit_seq.load(std::memory_order_relaxed)};
}

// Parse context of Liverpool::ProcessGraphics.
inline u32 depth{};
inline u64 span_start{};
inline u64 span_end{};
inline u64 cursor{};
inline u32 cur_header{};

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

} // namespace TessDiag
