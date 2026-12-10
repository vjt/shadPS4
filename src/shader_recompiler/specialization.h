// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <bitset>
#include <cstdio>
#include <ctime>

#include "common/types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/sharp_diag.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/tess_diag.h"

namespace Shader {

struct VsAttribSpecialization {
    u32 divisor{};
    AmdGpu::NumberClass num_class{};
    AmdGpu::DataFormat data_format{};
    AmdGpu::CompMapping dst_sel{};

    bool operator==(const VsAttribSpecialization&) const = default;
};

struct BufferSpecialization {
    u32 stride : 14;
    u32 is_formatted : 1;
    u32 swizzle_enable : 1;
    u32 data_format : 6;
    u32 num_format : 4;
    u32 index_stride : 2;
    u32 element_size : 2;
    AmdGpu::CompMapping dst_sel{};
    AmdGpu::NumberConversion num_conversion{};

    bool operator==(const BufferSpecialization& other) const {
        return stride == other.stride && is_formatted == other.is_formatted &&
               swizzle_enable == other.swizzle_enable &&
               (!is_formatted ||
                (data_format == other.data_format && num_format == other.num_format &&
                 dst_sel == other.dst_sel && num_conversion == other.num_conversion)) &&
               (!swizzle_enable ||
                (index_stride == other.index_stride && element_size == other.element_size));
    }
};

struct ImageSpecialization {
    AmdGpu::ImageType type = AmdGpu::ImageType::Color2D;
    bool is_integer = false;
    bool is_storage = false;
    bool is_srgb = false;
    AmdGpu::DataFormat data_format{};
    AmdGpu::CompMapping dst_sel{};
    AmdGpu::NumberConversion num_conversion{};
    // FIXME any pipeline cache changes needed?
    u32 num_bindings = 0;

    bool operator==(const ImageSpecialization&) const = default;
};

struct FMaskSpecialization {
    u32 width;
    u32 height;

    bool operator==(const FMaskSpecialization&) const = default;
};

struct SamplerSpecialization {
    u8 force_unnormalized : 1;
    u8 force_degamma : 1;

    bool operator==(const SamplerSpecialization&) const = default;
};

/**
 * Alongside runtime information, this structure also checks bound resources
 * for compatibility. Can be used as a key for storing shader permutations.
 * Is separate from runtime information, because resource layout can only be deduced
 * after the first compilation of a module.
 */
struct StageSpecialization {
    static constexpr size_t MaxStageResources = 128;

    const Info* info{};
    RuntimeInfo runtime_info{};
    std::bitset<MaxStageResources> bitset{};
    Gcn::FetchShaderData fetch_shader_data{};
    SmallVector<VsAttribSpecialization, 32> vs_attribs;
    SmallVector<BufferSpecialization, 16> buffers;
    SmallVector<ImageSpecialization, 16> images;
    SmallVector<FMaskSpecialization, 8> fmasks;
    SmallVector<SamplerSpecialization, 16> samplers;
    Backend::Bindings start{};

    StageSpecialization() = default;
    StageSpecialization(const Info& info_, RuntimeInfo runtime_info_, const Profile& profile_,
                        Backend::Bindings start_)
        : info{&info_}, runtime_info{runtime_info_}, start{start_} {
        if (info_.sw_stage == SwStage::Vertex && Gcn::ParseFetchShader(info_, fetch_shader_data)) {
            // Specialize shader on VS input number types to follow spec.
            ForEachSharp(vs_attribs, fetch_shader_data.attributes,
                         [this](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                             using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
                             if (const auto step_rate = desc.GetStepRate();
                                 step_rate != InstanceIdType::None) {
                                 spec.divisor = step_rate == InstanceIdType::OverStepRate0
                                                    ? runtime_info.sw.vs.step_rate_0
                                                    : (step_rate == InstanceIdType::OverStepRate1
                                                           ? runtime_info.sw.vs.step_rate_1
                                                           : 1);
                             }
                             spec.num_class = AmdGpu::GetNumberClass(sharp.GetNumberFmt());
                             spec.data_format = AmdGpu::DataFormat(sharp.data_format);
                             spec.dst_sel = sharp.DstSelect();
                         });
        }
        u32 binding{};
        ForEachSharp(binding, buffers, info->buffers,
                     [this](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                         spec.stride = sharp.GetStride();
                         spec.is_formatted = desc.is_formatted;
                         spec.swizzle_enable = sharp.swizzle_enable;
                         if (spec.is_formatted) {
                             spec.data_format = sharp.data_format;
                             spec.num_format = static_cast<u32>(sharp.GetNumberFmt());
                             spec.dst_sel = sharp.DstSelect();
                             // Test only: where the V# that asserts below was read from.
                             if (AmdGpu::IsUnmappedSnormNz(
                                     AmdGpu::NumberFormat(sharp.num_format),
                                     AmdGpu::DataFormat(sharp.data_format))) {
                                 SharpDiag::DumpSharp(
                                     "BADFMT", SharpDiag::next_id.fetch_add(1) + 1, *info, "buf",
                                     static_cast<u32>(&desc - info->buffers.data()),
                                     desc.sharp_fetch, true);
                             }
                             spec.num_conversion = sharp.GetNumberConversion();
                         }
                         if (spec.swizzle_enable) {
                             spec.index_stride = sharp.index_stride;
                             spec.element_size = sharp.element_size;
                         }
                     });
        ForEachSharp(binding, images, info->images,
                     [&](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         spec.type = sharp.GetViewType(desc.is_array);
                         spec.is_integer = AmdGpu::IsInteger(sharp.GetNumberFmt());
                         spec.is_storage = desc.is_written;
                         if (spec.is_storage) {
                             spec.data_format = AmdGpu::DataFormat(sharp.data_format);
                             spec.dst_sel = sharp.DstSelect();
                         } else {
                             spec.is_srgb = sharp.GetNumberFmt() == AmdGpu::NumberFormat::Srgb;
                         }
                         // Test only: where the T# that asserts below was read from.
                         if (AmdGpu::IsUnmappedSnormNz(AmdGpu::NumberFormat(sharp.num_format),
                                                       AmdGpu::DataFormat(sharp.data_format))) {
                             SharpDiag::DumpSharp(
                                 "BADFMT", SharpDiag::next_id.fetch_add(1) + 1, *info, "img",
                                 static_cast<u32>(&desc - info->images.data()), desc.sharp_fetch,
                                 true);
                         }
                         spec.num_conversion = sharp.GetNumberConversion();
                         spec.num_bindings = desc.NumBindings(*info);
                     });
        ForEachSharp(binding, fmasks, info->fmasks,
                     [](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         spec.width = sharp.width;
                         spec.height = sharp.height;
                     });
        ForEachSharp(samplers, info->samplers,
                     [](auto& spec, const auto& desc, AmdGpu::Sampler sharp) {
                         spec.force_unnormalized = sharp.force_unnormalized;
                         spec.force_degamma = sharp.force_degamma;
                     });

        // Initialize runtime_info fields that rely on analysis in tessellation passes
        if (info->sw_stage == SwStage::TessellationControl ||
            info->sw_stage == SwStage::TessellationEval) {
            TessellationDataConstantBuffer tess_constants{};
            info->ReadTessConstantBuffer(tess_constants);
            runtime_info.InitFromTessConstants(tess_constants);
            if (info->sw_stage == SwStage::TessellationControl) {
                // Test only: every tessellated draw goes into the ring of the TESSDIAG2 dump.
                const u32 diag_ptr = static_cast<u32>(info->tess_consts_ptr_base);
                const u32 diag_off = static_cast<u32>(info->tess_consts_dword_offset);
                const u32* diag_table = info->user_data.data();
                if (diag_ptr != IR::NumScalarRegs) {
                    u64 diag_addr;
                    std::memcpy(&diag_addr, &info->user_data[diag_ptr], sizeof(diag_addr));
                    diag_table = reinterpret_cast<const u32*>(diag_addr & 0xFFFFFFFFFFFFULL);
                }
                const auto diag_vsharp = info->ReadUdReg<AmdGpu::Buffer>(diag_ptr, diag_off);
                TessDiag::NoteTessDraw(info->pgm_hash,
                                       reinterpret_cast<u64>(diag_table + diag_off),
                                       diag_vsharp.base_address,
                                       reinterpret_cast<const u32*>(&tess_constants));
            }
            static std::atomic<int> tessdiag_zero{0};
            const char* const tessdiag_trigger =
                TessDiag::StrideTrigger(tess_constants.ls_stride, tess_constants.hs_cp_stride);
            if (tessdiag_trigger != nullptr && tessdiag_zero.fetch_add(1) < 50) {
                const u32* u = reinterpret_cast<const u32*>(&tess_constants);
                std::fprintf(stderr,
                             "TESSDIAG t=%ld key-%s pgm=%#llx stage=%u used=%x,%x,%x,%x,%x,%x,%x,"
                             "%x,%x lag=%lld\n",
                             long(std::time(nullptr)), tessdiag_trigger,
                             (unsigned long long)info->pgm_hash, u32(info->sw_stage), u[0], u[1],
                             u[2], u[3], u[4], u[5], u[6], u[7], u[8],
                             static_cast<long long>(TessDiag::Lag()));
            }
            if (tessdiag_trigger != nullptr && TessDiag::on_key_zero) {
                TessDiag::key_trigger = tessdiag_trigger;
                const u32 ptr_base = static_cast<u32>(info->tess_consts_ptr_base);
                const s32 ptr_index =
                    ptr_base == IR::NumScalarRegs ? -1 : static_cast<s32>(ptr_base);
                TessDiag::on_key_zero(info->user_data.data(), ptr_index,
                                      static_cast<u32>(info->tess_consts_dword_offset),
                                      info->pgm_hash, static_cast<u32>(info->sw_stage));
            }
        }
    }

    void ForEachSharp(auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                continue;
            }
            func(spec, desc, sharp);
        }
    }

    void ForEachSharp(u32& binding, auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                binding++;
                continue;
            }
            bitset[binding++] = true;
            func(spec, desc, sharp);
        }
    }

    [[nodiscard]] bool Valid() const {
        return info != nullptr;
    }

    bool operator==(const StageSpecialization& other) const {
        if (!Valid()) {
            return false;
        }

        if (vs_attribs != other.vs_attribs) {
            return false;
        }

        if (runtime_info != other.runtime_info) {
            return false;
        }

        if (fetch_shader_data != other.fetch_shader_data) {
            return false;
        }

        if (fmasks != other.fmasks) {
            return false;
        }

        // For VS which only generates geometry and doesn't have any inputs, its start
        // bindings still may change as they depend on previously processed FS. The check below
        // handles this case and prevents generation of redundant permutations. This is also safe
        // for other types of shaders with no bindings.
        if (buffers.empty() && images.empty() && samplers.empty()) {
            return true;
        }

        if (start != other.start) {
            return false;
        }

        u32 binding{};
        for (u32 i = 0; i < buffers.size(); i++) {
            if (other.bitset[binding++] && buffers[i] != other.buffers[i]) {
                return false;
            }
        }
        for (u32 i = 0; i < images.size(); i++) {
            if (other.bitset[binding++] && images[i] != other.images[i]) {
                return false;
            }
        }

        for (u32 i = 0; i < samplers.size(); i++) {
            if (samplers[i] != other.samplers[i]) {
                return false;
            }
        }
        return true;
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
