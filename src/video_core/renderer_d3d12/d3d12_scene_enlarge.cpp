// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_d3d12/d3d12_scene_enlarge.h"

#include <exception>
#include <span>
#include <stdexcept>
#include <utility>

#include "common/logging.h"
#include "common/settings.h"
#include "video_core/host_shaders/d3d12_fsr_easu_linear_frag_spv.h"
#include "video_core/host_shaders/d3d12_fsr_rcas_linear_frag_spv.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_easu_fp32_frag_spv.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_rcas_fp32_frag_spv.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_vert_spv.h"
#include "video_core/renderer_d3d12/d3d12_command_stream.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_shader_compiler.h"

namespace D3D12 {
namespace {

// Root parameters, as PresentFsr's: the shaders are the same.
enum RootParameter : UINT {
    CONSTANTS,    ///< Const0..Const3 (b0, PUSH_CONSTANT_SPACE)
    SOURCE,       ///< the image the pass reads (t0)
    SAMPLER,      ///< s0: EASU gathers through it; RCAS loads texels
    RUNTIME_DATA, ///< spirv_to_dxil's (b0, RUNTIME_DATA_SPACE); declared also when unused
    NUM_ROOT_PARAMETERS,
};
constexpr UINT CONSTANT_COUNT = 16;
constexpr UINT RUNTIME_DATA_COUNT = 12;

/// Key of the pass's sampler in SamplerHeap, away from the guest's and the blit helper's.
constexpr u64 SAMPLER_KEY = ~0ULL - 2;

/// Between the two passes: square roots or display values, 10 bits are enough for both.
constexpr DXGI_FORMAT NARROW_FORMAT = DXGI_FORMAT_R10G10B10A2_UNORM;
/// Linear light, or an alpha the guest's draw writes on: 10 bits of linear light band in the
/// dark, and 2 bits of alpha lose it.
constexpr DXGI_FORMAT WIDE_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;

/// Pixel shaders of draws this does not handle, logged at most.
constexpr size_t MAX_LOGGED_UNSUPPORTED = 16;

} // Anonymous namespace

SceneEnlarger::SceneEnlarger(const Device& device_, const ShaderCompiler& shader_compiler_,
                             Scheduler& scheduler_, DescriptorRing& descriptor_ring_,
                             SamplerHeap& sampler_heap_, CpuDescriptorAllocator& view_descriptors_,
                             CpuDescriptorAllocator& sampler_descriptors_,
                             CpuDescriptorAllocator& rtv_descriptors_)
    : device{device_}, shader_compiler{shader_compiler_}, scheduler{scheduler_},
      descriptor_ring{descriptor_ring_}, sampler_heap{sampler_heap_},
      view_descriptors{view_descriptors_}, sampler_descriptors{sampler_descriptors_},
      rtv_descriptors{rtv_descriptors_} {}

SceneEnlarger::~SceneEnlarger() {
    // The renderer has drained the GPU before its members go away.
    for (const Pass* const pass : {&enlarged, &sharpened}) {
        if (pass->srv.ptr != 0) {
            view_descriptors.Free(pass->srv);
        }
        if (pass->rtv.ptr != 0) {
            rtv_descriptors.Free(pass->rtv);
        }
    }
    if (sampler.ptr != 0) {
        sampler_descriptors.Free(sampler);
    }
}

bool SceneEnlarger::Wanted() const {
    return !failed && SceneEnlarge::Enabled() &&
           Settings::values.scaling_filter.GetValue() == Settings::ScalingFilter::Fsr;
}

D3D12_CPU_DESCRIPTOR_HANDLE SceneEnlarger::Enlarge(const Source& source, u32 target_width,
                                                   u32 target_height, u64 pixel_shader) {
    const std::optional<Fsr::Plan> plan = Fsr::MakePlan(
        source.width, source.height, Common::Rectangle<f32>{0.0f, 0.0f, 1.0f, 1.0f}, target_width,
        target_height, Settings::values.fsr_sharpening_slider.GetValue());
    if (!plan) {
        return {};
    }
    ID3D12PipelineState* easu{};
    ID3D12PipelineState* rcas{};
    try {
        if (!root_signature) {
            CreateRootSignatureAndSampler();
        }
        const Pipelines& pair = EnsurePipelines(source.linear, source.wide_alpha);
        easu = pair.easu.Get();
        rcas = pair.rcas.Get();
        const bool resized = width != target_width || height != target_height;
        const DXGI_FORMAT first = source.wide_alpha ? WIDE_FORMAT : NARROW_FORMAT;
        const DXGI_FORMAT second =
            source.wide_alpha || source.linear ? WIDE_FORMAT : NARROW_FORMAT;
        if (resized || enlarged.format != first) {
            EnsureTarget(enlarged, first, target_width, target_height, L"Scene EASU target");
        }
        if (resized || sharpened.format != second) {
            EnsureTarget(sharpened, second, target_width, target_height, L"Scene RCAS target");
        }
        width = target_width;
        height = target_height;
    } catch (const std::exception& e) {
        LOG_ERROR(Render, "D3D12: the game enlarges its picture itself, with its own filter: {}",
                  e.what());
        failed = true;
        return {};
    }

    // Everything that may flush the list comes before the first command, in one range: a second
    // allocation could retire the first.
    const D3D12_GPU_DESCRIPTOR_HANDLE sampler_table =
        sampler_heap.GetTable({&SAMPLER_KEY, 1}, {&sampler, 1});
    const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> sources{source.srv, enlarged.srv};
    const D3D12_GPU_DESCRIPTOR_HANDLE source_table = descriptor_ring.Upload(sources);
    const D3D12_GPU_DESCRIPTOR_HANDLE enlarged_table{source_table.ptr + descriptor_ring.Stride()};

    if (before_passes) {
        before_passes();
    }
    CommandStream* const cmd = scheduler.CommandList();
    ID3D12DescriptorHeap* const heaps[] = {descriptor_ring.Heap(), sampler_heap.Heap()};
    cmd->SetDescriptorHeaps(2, heaps);
    cmd->SetGraphicsRootSignature(root_signature.Get());
    constexpr std::array<u32, RUNTIME_DATA_COUNT> runtime_data{};
    cmd->SetGraphicsRoot32BitConstants(RUNTIME_DATA, RUNTIME_DATA_COUNT, runtime_data.data(), 0);
    cmd->SetGraphicsRootDescriptorTable(SAMPLER, sampler_table);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    Record(enlarged, easu, source_table, plan->easu, target_width, target_height);
    Record(sharpened, rcas, enlarged_table, plan->rcas, target_width, target_height);

    used = true;
    const Logged state{.source_width = source.width,
                       .source_height = source.height,
                       .target_width = target_width,
                       .target_height = target_height,
                       .linear = source.linear,
                       .sharpness = plan->sharpness};
    if (logged != state) {
        LOG_INFO(Render,
                 "D3D12: FSR 1 in place of the game's own enlargement: {}x{} -> {}x{} "
                 "({:.2f}x{:.2f}), {} color, RCAS {:.2f} stops (PS {:016x}); its interface is "
                 "drawn after it",
                 source.width, source.height, target_width, target_height, plan->scale_x,
                 plan->scale_y, source.linear ? "linear" : "display", plan->sharpness,
                 pixel_shader);
        logged = state;
    }
    return sharpened.srv;
}

void SceneEnlarger::NoteUnsupported(const SceneEnlarge::Draw& draw, u64 pixel_shader) {
    if (logged_unsupported.size() >= MAX_LOGGED_UNSUPPORTED ||
        !logged_unsupported.insert(pixel_shader).second) {
        return;
    }
    LOG_INFO(Render,
             "D3D12: a draw enlarges {}x{} to {}x{} with the game's own filter (PS {:016x}: "
             "color {}, blending {}, depth or stencil {}, plain source {})",
             draw.source_width, draw.source_height, draw.target_width, draw.target_height,
             pixel_shader, static_cast<u32>(draw.color), draw.blends, draw.tests,
             draw.plain_source);
}

void SceneEnlarger::CreateRootSignatureAndSampler() {
    if (!shader_compiler.IsAvailable()) {
        throw std::runtime_error("no shader path");
    }
    const D3D12_DESCRIPTOR_RANGE srv_range{
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        .NumDescriptors = 1,
        .BaseShaderRegister = 0,
        .RegisterSpace = 0,
        .OffsetInDescriptorsFromTableStart = 0,
    };
    const D3D12_DESCRIPTOR_RANGE sampler_range{
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
        .NumDescriptors = 1,
        .BaseShaderRegister = 0,
        .RegisterSpace = 0,
        .OffsetInDescriptorsFromTableStart = 0,
    };
    std::array<D3D12_ROOT_PARAMETER, NUM_ROOT_PARAMETERS> params{};
    params[CONSTANTS].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[CONSTANTS].Constants = {.ShaderRegister = 0, .RegisterSpace = PUSH_CONSTANT_SPACE,
                                   .Num32BitValues = CONSTANT_COUNT};
    params[CONSTANTS].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[SOURCE].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[SOURCE].DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &srv_range};
    params[SOURCE].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[SAMPLER].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[SAMPLER].DescriptorTable = {.NumDescriptorRanges = 1,
                                       .pDescriptorRanges = &sampler_range};
    params[SAMPLER].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[RUNTIME_DATA].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[RUNTIME_DATA].Constants = {.ShaderRegister = 0, .RegisterSpace = RUNTIME_DATA_SPACE,
                                      .Num32BitValues = RUNTIME_DATA_COUNT};
    params[RUNTIME_DATA].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{
        .NumParameters = static_cast<UINT>(params.size()),
        .pParameters = params.data(),
        .NumStaticSamplers = 0,
        .pStaticSamplers = nullptr,
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                 D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                 D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS,
    };
    root_signature = CreateRootSignature(device.Get(), root_desc, "scene FSR root signature");

    const D3D12_SAMPLER_DESC sampler_desc{
        .Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .MipLODBias = 0.0f,
        .MaxAnisotropy = 1,
        .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
        .BorderColor = {},
        .MinLOD = 0.0f,
        .MaxLOD = 0.0f,
    };
    sampler = sampler_descriptors.Allocate();
    device.Get()->CreateSampler(&sampler_desc, sampler);
}

SceneEnlarger::Pipelines& SceneEnlarger::EnsurePipelines(bool linear, bool wide_alpha) {
    Pipelines& pair = pipelines[(linear ? 1 : 0) | (wide_alpha ? 2 : 0)];
    if (pair.easu && pair.rcas) {
        return pair;
    }
    // As in PresentFsr: texcoord.y must be 0 at the top for RCAS, which finds its pixel from it.
    ShaderCompiler::PipelineOptions options{};
    options.yz_flip = DXIL_SPIRV_Y_FLIP_UNCONDITIONAL;
    options.y_flip_mask = 1;
    const auto build = [&](std::span<const u32> ps, DXGI_FORMAT format, const char* what) {
        const std::array<ShaderCompiler::PipelineStage, 2> stages{{
            {VULKAN_FIDELITYFX_FSR_VERT_SPV, DXIL_SPIRV_SHADER_VERTEX},
            {ps, DXIL_SPIRV_SHADER_FRAGMENT},
        }};
        const auto compiled = shader_compiler.CompilePipeline(stages, options);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_signature.Get();
        desc.VS = {compiled[0].dxil.data(), compiled[0].dxil.size()};
        desc.PS = {compiled[1].dxil.data(), compiled[1].dxil.size()};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = format;
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pipeline;
        ThrowIfFailed(device.Get()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)),
                      what);
        return pipeline;
    };
    const DXGI_FORMAT first = wide_alpha ? WIDE_FORMAT : NARROW_FORMAT;
    const DXGI_FORMAT second = wide_alpha || linear ? WIDE_FORMAT : NARROW_FORMAT;
    if (linear) {
        pair.easu = build(D3D12_FSR_EASU_LINEAR_FRAG_SPV, first, "scene EASU, linear color");
        pair.rcas = build(D3D12_FSR_RCAS_LINEAR_FRAG_SPV, second, "scene RCAS, linear color");
    } else {
        pair.easu = build(VULKAN_FIDELITYFX_FSR_EASU_FP32_FRAG_SPV, first, "scene EASU");
        pair.rcas = build(VULKAN_FIDELITYFX_FSR_RCAS_FP32_FRAG_SPV, second, "scene RCAS");
    }
    return pair;
}

void SceneEnlarger::EnsureTarget(Pass& pass, DXGI_FORMAT format, u32 target_width,
                                 u32 target_height, const wchar_t* name) {
    // Frames in flight may still read the old one: the scheduler keeps it alive until then.
    if (pass.texture) {
        scheduler.DeferRelease(std::move(pass.texture));
        pass.texture = nullptr;
    }
    pass.format = DXGI_FORMAT_UNKNOWN;
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = 0,
        .Width = target_width,
        .Height = target_height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = format,
        .SampleDesc = {.Count = 1, .Quality = 0},
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    ThrowIfFailed(device.Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                        nullptr, IID_PPV_ARGS(&pass.texture)),
                  "CreateCommittedResource (scene FSR target)");
    pass.texture->SetName(name);
    // New descriptors: the guest's descriptor tables are reused by the handles they were copied
    // from while no view was freed, and list calls may still have to read the old RTV.
    if (pass.srv.ptr != 0) {
        view_descriptors.Free(pass.srv);
    }
    pass.srv = view_descriptors.Allocate();
    device.Get()->CreateShaderResourceView(pass.texture.Get(), nullptr, pass.srv);
    if (pass.rtv.ptr != 0) {
        rtv_descriptors.Free(pass.rtv);
    }
    pass.rtv = rtv_descriptors.Allocate();
    device.Get()->CreateRenderTargetView(pass.texture.Get(), nullptr, pass.rtv);
    pass.format = format;
}

void SceneEnlarger::Record(Pass& pass, ID3D12PipelineState* pipeline,
                           D3D12_GPU_DESCRIPTOR_HANDLE source, std::span<const u32> constants,
                           u32 target_width, u32 target_height) {
    CommandStream* const cmd = scheduler.CommandList();
    TransitionResource(cmd, pass.texture.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_RENDER_TARGET);
    // Every texel is written: nothing of the last use needs to be kept.
    cmd->DiscardResource(pass.texture.Get());
    cmd->OMSetRenderTargets(1, &pass.rtv, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{
        .TopLeftX = 0.0f,
        .TopLeftY = 0.0f,
        .Width = static_cast<float>(target_width),
        .Height = static_cast<float>(target_height),
        .MinDepth = 0.0f,
        .MaxDepth = 1.0f,
    };
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(target_width),
                             static_cast<LONG>(target_height)};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);
    cmd->SetGraphicsRootDescriptorTable(SOURCE, source);
    cmd->SetGraphicsRoot32BitConstants(CONSTANTS, static_cast<UINT>(constants.size()),
                                       constants.data(), 0);
    scheduler.SetPipelineState(pipeline);
    cmd->DrawInstanced(3, 1, 0, 0);
    TransitionResource(cmd, pass.texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

} // namespace D3D12
