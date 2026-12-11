// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf(palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
#include <string>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/vector_math.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_deko3d/dk_common.h"
#include "video_core/renderer_deko3d/dk_rasterizer.h"
#include "video_core/renderer_deko3d/dk_shader_compiler.h"
#include "video_core/renderer_deko3d/pica_to_dk.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace Deko3D {

namespace {
// The first draws of a run, logged in detail (what is drawn, into what, with which textures).
int s_trace_draws = 60;
// Every TraceEveryFrames frames the draws of one frame are traced again, with counts since the last.
constexpr u32 TraceEveryFrames = 600;
u32 s_trace_frame = 0;
u64 s_stat_draws = 0, s_stat_depth_draws = 0, s_stat_flushes = 0, s_stat_uber = 0;
// Why a batch went to the CPU vertex path instead: geometry shader, shader topology, no vertex
// shader (the program could not be turned into GLSL, or uam rejected it), vertex data not mapped.
u64 s_stat_barriers = 0;
// The targets of the list's last draw; none at a list's start.
const DkImage* s_list_color = nullptr;
const DkImage* s_list_depth = nullptr;
bool s_list_fresh = true;
u64 s_soft_gs = 0, s_soft_topology = 0, s_soft_no_vs = 0, s_soft_vertex_data = 0;

// GPU counters around each traced draw: how many triangles reach the clipper and leave it, how many
// fragments are shaded and how many pass the depth/stencil test. Read when the list has run.
constexpr std::array<DkCounter, 4> TraceCounters = {
    DkCounter_ClipperInputPrimitives, DkCounter_ClipperOutputPrimitives,
    DkCounter_FragmentShaderInvocations, DkCounter_SamplesPassed};
constexpr u32 MaxTraceReports = 64;
constexpr u32 ReportBytes = 16;
DkMemBlock s_report_block = nullptr;
u32 s_report_count = 0;
std::array<u32, MaxTraceReports> s_report_draw{};
u32 s_trace_draw_id = 0;

void ReportTraceCounters(DkCmdBuf cb, u32 report, bool after) {
    const DkGpuAddr base = dkMemBlockGetGpuAddr(s_report_block) +
                           (report * 2 + (after ? 1 : 0)) * TraceCounters.size() * ReportBytes;
    for (u32 i = 0; i < TraceCounters.size(); ++i) {
        dkCmdBufReportCounter(cb, TraceCounters[i], base + i * ReportBytes);
    }
}

void LogTraceCounters() {
    if (s_report_count == 0) {
        return;
    }
    const auto* data = static_cast<const u8*>(dkMemBlockGetCpuAddr(s_report_block));
    for (u32 r = 0; r < s_report_count; ++r) {
        std::array<u64, TraceCounters.size()> delta{};
        for (u32 i = 0; i < TraceCounters.size(); ++i) {
            u64 before = 0, after = 0;
            std::memcpy(&before, data + ((r * 2) * TraceCounters.size() + i) * ReportBytes, 8);
            std::memcpy(&after, data + ((r * 2 + 1) * TraceCounters.size() + i) * ReportBytes, 8);
            delta[i] = after - before;
        }
        LOG_INFO(Render,
                 "deko3d trace: draw #{} gpu: clip in {} out {}, fragments {}, passed depth {}",
                 s_report_draw[r], delta[0], delta[1], delta[2], delta[3]);
    }
    s_report_count = 0;
}
} // namespace

namespace {

constexpr u32 CmdBufSize = 512 * 1024;
constexpr u32 StreamBufferSize = 8 * 1024 * 1024;
constexpr u32 UniformBufferSize = 1 * 1024 * 1024;
constexpr u32 TextureBufferSize = 2 * 1024 * 1024;
constexpr u32 ShaderCodeBlockSize = 1 * 1024 * 1024;

using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;

using VideoCore::SurfaceType;

DkVtxAttribSize AttribSize(u32 components) {
    switch (components) {
    case 1:
        return DkVtxAttribSize_1x32;
    case 2:
        return DkVtxAttribSize_2x32;
    case 3:
        return DkVtxAttribSize_3x32;
    default:
        return DkVtxAttribSize_4x32;
    }
}

} // Anonymous namespace

void RasterizerDeko3D::StreamBuffer::Create(DkDevice device, u32 bytes) {
    size = AlignUp(bytes, DK_MEMBLOCK_ALIGNMENT);
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, size);
    maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached;
    memblock = dkMemBlockCreate(&maker);
    cpu_addr = static_cast<u8*>(dkMemBlockGetCpuAddr(memblock));
    gpu_addr = dkMemBlockGetGpuAddr(memblock);
    head = 0;
    last_map = 0;
}

void RasterizerDeko3D::StreamBuffer::Destroy() {
    if (memblock != nullptr) {
        dkMemBlockDestroy(memblock);
        memblock = nullptr;
    }
}

u8* RasterizerDeko3D::StreamBuffer::Map(u32 bytes, u32 alignment, u32& out_offset,
                                       bool* out_wrapped) {
    head = AlignUp(head, alignment);
    bool wrapped = false;
    if (head + bytes > size) {
        // What the recorded draws read from the start of the buffer has to have been read.
        if (owner != nullptr) {
            owner->FlushPending();
        }
        head = 0;
        wrapped = true;
    }
    if (out_wrapped != nullptr) {
        *out_wrapped = wrapped;
    }
    last_map = head;
    out_offset = head;
    return cpu_addr + head;
}

void RasterizerDeko3D::StreamBuffer::Commit(u32 used) {
    head = last_map + used;
}

RasterizerDeko3D::RasterizerDeko3D(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                                   VideoCore::CustomTexManager& custom_tex_manager,
                                   VideoCore::RendererBase& renderer, DkDevice device_,
                                   DkQueue queue_, TextureRuntime& runtime_)
    : VideoCore::RasterizerAccelerated{memory, pica}, device{device_}, queue{queue_},
      runtime{runtime_}, res_cache{memory, custom_tex_manager, runtime_, regs, renderer} {

    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, CmdBufSize);
    maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    cmdbuf_memblock = dkMemBlockCreate(&maker);

    DkCmdBufMaker cmdbuf_maker;
    dkCmdBufMakerDefaults(&cmdbuf_maker, device);
    cmdbuf = dkCmdBufCreate(&cmdbuf_maker);
    dkCmdBufAddMemory(cmdbuf, cmdbuf_memblock, 0, CmdBufSize);

    stream_buffer.Create(device, StreamBufferSize);
    uniform_buffer.Create(device, UniformBufferSize);
    texture_buffer.Create(device, TextureBufferSize);
    texture_lf_buffer.Create(device, TextureBufferSize);
    for (StreamBuffer* buffer :
         {&stream_buffer, &uniform_buffer, &texture_buffer, &texture_lf_buffer}) {
        buffer->owner = this;
    }

    if (s_report_block == nullptr) {
        DkMemBlockMaker report_maker;
        dkMemBlockMakerDefaults(&report_maker, device,
                                AlignUp(MaxTraceReports * 2 * TraceCounters.size() * ReportBytes,
                                        static_cast<u32>(DK_MEMBLOCK_ALIGNMENT)));
        report_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        s_report_block = dkMemBlockCreate(&report_maker);
    }

    descriptor_stride =
        AlignUp(NumImageDescriptors * static_cast<u32>(sizeof(DkImageDescriptor)) +
                    NumSamplerDescriptors * static_cast<u32>(sizeof(DkSamplerDescriptor)),
                DK_IMAGE_DESCRIPTOR_ALIGNMENT);
    const u32 descriptor_size = AlignUp(descriptor_stride * DescriptorSlots, DK_MEMBLOCK_ALIGNMENT);
    dkMemBlockMakerDefaults(&maker, device, descriptor_size);
    maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached;
    descriptor_memblock = dkMemBlockCreate(&maker);
    descriptor_ring = static_cast<u8*>(dkMemBlockGetCpuAddr(descriptor_memblock));
    descriptor_staging.assign(descriptor_stride, 0);
    image_descriptors = reinterpret_cast<DkImageDescriptor*>(descriptor_staging.data());
    sampler_descriptors = reinterpret_cast<DkSamplerDescriptor*>(
        descriptor_staging.data() + NumImageDescriptors * sizeof(DkImageDescriptor));
    image_descriptor_set = dkMemBlockGetGpuAddr(descriptor_memblock);
    sampler_descriptor_set =
        image_descriptor_set + NumImageDescriptors * sizeof(DkImageDescriptor);

    runtime.SetPendingFlush([this] { FlushPending(); });

    fs_profile = Pica::Shader::Profile{
        .has_separable_shaders = true,
        .has_blend_minmax_factor = true,
        .has_minus_one_to_one_range = true,
        .has_logic_op = true,
        .is_vulkan = false,
    };

    LoadUberShader();
    CreateNullResources();
    SetupStaticDescriptors();
}

RasterizerDeko3D::~RasterizerDeko3D() {
    FlushPending();
    runtime.SetPendingFlush(nullptr);
    if (queue != nullptr) {
        dkQueueWaitIdle(queue);
    }
    stream_buffer.Destroy();
    uniform_buffer.Destroy();
    texture_buffer.Destroy();
    texture_lf_buffer.Destroy();
    if (descriptor_memblock != nullptr) {
        dkMemBlockDestroy(descriptor_memblock);
    }
    if (code_memblock != nullptr) {
        dkMemBlockDestroy(code_memblock);
    }
    for (DkMemBlock block : shader_code_arena) {
        dkMemBlockDestroy(block);
    }
    if (cmdbuf != nullptr) {
        dkCmdBufDestroy(cmdbuf);
    }
    if (cmdbuf_memblock != nullptr) {
        dkMemBlockDestroy(cmdbuf_memblock);
    }
}

void RasterizerDeko3D::LoadUberShader() {
    struct Spec {
        DkShader& shader;
        const char* path;
    };
    const std::array<Spec, 2> specs{{
        {uber_vsh, "romfs:/shaders/ubershader_vsh.dksh"},
        {uber_fsh, "romfs:/shaders/ubershader_fsh.dksh"},
    }};

    std::array<std::vector<u8>, 2> blobs{};
    std::array<u32, 2> offsets{};
    u32 total = 0;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        std::FILE* file = std::fopen(specs[i].path, "rb");
        if (file == nullptr) {
            LOG_ERROR(Render, "deko3d: could not open ubershader {}", specs[i].path);
            return;
        }
        std::fseek(file, 0, SEEK_END);
        const long fsize = std::ftell(file);
        std::rewind(file);
        if (fsize <= 0) {
            std::fclose(file);
            return;
        }
        blobs[i].resize(static_cast<std::size_t>(fsize));
        const std::size_t read = std::fread(blobs[i].data(), 1, blobs[i].size(), file);
        std::fclose(file);
        if (read != blobs[i].size()) {
            return;
        }
        offsets[i] = total;
        total += AlignUp(static_cast<u32>(fsize), DK_SHADER_CODE_ALIGNMENT);
    }

    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, AlignUp(total, DK_MEMBLOCK_ALIGNMENT));
    maker.flags =
        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    code_memblock = dkMemBlockCreate(&maker);
    auto* const base = static_cast<u8*>(dkMemBlockGetCpuAddr(code_memblock));
    for (std::size_t i = 0; i < specs.size(); ++i) {
        std::memcpy(base + offsets[i], blobs[i].data(), blobs[i].size());
        DkShaderMaker shader_maker;
        dkShaderMakerDefaults(&shader_maker, code_memblock, offsets[i]);
        dkShaderInitialize(&specs[i].shader, &shader_maker);
    }
    shaders_ok = true;
}

void RasterizerDeko3D::CreateNullResources() {
    const FormatTuple tuple = {DkImageFormat_RGBA8_Unorm,
                               DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine};

    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device);
    maker.flags = tuple.usage_flags;
    maker.format = tuple.format;
    maker.dimensions[0] = 1;
    maker.dimensions[1] = 1;
    DkImageLayout layout_2d;
    dkImageLayoutInitialize(&layout_2d, &maker);
    null_2d_alloc = runtime.ImagePool().Allocate(
        static_cast<u32>(dkImageLayoutGetSize(&layout_2d)), dkImageLayoutGetAlignment(&layout_2d));
    dkImageInitialize(&null_2d_image, &layout_2d, null_2d_alloc.MemBlock(), null_2d_alloc.Offset());

    dkImageLayoutMakerDefaults(&maker, device);
    maker.type = DkImageType_Cubemap;
    maker.flags = tuple.usage_flags;
    maker.format = tuple.format;
    maker.dimensions[0] = 1;
    maker.dimensions[1] = 1;
    DkImageLayout layout_cube;
    dkImageLayoutInitialize(&layout_cube, &maker);
    null_cube_alloc = runtime.ImagePool().Allocate(
        static_cast<u32>(dkImageLayoutGetSize(&layout_cube)),
        dkImageLayoutGetAlignment(&layout_cube));
    dkImageInitialize(&null_cube_image, &layout_cube, null_cube_alloc.MemBlock(),
                      null_cube_alloc.Offset());
}

void RasterizerDeko3D::SetupStaticDescriptors() {
    // Buffer-texture descriptors over the whole LUT streams.
    const auto make_buffer_desc = [&](u32 slot, const StreamBuffer& buffer, DkImageFormat format,
                                      u32 texel_bytes) {
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, device);
        maker.type = DkImageType_Buffer;
        maker.format = format;
        maker.dimensions[0] = buffer.size / texel_bytes;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &maker);

        DkImage image;
        dkImageInitialize(&image, &layout, buffer.memblock, 0);
        DkImageView view;
        dkImageViewDefaults(&view, &image);
        dkImageDescriptorInitialize(&image_descriptors[slot], &view, false, false);
    };
    make_buffer_desc(3, texture_lf_buffer, DkImageFormat_RG32_Float, 8);
    make_buffer_desc(4, texture_buffer, DkImageFormat_RG32_Float, 8);
    make_buffer_desc(5, texture_buffer, DkImageFormat_RGBA32_Float, 16);

    // TODO: Wire cube textures
    DkImageView cube_view;
    dkImageViewDefaults(&cube_view, &null_cube_image);
    dkImageDescriptorInitialize(&image_descriptors[6], &cube_view, false, false);

    // Generic sampler used for the LUT buffers.
    DkSampler sampler;
    dkSamplerDefaults(&sampler);
    sampler.minFilter = DkFilter_Nearest;
    sampler.magFilter = DkFilter_Nearest;
    sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
    sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
    sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
    dkSamplerDescriptorInitialize(&sampler_descriptors[GenericSampler], &sampler);
}

void RasterizerDeko3D::TickFrame() {
    res_cache.TickFrame();
    if (++s_trace_frame % TraceEveryFrames == 0) {
        LOG_INFO(Render,
                 "deko3d stats over {} frames: {} draws ({} with depth, {} uber), {} list sends, {} "
                 "barriers; "
                 "CPU vertex batches: {} geometry shader, {} shader topology, {} no vertex shader, "
                 "{} vertex data",
                 TraceEveryFrames, s_stat_draws, s_stat_depth_draws, s_stat_uber, s_stat_flushes,
                 s_stat_barriers, s_soft_gs, s_soft_topology, s_soft_no_vs, s_soft_vertex_data);
        s_stat_draws = s_stat_depth_draws = s_stat_flushes = s_stat_uber = 0;
        s_soft_gs = s_soft_topology = s_soft_no_vs = s_soft_vertex_data = 0;
        s_stat_barriers = 0;
        s_trace_draws = 40;
    }
}

DkCmdBuf RasterizerDeko3D::BeginCmd() {
    if (!cmd_open) {
        dkCmdBufClear(cmdbuf);
        dkCmdBufAddMemory(cmdbuf, cmdbuf_memblock, 0, CmdBufSize);
        // The GPU's shader cache also keeps uniform buffer data. The uniform ring is written again
        // after it wraps, so what the cache kept is dropped at each list's start (as 3ds-nx's dkgl
        // does; without it the console froze there with shaders loaded mid-game).
        dkCmdBufBarrier(cmdbuf, DkBarrier_None,
                        DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors);
        s_list_color = s_list_depth = nullptr;
        s_list_fresh = true;
        cmd_open = true;
    }
    return cmdbuf;
}

// The end of a draw: it stays in the list with the others. A list is sent when something has to see
// what the draws did (a copy, a read-back, the picture on the screen), when a buffer starts over,
// and every MaxPendingDraws draws, which keeps the list well inside its memory.
void RasterizerDeko3D::SubmitCmd() {
    constexpr u32 MaxPendingDraws = 128;
    if (++pending_draws >= MaxPendingDraws || descriptor_slot >= DescriptorSlots) {
        FlushPending();
    }
}

void RasterizerDeko3D::FlushPending() {
    if (!cmd_open) {
        return;
    }
    cmd_open = false;
    ++s_stat_flushes;
    // The draws' pixels out of the render caches before anything copies or samples them.
    dkCmdBufBarrier(cmdbuf, DkBarrier_Fragments, 0);
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmdbuf));
    dkQueueWaitIdle(queue);
    pending_draws = 0;
    descriptor_slot = 0;
    LogTraceCounters();
}

void RasterizerDeko3D::SyncFixedState() {
    const bool is_flipped = regs.framebuffer.framebuffer.IsFlipped();

    dkRasterizerStateDefaults(&rasterizer_state);
    rasterizer_state.cullMode = PicaToDk::CullMode(regs.rasterizer.cull_mode, is_flipped);
    rasterizer_state.frontFace = PicaToDk::FrontFace(regs.rasterizer.cull_mode);

    const auto& output_merger = regs.framebuffer.output_merger;
    dkColorStateDefaults(&color_state);
    dkColorStateSetBlendEnable(&color_state, 0, output_merger.alphablend_enable != 0);
    color_state.logicOp = PicaToDk::LogicOp(output_merger.logic_op);

    const u32 color_mask = regs.framebuffer.framebuffer.allow_color_write != 0
                               ? (output_merger.depth_color_mask >> 8) & 0xF
                               : 0;
    dkColorWriteStateDefaults(&color_write_state);
    dkColorWriteStateSetMask(&color_write_state, 0, color_mask);

    dkBlendStateDefaults(&blend_state);
    const auto& blending = output_merger.alpha_blending;
    dkBlendStateSetOps(&blend_state, PicaToDk::BlendEquation(blending.blend_equation_rgb),
                       PicaToDk::BlendEquation(blending.blend_equation_a));
    dkBlendStateSetFactors(&blend_state, PicaToDk::BlendFunc(blending.factor_source_rgb),
                           PicaToDk::BlendFunc(blending.factor_dest_rgb),
                           PicaToDk::BlendFunc(blending.factor_source_a),
                           PicaToDk::BlendFunc(blending.factor_dest_a));
    blend_color = output_merger.blend_const.raw;

    const auto& stencil_test = output_merger.stencil_test;
    const bool stencil_enable = stencil_test.enable && regs.framebuffer.framebuffer.depth_format ==
                                                           Pica::FramebufferRegs::DepthFormat::D24S8;
    const bool depth_test_enabled =
        output_merger.depth_test_enable == 1 || output_merger.depth_write_enable == 1;
    const auto depth_compare = output_merger.depth_test_enable == 1
                                   ? output_merger.depth_test_func.Value()
                                   : Pica::FramebufferRegs::CompareFunc::Always;
    const bool depth_write = regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
                             output_merger.depth_write_enable != 0;

    dkDepthStencilStateDefaults(&depth_stencil_state);
    depth_stencil_state.depthTestEnable = depth_test_enabled;
    depth_stencil_state.depthWriteEnable = depth_write;
    depth_stencil_state.depthCompareOp = PicaToDk::CompareFunc(depth_compare);
    depth_stencil_state.stencilTestEnable = stencil_enable;
    depth_stencil_state.stencilFrontFailOp = PicaToDk::StencilOp(stencil_test.action_stencil_fail);
    depth_stencil_state.stencilFrontPassOp = PicaToDk::StencilOp(stencil_test.action_depth_pass);
    depth_stencil_state.stencilFrontDepthFailOp =
        PicaToDk::StencilOp(stencil_test.action_depth_fail);
    depth_stencil_state.stencilFrontCompareOp = PicaToDk::CompareFunc(stencil_test.func);
    depth_stencil_state.stencilBackFailOp = depth_stencil_state.stencilFrontFailOp;
    depth_stencil_state.stencilBackPassOp = depth_stencil_state.stencilFrontPassOp;
    depth_stencil_state.stencilBackDepthFailOp = depth_stencil_state.stencilFrontDepthFailOp;
    depth_stencil_state.stencilBackCompareOp = depth_stencil_state.stencilFrontCompareOp;

    stencil_reference = stencil_test.reference_value;
    stencil_compare_mask = stencil_test.input_mask;
    stencil_write_mask = regs.framebuffer.framebuffer.allow_depth_stencil_write != 0
                             ? static_cast<u8>(stencil_test.write_mask.Value())
                             : 0;
}

void RasterizerDeko3D::SyncTextureUnits() {
    const auto pica_textures = regs.texturing.GetTextures();
    for (u32 unit = 0; unit < pica_textures.size(); ++unit) {
        const auto& texture = pica_textures[unit];
        if (!texture.enabled) {
            DkImageView view;
            dkImageViewDefaults(&view, &null_2d_image);
            dkImageDescriptorInitialize(&image_descriptors[unit], &view, false, false);
            sampler_descriptors[unit] = sampler_descriptors[GenericSampler];
            continue;
        }

        Surface& surface = res_cache.GetTextureSurface(texture);
        Sampler& sampler = res_cache.GetSampler(texture.config);
        if (s_trace_draws > 0) {
            LOG_INFO(Render, "deko3d trace:   tex{} {} {}x{} image={}", unit,
                     VideoCore::PixelFormatAsString(surface.pixel_format), surface.width,
                     surface.height, surface.Image() != nullptr);
        }
        if (surface.Image() == nullptr) {
            DkImageView view;
            dkImageViewDefaults(&view, &null_2d_image);
            dkImageDescriptorInitialize(&image_descriptors[unit], &view, false, false);
        } else {
            const DkImageView view = surface.View();
            dkImageDescriptorInitialize(&image_descriptors[unit], &view, false, false);
        }
        sampler_descriptors[unit] = sampler.Descriptor();
    }
}

void RasterizerDeko3D::SyncAndUploadLUTsLF() {
    constexpr std::size_t max_size =
        sizeof(Common::Vec2f) * 256 * Pica::LightingRegs::NumLightingSampler +
        sizeof(Common::Vec2f) * 128; // fog

    if (!pica.lighting.lut_dirty && !pica.fog.lut_dirty) {
        return;
    }

    u32 offset = 0;
    bool wrapped = false;
    u8* buffer =
        texture_lf_buffer.Map(static_cast<u32>(max_size), sizeof(Common::Vec4f), offset, &wrapped);
    if (wrapped) {
        // The old texel offsets are about to be overwritten.
        pica.lighting.lut_dirty = pica.lighting.LutAllDirty;
        pica.fog.lut_dirty = true;
    }
    std::size_t bytes_used = 0;

    while (pica.lighting.lut_dirty) {
        const u32 index = std::countr_zero(pica.lighting.lut_dirty);
        pica.lighting.lut_dirty &= ~(1u << index);

        auto* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        const auto& source_lut = pica.lighting.luts[index];
        for (u32 i = 0; i < source_lut.size(); ++i) {
            new_data[i] = {source_lut[i].ToFloat(), source_lut[i].DiffToFloat()};
        }
        fs_data.lighting_lut_offset[index / 4][index % 4] =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += source_lut.size() * sizeof(Common::Vec2f);
    }

    if (pica.fog.lut_dirty) {
        auto* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        for (u32 i = 0; i < pica.fog.lut.size(); ++i) {
            new_data[i] = {pica.fog.lut[i].ToFloat(), pica.fog.lut[i].DiffToFloat()};
        }
        fs_data.fog_lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += pica.fog.lut.size() * sizeof(Common::Vec2f);
        pica.fog.lut_dirty = false;
    }

    texture_lf_buffer.Commit(static_cast<u32>(bytes_used));
}

void RasterizerDeko3D::SyncAndUploadLUTs() {
    const auto& proctex = pica.proctex;
    constexpr std::size_t max_size = sizeof(Common::Vec2f) * 128 * 3 + // noise + color + alpha
                                     sizeof(Common::Vec4f) * 256 +     // proctex
                                     sizeof(Common::Vec4f) * 256;      // proctex diff

    // Any of the five tables: noise, colour map and alpha map change on their own.
    if (!pica.proctex.table_dirty) {
        return;
    }

    u32 offset = 0;
    bool wrapped = false;
    u8* buffer =
        texture_buffer.Map(static_cast<u32>(max_size), sizeof(Common::Vec4f), offset, &wrapped);
    if (wrapped) {
        pica.proctex.table_dirty = pica.proctex.TableAllDirty;
    }
    std::size_t bytes_used = 0;

    const auto sync_value_lut =
        [&](const std::array<Pica::PicaCore::ProcTex::ValueEntry, 128>& lut, int& lut_offset) {
            auto* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
            for (u32 i = 0; i < lut.size(); ++i) {
                new_data[i] = {lut[i].ToFloat(), lut[i].DiffToFloat()};
            }
            lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
            fs_data_dirty = true;
            bytes_used += lut.size() * sizeof(Common::Vec2f);
        };

    if (pica.proctex.noise_lut_dirty) {
        sync_value_lut(proctex.noise_table, fs_data.proctex_noise_lut_offset);
    }
    if (pica.proctex.color_map_dirty) {
        sync_value_lut(proctex.color_map_table, fs_data.proctex_color_map_offset);
    }
    if (pica.proctex.alpha_map_dirty) {
        sync_value_lut(proctex.alpha_map_table, fs_data.proctex_alpha_map_offset);
    }

    if (pica.proctex.lut_dirty) {
        auto* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_table.size(); ++i) {
            new_data[i] = proctex.color_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_table.size() * sizeof(Common::Vec4f);
    }
    if (pica.proctex.diff_lut_dirty) {
        auto* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_diff_table.size(); ++i) {
            new_data[i] = proctex.color_diff_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_diff_lut_offset =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_diff_table.size() * sizeof(Common::Vec4f);
    }

    pica.proctex.table_dirty = 0;
    texture_buffer.Commit(static_cast<u32>(bytes_used));
}

bool RasterizerDeko3D::CanSpecialize(const Pica::Shader::FSConfig& config) {
    // TODO: Cube/shadow tex0 and shadow-buffer rendering need image bindings the rasterizer doesn't wire
    // up yet.
    const auto texture0_type = config.texture.texture0_type.Value();
    if (texture0_type == TextureType::TextureCube || texture0_type == TextureType::Shadow2D ||
        texture0_type == TextureType::ShadowCube) {
        return false;
    }
    return !config.framebuffer.shadow_rendering.Value();
}

bool RasterizerDeko3D::UploadShaderCode(const std::vector<u8>& dksh, DkShader& out) {
    const u32 size = AlignUp(static_cast<u32>(dksh.size()), DK_SHADER_CODE_ALIGNMENT);
    if (shader_code_block == nullptr || shader_code_head + size > shader_code_capacity) {
        const u32 capacity = std::max(ShaderCodeBlockSize, AlignUp(size, DK_MEMBLOCK_ALIGNMENT));
        DkMemBlockMaker maker;
        dkMemBlockMakerDefaults(&maker, device, capacity);
        maker.flags =
            DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
        shader_code_block = dkMemBlockCreate(&maker);
        if (shader_code_block == nullptr) {
            return false;
        }
        shader_code_arena.push_back(shader_code_block);
        shader_code_capacity = capacity;
        shader_code_head = 0;
    }

    auto* const base = static_cast<u8*>(dkMemBlockGetCpuAddr(shader_code_block));
    std::memcpy(base + shader_code_head, dksh.data(), dksh.size());
    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, shader_code_block, shader_code_head);
    dkShaderInitialize(&out, &maker);
    shader_code_head += size;
    return true;
}

const DkShader* RasterizerDeko3D::GetFragmentShader() {
    Pica::Shader::FSConfig fs_config{regs};
    fs_config.Canonicalize(fs_profile);
    if (!CanSpecialize(fs_config)) {
        return nullptr;
    }

    const u64 hash = fs_config.Hash();
    if (const auto it = fragment_shaders.find(hash); it != fragment_shaders.end()) {
        return it->second ? &*it->second : nullptr;
    }

    const std::string name = fmt::format("fs_{:016x}", hash);
    std::string source = "#version 460\n";
    source += Pica::Shader::Generator::GLSL::GenerateFragmentShader(fs_config,
                                                                    Pica::Shader::UserConfig{},
                                                                    fs_profile);
    const auto dksh =
        ShaderCompiler::CompileShader(ShaderCompiler::Stage::Fragment, source, name);

    DkShader shader{};
    if (!dksh || !UploadShaderCode(*dksh, shader)) {
        fragment_shaders.emplace(hash, std::nullopt);
        return nullptr;
    }
    const auto result = fragment_shaders.emplace(hash, shader);
    return &*result.first->second;
}

const DkShader* RasterizerDeko3D::GetVertexShader() {
    namespace Generator = Pica::Shader::Generator;

    Generator::PicaVSConfig config{regs, pica.vs_setup};
    const u64 hash = config.Hash();
    if (const auto it = vertex_shaders.find(hash); it != vertex_shaders.end()) {
        return it->second ? &*it->second : nullptr;
    }

    Generator::ExtraVSConfig extra{};
    extra.use_clip_planes = false;
    extra.use_geometry_shader = false;
    extra.sanitize_mul = false;
    extra.separable_shader = true;
    extra.load_flags.fill(Generator::AttribLoadFlags::Float);

    const std::string body =
        Generator::GLSL::GenerateVertexShader(pica.vs_setup, config, extra);

    DkShader shader{};
    if (body.empty()) {
        LOG_WARNING(Render, "deko3d: vertex program {:016x} has no GLSL (decompiler gave up)", hash);
        vertex_shaders.emplace(hash, std::nullopt);
        return nullptr;
    }

    const std::string name = fmt::format("vs_{:016x}", hash);
    const std::string source = "#version 460\n" + body;
    const auto dksh =
        ShaderCompiler::CompileShader(ShaderCompiler::Stage::Vertex, source, name);
    if (!dksh || !UploadShaderCode(*dksh, shader)) {
        vertex_shaders.emplace(hash, std::nullopt);
        return nullptr;
    }
    const auto result = vertex_shaders.emplace(hash, shader);
    return &*result.first->second;
}

bool RasterizerDeko3D::SetupVertexArray() {
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    const PAddr base_address = vertex_attributes.GetPhysicalBaseAddress();
    const u32 vs_input_index_min = vertex_info.vs_input_index_min;
    const u32 vertex_num = vertex_info.vs_input_index_max - vs_input_index_min + 1;

    accel_binding_count = 0;
    accel_enabled_attribs.fill(false);

    for (const auto& loader : vertex_attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0) {
            continue;
        }
        if (accel_binding_count >= MaxVertexBindings - 1) {
            // Reserve the last binding for fixed/default attributes.
            break;
        }
        const u32 binding = accel_binding_count;

        u32 offset = 0;
        for (u32 comp = 0; comp < loader.component_count && comp < 12; ++comp) {
            const u32 attribute_index = loader.GetComponent(comp);
            if (attribute_index >= 12) {
                // 12..15 encode 4/8/12/16-byte paddings.
                offset = AlignUp(offset, 4u);
                offset += (attribute_index - 11) * 4;
                continue;
            }

            const u32 size = vertex_attributes.GetNumElements(attribute_index);
            if (size == 0) {
                continue;
            }
            offset = AlignUp(offset, vertex_attributes.GetElementSizeInBytes(attribute_index));

            const u32 input_reg = regs.vs.GetRegisterForAttribute(attribute_index);
            const auto format = vertex_attributes.GetFormat(attribute_index);

            accel_attribs[input_reg] = {binding,
                                        0,
                                        offset,
                                        PicaToDk::VertexAttribSize(format, size),
                                        PicaToDk::VertexAttribType(format),
                                        0};
            accel_enabled_attribs[input_reg] = true;
            offset += vertex_attributes.GetStride(attribute_index);
        }

        const PAddr data_addr =
            base_address + loader.data_offset + (vs_input_index_min * loader.byte_count);
        const u32 data_size = loader.byte_count * vertex_num;
        res_cache.FlushRegion(data_addr, data_size);

        const auto src_ref = memory.GetPhysicalRef(data_addr);
        if (!src_ref || src_ref.GetSize() < data_size) {
            return false;
        }

        u32 buffer_offset = 0;
        u8* dst = stream_buffer.Map(data_size, 4, buffer_offset);
        std::memcpy(dst, src_ref.GetPtr(), data_size);
        stream_buffer.Commit(data_size);

        accel_buffers[binding] = {loader.byte_count, 0};
        accel_buffer_addrs[binding] = stream_buffer.gpu_addr + buffer_offset;
        accel_buffer_sizes[binding] = data_size;
        ++accel_binding_count;
    }

    SetupFixedAttribs();
    return true;
}

void RasterizerDeko3D::SetupFixedAttribs() {
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    const u32 binding = accel_binding_count;

    static constexpr Common::Vec4f default_attrib{0.f, 0.f, 0.f, 1.f};
    const u32 max_bytes = 16 * static_cast<u32>(sizeof(Common::Vec4f));
    u32 buffer_offset = 0;
    u8* base = stream_buffer.Map(max_bytes, sizeof(Common::Vec4f), buffer_offset);
    std::memcpy(base, default_attrib.AsArray(), sizeof(Common::Vec4f));

    u32 offset = sizeof(Common::Vec4f);
    for (u32 i = 0; i < 16; ++i) {
        if (!vertex_attributes.IsDefaultAttribute(i)) {
            continue;
        }
        const u32 reg = regs.vs.GetRegisterForAttribute(i);
        if (accel_enabled_attribs[reg]) {
            continue;
        }
        const auto& attr = pica.input_default_attributes[i];
        const std::array data = {attr.x.ToFloat32(), attr.y.ToFloat32(), attr.z.ToFloat32(),
                                 attr.w.ToFloat32()};
        std::memcpy(base + offset, data.data(), sizeof(data));

        accel_attribs[reg] = {binding, 0, offset, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0};
        accel_enabled_attribs[reg] = true;
        offset += static_cast<u32>(sizeof(data));
    }

    // Any attribute the shader might read but nothing provides reads the default value.
    for (u32 i = 0; i < 16; ++i) {
        if (!accel_enabled_attribs[i]) {
            accel_attribs[i] = {binding, 0, 0, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0};
        }
    }

    stream_buffer.Commit(offset);

    accel_buffers[binding] = {offset, 1};
    accel_buffer_addrs[binding] = stream_buffer.gpu_addr + buffer_offset;
    accel_buffer_sizes[binding] = offset;
    ++accel_binding_count;
}

void RasterizerDeko3D::SetupIndexArray() {
    const bool index_u16 = regs.pipeline.index_array.format != 0;
    const u32 index_size = index_u16 ? 2 : 1;
    const u32 bytes = regs.pipeline.num_vertices * index_size;

    const u8* src = memory.GetPhysicalPointer(
        regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() + regs.pipeline.index_array.offset);

    u32 offset = 0;
    u8* dst = stream_buffer.Map(bytes, 4, offset);
    std::memcpy(dst, src, bytes);
    stream_buffer.Commit(bytes);

    accel_index_addr = stream_buffer.gpu_addr + offset;
    accel_index_format = index_u16 ? DkIdxFormat_Uint16 : DkIdxFormat_Uint8;
}

bool RasterizerDeko3D::AccelerateDrawBatch(bool is_indexed) {
    if (!shaders_ok) {
        return false;
    }
    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        ++s_soft_gs;
        return false;
    }
    // The "shader" topology without a geometry shader is a plain triangle list (Grezzo's Zelda games
    // draw all their 3D with it), as the OpenGL and Vulkan rasterizers take it.
    accel_topology = PicaToDk::PrimitiveTopology(regs.pipeline.triangle_topology);

    vertex_info = AnalyzeVertexArray(is_indexed, 1);
    if (vertex_info.Invalid()) {
        return true;
    }

    accel_vsh = GetVertexShader();
    if (accel_vsh == nullptr) {
        ++s_soft_no_vs;
        return false;
    }
    if (!SetupVertexArray()) {
        ++s_soft_vertex_data;
        return false;
    }
    if (is_indexed) {
        SetupIndexArray();
    }

    Draw(true, is_indexed);
    return true;
}

void RasterizerDeko3D::DrawTriangles() {
    if (vertex_batch.empty()) {
        return;
    }
    Draw(false, false);
    vertex_batch.clear();
}

void RasterizerDeko3D::Draw(bool accelerate, bool is_indexed) {
    if (!shaders_ok) {
        return;
    }

    SyncDrawUniforms();
    SyncFixedState();

    const bool shadow_rendering = regs.framebuffer.IsShadowRendering();
    const bool has_stencil = regs.framebuffer.HasStencil();

    const u32 color_mask = regs.framebuffer.framebuffer.allow_color_write != 0
                               ? (regs.framebuffer.output_merger.depth_color_mask >> 8) & 0xF
                               : 0;
    const bool write_color_fb = shadow_rendering || color_mask != 0;
    const bool write_depth_fb =
        regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
        regs.framebuffer.output_merger.depth_write_enable != 0;
    const bool using_color_fb =
        regs.framebuffer.framebuffer.GetColorBufferPhysicalAddress() != 0 && write_color_fb;
    const bool using_depth_fb =
        !shadow_rendering && regs.framebuffer.framebuffer.GetDepthBufferPhysicalAddress() != 0 &&
        (write_depth_fb || regs.framebuffer.output_merger.depth_test_enable != 0 ||
         (has_stencil && depth_stencil_state.stencilTestEnable));

    auto fb_helper = res_cache.GetFramebufferSurfaces(using_color_fb, using_depth_fb);
    Framebuffer* framebuffer = fb_helper.Framebuffer();
    const bool has_color = framebuffer->HasAttachment(SurfaceType::Color);
    const bool has_depth = framebuffer->HasAttachment(SurfaceType::Depth);
    if (!has_color && !has_depth) {
        return;
    }

    const auto scissor = fb_helper.Scissor();
    fs_data.scissor_x1 = scissor.left;
    fs_data.scissor_x2 = scissor.right;
    fs_data.scissor_y1 = scissor.bottom;
    fs_data.scissor_y2 = scissor.top;
    fs_data_dirty = true;

    SyncTextureUnits();
    SyncAndUploadLUTs();
    SyncAndUploadLUTsLF();

    // A specialised fragment shader for this PICA state.
    const DkShader* fsh = GetFragmentShader();
    const bool use_uber = fsh == nullptr;
    ++s_stat_draws;
    s_stat_depth_draws += has_depth ? 1 : 0;
    s_stat_uber += use_uber ? 1 : 0;
    if (s_trace_draws > 0 && has_depth) {
        const auto& om = regs.framebuffer.output_merger;
        LOG_INFO(Render,
                 "deko3d trace:   depth test={} func={} write={} fmt {} map={} scale {} offset {}",
                 om.depth_test_enable.Value(), static_cast<u32>(om.depth_test_func.Value()),
                 om.depth_write_enable.Value(),
                 static_cast<u32>(regs.framebuffer.framebuffer.depth_format.Value()),
                 static_cast<u32>(regs.rasterizer.depthmap_enable.Value()),
                 Pica::f24::FromRaw(regs.rasterizer.viewport_depth_range).ToFloat32(),
                 Pica::f24::FromRaw(regs.rasterizer.viewport_depth_near_plane).ToFloat32());
    }
    s32 trace_report = -1;
    if (s_trace_draws > 0) {
        --s_trace_draws;
        const u32 draw_id = s_trace_draw_id++;
        if (s_report_block != nullptr && s_report_count < MaxTraceReports) {
            trace_report = static_cast<s32>(s_report_count++);
            s_report_draw[trace_report] = draw_id;
        }
        if (!accelerate && !vertex_batch.empty()) {
            const auto& p = vertex_batch[0].position;
            LOG_INFO(Render, "deko3d trace:   first vertex {} {} {} {} color a {}", p.x, p.y, p.z,
                     p.w, vertex_batch[0].color.w);
        }
        const auto& om = regs.framebuffer.output_merger;
        LOG_INFO(Render,
                 "deko3d trace:   cull {} color mask {:x} blend {} alpha test {} func {} ref {}",
                 static_cast<u32>(regs.rasterizer.cull_mode.Value()), color_mask,
                 om.alphablend_enable.Value(), om.alpha_test.enable.Value(),
                 static_cast<u32>(om.alpha_test.func.Value()), om.alpha_test.ref.Value());
        const auto& fb_regs = regs.framebuffer.framebuffer;
        LOG_INFO(Render,
                 "deko3d trace: draw #{} accel={} indexed={} uber={} color={} (fmt {}) {}x{} at "
                 "{:#x} depth={} vtx={} index_min={}",
                 draw_id, accelerate, is_indexed, use_uber, has_color,
                 static_cast<u32>(fb_regs.color_format.Value()), fb_regs.GetWidth(),
                 fb_regs.GetHeight(), fb_regs.GetColorBufferPhysicalAddress(), has_depth,
                 accelerate ? regs.pipeline.num_vertices : static_cast<u32>(vertex_batch.size()),
                 accelerate ? vertex_info.vs_input_index_min : 0u);
    }
    if (use_uber) {
        fsh = &uber_fsh;
    }

    const auto upload_uniform = [&](const void* data, u32 bytes) -> DkGpuAddr {
        const u32 aligned = AlignUp(bytes, DK_UNIFORM_BUF_ALIGNMENT);
        u32 offset = 0;
        u8* ptr = uniform_buffer.Map(aligned, DK_UNIFORM_BUF_ALIGNMENT, offset);
        std::memcpy(ptr, data, bytes);
        uniform_buffer.Commit(aligned);
        return uniform_buffer.gpu_addr + offset;
    };
    // The ubershader reads its configuration from the fs_config block. Specialised shaders bake it in.
    DkGpuAddr fs_config_addr = 0;
    if (use_uber) {
        const Pica::Shader::FSConfig fs_config{regs};
        const FSConfigUniformData fs_config_data = BuildFSConfigUniform(fs_config);
        fs_config_addr = upload_uniform(&fs_config_data, sizeof(fs_config_data));
    }
    const DkGpuAddr vs_data_addr = upload_uniform(&vs_data, sizeof(vs_data));
    const DkGpuAddr fs_data_addr = upload_uniform(&fs_data, sizeof(fs_data));

    DkGpuAddr vs_pica_addr = 0;
    if (accelerate) {
        Pica::Shader::Generator::VSPicaUniformData vs_pica;
        vs_pica.SetFromRegs(pica.vs_setup);
        vs_pica_addr = upload_uniform(&vs_pica, sizeof(vs_pica));
    }

    // Software vertex batch
    u32 vertex_count = 0;
    u32 vertex_bytes = 0;
    DkGpuAddr vertex_addr = 0;
    if (!accelerate) {
        vertex_count = static_cast<u32>(vertex_batch.size());
        vertex_bytes = vertex_count * sizeof(HardwareVertex);
        u32 vertex_offset = 0;
        u8* vertex_ptr = stream_buffer.Map(vertex_bytes, sizeof(HardwareVertex), vertex_offset);
        std::memcpy(vertex_ptr, vertex_batch.data(), vertex_bytes);
        stream_buffer.Commit(vertex_bytes);
        vertex_addr = stream_buffer.gpu_addr + vertex_offset;
    }

    // Record. This draw's textures go into a descriptor slot of its own (see descriptor_staging).
    if (descriptor_slot >= DescriptorSlots) {
        FlushPending();
    }
    DkCmdBuf cb = BeginCmd();
    const u32 slot_offset = descriptor_slot++ * descriptor_stride;
    std::memcpy(descriptor_ring + slot_offset, descriptor_staging.data(), descriptor_stride);

    DkImageView color_view;
    DkImageView depth_view;
    const DkImageView* color_targets[1] = {nullptr};
    const DkImageView* depth_ptr = nullptr;
    if (has_color) {
        dkImageViewDefaults(&color_view, framebuffer->Image(SurfaceType::Color));
        color_targets[0] = &color_view;
    }
    if (has_depth) {
        dkImageViewDefaults(&depth_view, framebuffer->Image(SurfaceType::Depth));
        depth_ptr = &depth_view;
    }
    dkCmdBufBindRenderTargets(cb, color_targets, has_color ? 1 : 0, depth_ptr);

    const auto viewport_info = fb_helper.Viewport();
    const DkViewport viewport = {static_cast<float>(viewport_info.x),
                                 static_cast<float>(viewport_info.y),
                                 static_cast<float>(viewport_info.width),
                                 static_cast<float>(viewport_info.height),
                                 0.0f,
                                 1.0f};
    const auto draw_rect = fb_helper.DrawRect();
    const DkScissor scissor_rect = {draw_rect.left, draw_rect.bottom, draw_rect.GetWidth(),
                                    draw_rect.GetHeight()};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    dkCmdBufSetScissors(cb, 0, &scissor_rect, 1);

    // A full barrier (the tiles written out, the texture cache dropped) only when the draws move to
    // other targets: what was drawn before may be sampled from then on. Draws that stay on the same
    // targets run together, as 3ds-nx's dkgl leaves them. Each list starts with one too.
    const DkImage* const color_image = has_color ? framebuffer->Image(SurfaceType::Color) : nullptr;
    const DkImage* const depth_image = has_depth ? framebuffer->Image(SurfaceType::Depth) : nullptr;
    if (s_list_fresh || color_image != s_list_color || depth_image != s_list_depth) {
        s_list_fresh = false;
        s_list_color = color_image;
        s_list_depth = depth_image;
        ++s_stat_barriers;
        dkCmdBufBarrier(cb, DkBarrier_Full,
                        DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    }

    dkCmdBufBindRasterizerState(cb, &rasterizer_state);
    dkCmdBufBindColorState(cb, &color_state);
    dkCmdBufBindColorWriteState(cb, &color_write_state);
    dkCmdBufBindBlendStates(cb, 0, &blend_state, 1);
    dkCmdBufBindDepthStencilState(cb, &depth_stencil_state);
    dkCmdBufSetStencil(cb, DkFace_FrontAndBack, stencil_write_mask, stencil_reference,
                       stencil_compare_mask);
    const Common::Vec4f blend_rgba = PicaToDk::ColorRGBA8(blend_color);
    dkCmdBufSetBlendConst(cb, blend_rgba.r(), blend_rgba.g(), blend_rgba.b(), blend_rgba.a());

    const DkShader* vsh = accelerate ? accel_vsh : &uber_vsh;
    const DkShader* shaders[2] = {vsh, fsh};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);

    dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 1, vs_data_addr,
                              AlignUp(sizeof(vs_data), DK_UNIFORM_BUF_ALIGNMENT));
    if (accelerate) {
        dkCmdBufBindUniformBuffer(
            cb, DkStage_Vertex, 0, vs_pica_addr,
            AlignUp(sizeof(Pica::Shader::Generator::VSPicaUniformData), DK_UNIFORM_BUF_ALIGNMENT));
    }
    if (use_uber) {
        dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, fs_config_addr,
                                  AlignUp(sizeof(FSConfigUniformData), DK_UNIFORM_BUF_ALIGNMENT));
    }
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 2, fs_data_addr,
                              AlignUp(sizeof(fs_data), DK_UNIFORM_BUF_ALIGNMENT));

    dkCmdBufBindImageDescriptorSet(cb, image_descriptor_set + slot_offset, NumImageDescriptors);
    dkCmdBufBindSamplerDescriptorSet(cb, sampler_descriptor_set + slot_offset,
                                     NumSamplerDescriptors);
    const std::array<DkResHandle, NumImageDescriptors> handles = {
        dkMakeTextureHandle(0, 0),
        dkMakeTextureHandle(1, 1),
        dkMakeTextureHandle(2, 2),
        dkMakeTextureHandle(3, GenericSampler),
        dkMakeTextureHandle(4, GenericSampler),
        dkMakeTextureHandle(5, GenericSampler),
        dkMakeTextureHandle(6, 0),
    };
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, handles.data(), handles.size());

    if (trace_report >= 0) {
        ReportTraceCounters(cb, static_cast<u32>(trace_report), false);
    }
    if (accelerate) {
        // The arrays were copied from vertex vs_input_index_min on. An indexed draw reads them with the
        // guest's own indices, so each array's address moves back by that many vertices instead of
        // passing a vertex offset: deko3d 0.5.0's indexed draw leaves the base vertex wrong for the
        // non-indexed draws after one with an offset. The last binding (fixed attributes) is per
        // instance and stays put.
        const u32 index_min = is_indexed ? vertex_info.vs_input_index_min : 0;
        std::array<DkBufExtents, MaxVertexBindings> extents{};
        for (u32 i = 0; i < accel_binding_count; ++i) {
            const bool per_vertex = i + 1 < accel_binding_count;
            const u32 shift = per_vertex ? index_min * accel_buffers[i].stride : 0;
            extents[i] = {accel_buffer_addrs[i] - shift, accel_buffer_sizes[i] + shift};
        }
        dkCmdBufBindVtxAttribState(cb, accel_attribs.data(), accel_attribs.size());
        dkCmdBufBindVtxBufferState(cb, accel_buffers.data(), accel_binding_count);
        dkCmdBufBindVtxBuffers(cb, 0, extents.data(), accel_binding_count);
        if (is_indexed) {
            dkCmdBufBindIdxBuffer(cb, accel_index_format, accel_index_addr);
            dkCmdBufDrawIndexed(cb, accel_topology, regs.pipeline.num_vertices, 1, 0, 0, 0);
        } else {
            dkCmdBufDraw(cb, accel_topology, regs.pipeline.num_vertices, 1, 0, 0);
        }
    } else {
        static constexpr std::array<std::pair<u32, u32>, 8> attrib_layout = {{
            {offsetof(HardwareVertex, position), 4},   {offsetof(HardwareVertex, color), 4},
            {offsetof(HardwareVertex, tex_coord0), 2}, {offsetof(HardwareVertex, tex_coord1), 2},
            {offsetof(HardwareVertex, tex_coord2), 2}, {offsetof(HardwareVertex, tex_coord0_w), 1},
            {offsetof(HardwareVertex, normquat), 4},   {offsetof(HardwareVertex, view), 3},
        }};
        std::array<DkVtxAttribState, 8> attribs{};
        for (u32 i = 0; i < attribs.size(); ++i) {
            attribs[i] = {0, 0, attrib_layout[i].first, AttribSize(attrib_layout[i].second),
                          DkVtxAttribType_Float, 0};
        }
        const DkVtxBufferState buffer_state = {sizeof(HardwareVertex), 0};
        dkCmdBufBindVtxAttribState(cb, attribs.data(), attribs.size());
        dkCmdBufBindVtxBufferState(cb, &buffer_state, 1);
        dkCmdBufBindVtxBuffer(cb, 0, vertex_addr, vertex_bytes);
        dkCmdBufDraw(cb, DkPrimitive_Triangles, vertex_count, 1, 0, 0);
    }
    if (trace_report >= 0) {
        ReportTraceCounters(cb, static_cast<u32>(trace_report), true);
    }
    SubmitCmd();
}

void RasterizerDeko3D::FlushAll() {
    res_cache.FlushAll();
}

void RasterizerDeko3D::FlushRegion(PAddr addr, u32 size) {
    res_cache.FlushRegion(addr, size);
}

void RasterizerDeko3D::InvalidateRegion(PAddr addr, u32 size) {
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerDeko3D::FlushAndInvalidateRegion(PAddr addr, u32 size) {
    res_cache.FlushRegion(addr, size);
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerDeko3D::ClearAll(bool flush) {
    res_cache.ClearAll(flush);
}

} // namespace Deko3D
