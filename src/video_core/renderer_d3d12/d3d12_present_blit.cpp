// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <exception>
#include <optional>
#include <span>
#include <utility>

#include <boost/container/small_vector.hpp>

#include "common/logging.h"
#include "common/settings.h"
#include "core/frontend/emu_window.h"
#include "video_core/framebuffer_config.h"
#include "video_core/host_shaders/blit_color_float_frag_spv.h"
#include "video_core/host_shaders/d3d12_present_brightness_frag_spv.h"
#include "video_core/renderer_d3d12/d3d12_output_brightness.h"
#include "video_core/renderer_d3d12/d3d12_picture_keeper.h"
#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/present_diag.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/renderer_d3d12.h"

// Presentation of the guest image: a full-screen bilinear blit into the back buffer, or FSR 1
// when it is selected (d3d12_present_fsr.h).

namespace D3D12 {

bool RendererD3D12::CreateBlitPipeline() {
    if (!shader_compiler.IsAvailable()) {
        LOG_WARNING(Render, "D3D12: no shader path, presenting through the CPU");
        return false;
    }
    try {
        ID3D12Device* const dev = device.Get();

        // Eden's blit shaders, exactly as the Vulkan backend uses them, linked as guest pipelines
        // will be. No Y flip: the blit has always run unflipped (see docs/xbox/xbox_d3d12_phase4.md).
        const std::array<ShaderCompiler::PipelineStage, 2> stages{{
            {FULL_SCREEN_TRIANGLE_VERT_SPV, DXIL_SPIRV_SHADER_VERTEX},
            {BLIT_COLOR_FLOAT_FRAG_SPV, DXIL_SPIRV_SHADER_FRAGMENT},
        }};
        auto compiled = shader_compiler.CompilePipeline(stages, {});
        const std::vector<u8> vs = std::move(compiled[0].dxil);
        const std::vector<u8> ps = std::move(compiled[1].dxil);

        // Push constants {tex_scale, tex_offset} arrive as a CBV in PUSH_CONSTANT_SPACE; the
        // combined sampler at set 0 binding 0 becomes t0 + s0 in space 0. The texture and the
        // sampler come from descriptor tables (ring and sampler heap), as guest draws will.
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
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        // {tex_scale, tex_offset} for the vertex stage, then the brightness exponent (word 4);
        // eight words, the 16-byte rows the pixel stage's constant buffer covers.
        params[0].Constants = {.ShaderRegister = 0, .RegisterSpace = PUSH_CONSTANT_SPACE,
                               .Num32BitValues = 8};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {.ShaderRegister = 0, .RegisterSpace = RUNTIME_DATA_SPACE,
                               .Num32BitValues = 12};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &srv_range};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {.NumDescriptorRanges = 1,
                                     .pDescriptorRanges = &sampler_range};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        const D3D12_ROOT_SIGNATURE_DESC root_desc{
            .NumParameters = 4,
            .pParameters = params,
            .NumStaticSamplers = 0,
            .pStaticSamplers = nullptr,
            .Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE,
        };
        blit_root_signature = CreateRootSignature(dev, root_desc, "present blit root signature");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = blit_root_signature.Get();
        pso.VS = {vs.data(), vs.size()};
        pso.PS = {ps.data(), ps.size()};
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = Swapchain::FORMAT;
        pso.SampleDesc.Count = 1;
        // One pipeline per blend mode, indexed by Tegra::BlendMode: nvdisp hands over every guest
        // layer of the frame (the game, an applet over it), each with the blending the guest set.
        // As the Vulkan and OpenGL presenters do, premultiplied is one / one-minus-source-alpha and
        // coverage is source-alpha / one-minus-source-alpha, both keeping the source alpha in the
        // framebuffer alpha, exactly as glBlendFuncSeparate(..., GL_ONE, GL_ZERO) does.
        constexpr std::array<Tegra::BlendMode, 3> BLEND_MODES{
            Tegra::BlendMode::Opaque, Tegra::BlendMode::Premultiplied, Tegra::BlendMode::Coverage};
        static_assert(BLEND_MODES.size() == 3);
        for (const Tegra::BlendMode blending : BLEND_MODES) {
            auto& target = pso.BlendState.RenderTarget[0];
            target = D3D12_RENDER_TARGET_BLEND_DESC{};
            target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            if (blending != Tegra::BlendMode::Opaque) {
                target.BlendEnable = TRUE;
                target.SrcBlend = blending == Tegra::BlendMode::Premultiplied ? D3D12_BLEND_ONE
                                                                            : D3D12_BLEND_SRC_ALPHA;
                target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                target.BlendOp = D3D12_BLEND_OP_ADD;
                target.SrcBlendAlpha = D3D12_BLEND_ONE;
                target.DestBlendAlpha = D3D12_BLEND_ZERO;
                target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            }
            auto& pipeline = blit_pipelines[static_cast<size_t>(blending)];
            ThrowIfFailed(dev->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline)),
                          "CreateGraphicsPipelineState");
        }
        // Output brightness: the same pipelines with the pixel stage that raises the image to a
        // power. Without them the image goes to the screen as it is.
        try {
            const std::array<ShaderCompiler::PipelineStage, 2> brightness_stages{{
                {FULL_SCREEN_TRIANGLE_VERT_SPV, DXIL_SPIRV_SHADER_VERTEX},
                {D3D12_PRESENT_BRIGHTNESS_FRAG_SPV, DXIL_SPIRV_SHADER_FRAGMENT},
            }};
            auto brightness = shader_compiler.CompilePipeline(brightness_stages, {});
            const std::vector<u8> brightness_vs = std::move(brightness[0].dxil);
            const std::vector<u8> brightness_ps = std::move(brightness[1].dxil);
            pso.VS = {brightness_vs.data(), brightness_vs.size()};
            pso.PS = {brightness_ps.data(), brightness_ps.size()};
            for (const Tegra::BlendMode blending : BLEND_MODES) {
                auto& target = pso.BlendState.RenderTarget[0];
                target = D3D12_RENDER_TARGET_BLEND_DESC{};
                target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                if (blending != Tegra::BlendMode::Opaque) {
                    target.BlendEnable = TRUE;
                    target.SrcBlend = blending == Tegra::BlendMode::Premultiplied
                                          ? D3D12_BLEND_ONE
                                          : D3D12_BLEND_SRC_ALPHA;
                    target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                    target.BlendOp = D3D12_BLEND_OP_ADD;
                    target.SrcBlendAlpha = D3D12_BLEND_ONE;
                    target.DestBlendAlpha = D3D12_BLEND_ZERO;
                    target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                }
                ThrowIfFailed(dev->CreateGraphicsPipelineState(
                                  &pso, IID_PPV_ARGS(&brightness_pipelines[static_cast<size_t>(blending)])),
                              "CreateGraphicsPipelineState (output brightness)");
            }
        } catch (const std::exception& e) {
            brightness_pipelines = {};
            LOG_WARNING(Render, "D3D12: output brightness unavailable: {}", e.what());
        }

        const D3D12_SAMPLER_DESC sampler{
            .Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .MipLODBias = 0.0f,
            .MaxAnisotropy = 1,
            .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
            .BorderColor = {0.0f, 0.0f, 0.0f, 1.0f},
            .MinLOD = 0.0f,
            .MaxLOD = D3D12_FLOAT32_MAX,
        };
        linear_sampler = sampler_descriptors.Allocate();
        dev->CreateSampler(&sampler, linear_sampler);

        LOG_INFO(Render,
                 "D3D12: blit pipeline built from translated SPIR-V (VS {} bytes, PS {} bytes)",
                 vs.size(), ps.size());
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(Render, "{} - presenting through the CPU", e.what());
        return false;
    }
}

bool RendererD3D12::CompositeLayers(std::span<const Tegra::FramebufferConfig> framebuffers,
                                    PresentFrame& frame) {
    // nvdisp sorts the display stack back to front: the game's layer first, an applet over it
    // last. Every layer is scaled into the same screen rectangle, only its crop and blend mode
    // differ, as the Vulkan and OpenGL presenters do.
    boost::container::small_vector<CompositeLayer, 4> layers;
    layers.reserve(framebuffers.size());
    composite_held = false;
    bool all_gpu_drawn = true;
    for (const Tegra::FramebufferConfig& framebuffer : framebuffers) {
        const DAddr framebuffer_addr = framebuffer.address + framebuffer.offset;
        const auto texture = rasterizer.AccelerateDisplay(framebuffer, framebuffer_addr);
        if (layers.empty()) {
            composite_lookup = rasterizer.LastDisplayLookup();
        }
        if (!texture || texture->srv.ptr == 0 || texture->width == 0 || texture->height == 0) {
            if (HoldComposite(VideoCommon::FramebufferLookup{}, framebuffers.size())) {
                return false;
            }
            if (accelerated_frames != 0 && !logged_fallback) {
                // Alternating GPU and CPU frames flicker: the CPU path shows guest memory, which
                // GPU rendering never writes. Seen when render target changes went unnoticed.
                LOG_WARNING(Render, "D3D12: framebuffer {:#x} is not a GPU image after {} GPU frames; "
                            "presenting it from guest memory", framebuffer_addr, accelerated_frames);
                logged_fallback = true;
            }
            return false;
        }
        if (!texture->lookup.GpuDrawn() && HoldComposite(texture->lookup, framebuffers.size())) {
            return false;
        }
        all_gpu_drawn &= texture->lookup.GpuDrawn();
        layers.push_back(CompositeLayer{
            .srv = texture->srv,
            .width = texture->width,
            .height = texture->height,
            // Same crop and flips as the Vulkan presenter (Tegra::NormalizeCrop).
            .crop = Tegra::NormalizeCrop(framebuffer, texture->width, texture->height),
            .blending = framebuffer.blending,
        });
    }
    if (layers.size() != logged_layer_count) {
        LOG_INFO(Render, "D3D12: compositing {} guest {} back to front{}", layers.size(),
                 layers.size() == 1 ? "layer" : "layers",
                 layers.size() == 1 ? "" : " (the applet over the game)");
        logged_layer_count = layers.size();
    }
    if (layers.size() == 1 && !logged_accelerated) {
        LOG_INFO(Render, "D3D12: presenting the GPU-rendered guest image ({}x{} image, {}x{} "
                 "framebuffer)", layers.front().width, layers.front().height, framebuffers.front().width,
                 framebuffers.front().height);
        logged_accelerated = true;
    }
    if (PictureKeeper& keeper = rasterizer.Keeper(); keeper.Enabled() && layers.size() == 1) {
        const Tegra::FramebufferConfig& framebuffer = framebuffers.front();
        const D3D12_CPU_DESCRIPTOR_HANDLE shown =
            keeper.Present({.srv = layers.front().srv,
                            .width = layers.front().width,
                            .height = layers.front().height,
                            .address = composite_lookup.gpu_addr,
                            .vsync = framebuffer.vsync_index,
                            .is_new = framebuffer.new_frame});
        if (shown.ptr != 0) {
            layers.front().srv = shown;
        }
    }
    RecordComposite(frame, layers);
    last_shown_gpu_drawn = all_gpu_drawn;
    hold_streak = 0;
    return true;
}

bool RendererD3D12::HoldComposite(const VideoCommon::FramebufferLookup& lookup, size_t layers) {
    // Under GPU rendering guest memory never receives what the GPU drew, so an image the GPU did
    // not draw at the address of frames it did draw (or guest memory itself) shows stale memory:
    // black, mostly. The screen keeps the last frame instead, for a few composites: a game that
    // now shows CPU-written frames gets them after HOLD_LIMIT.
    if (!VideoCommon::PresentDiag::PresentHold() || layers != 1 || !last_shown_gpu_drawn ||
        HasOverlay() || hold_streak >= VideoCommon::PresentDiag::HOLD_LIMIT) {
        return false;
    }
    ++hold_streak;
    composite_held = true;
    VideoCore::Perf::Add(VideoCore::Perf::Counter::PresentHolds, 1);
    if (hold_streak == 1) {
        LOG_DEBUG(Render, "D3D12: present held: {}",
                  lookup.found ? "the image at the address was never drawn by the GPU"
                               : "no GPU image at the address");
    }
    if (black_watch) {
        black_watch->NoteHold();
    }
    return true;
}

void RendererD3D12::RecordComposite(PresentFrame& frame, std::span<const CompositeLayer> layers) {
    // Everything that may flush the list comes first: the FSR target (its creation defers the old
    // one to the current tick), then every descriptor of the frame. The layers and, with FSR, the
    // EASU target go into one range, so no second allocation can retire the first.
    const bool single_layer = layers.size() == 1;
    std::optional<Fsr::Plan> fsr = single_layer ? PlanFsr(layers.front(), true) : std::nullopt;
    if (fsr && !present_fsr.PrepareTarget(*fsr)) {
        fsr.reset();
    }
    // For the frame generation, which leaves an image FSR enlarged alone, here or before the
    // game drew its interface.
    last_composite_fsr = fsr.has_value() || rasterizer.EnlargesScene();
    constexpr u64 LINEAR_SAMPLER_KEY = 0;
    const D3D12_GPU_DESCRIPTOR_HANDLE sampler_table =
        sampler_heap.GetTable({&LINEAR_SAMPLER_KEY, 1}, {&linear_sampler, 1});
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> srvs;
    srvs.reserve(layers.size() + (fsr ? 1 : 0));
    for (const CompositeLayer& layer : layers) {
        srvs.push_back(layer.srv);
    }
    if (fsr) {
        srvs.push_back(present_fsr.TargetSrv());
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE source_table = descriptor_ring.Upload(srvs);

    // Descriptor heaps are command-list state; nothing below can reset the list.
    CommandStream* const cmd = scheduler.CommandList();
    ID3D12DescriptorHeap* const heaps[] = {descriptor_ring.Heap(), sampler_heap.Heap()};
    cmd->SetDescriptorHeaps(2, heaps);
    if (fsr) {
        const D3D12_GPU_DESCRIPTOR_HANDLE target_table{source_table.ptr +
                                                       descriptor_ring.Stride()};
        present_fsr.RecordEasu(cmd, *fsr, source_table, sampler_table);
        BeginComposite(cmd, frame);
        present_fsr.RecordRcas(cmd, *fsr, target_table);
    } else {
        BeginComposite(cmd, frame);
        for (size_t i = 0; i < layers.size(); ++i) {
            const D3D12_GPU_DESCRIPTOR_HANDLE layer_table{source_table.ptr +
                                                          i * descriptor_ring.Stride()};
            RecordBlit(cmd, layers[i], layer_table, sampler_table);
        }
    }
    if (bare_composite) {
        return;
    }
    // After the scaling, as ffx_fsr1.h asks of the UI.
    DrawShaderIndicator(cmd, frame.rtv);
    DrawPerformanceOverlay(cmd, frame.rtv);
    DrawGameMenu(cmd, frame);
}

std::optional<Fsr::Plan> RendererD3D12::PlanFsr(const CompositeLayer& layer, bool single_layer) {
    // Read on the GPU thread, which is also where the frontend changes it (RunOnGpuThread).
    // A failure to build FSR is logged once by PresentFsr, and FSR then counts as off.
    // An applet over the game leaves FSR off without logging: the filter is still selected and the
    // next frame with a single layer logs its state again when it changed.
    if (!single_layer) {
        return std::nullopt;
    }
    const bool enabled =
        Settings::values.scaling_filter.GetValue() == Settings::ScalingFilter::Fsr &&
        present_fsr.EnsurePipelines();
    const auto& screen = render_window.GetFramebufferLayout().screen;
    std::optional<Fsr::Plan> plan;
    if (enabled) {
        // The brightness is raised by the bilinear blit alone: with one set, an image of the
        // screen's size goes on through it.
        // Nor is one whose picture FSR enlarged before the interface was drawn on it
        // (SceneEnlarger): sharpening it again would only roughen the interface's edges.
        plan = Fsr::MakePlan(layer.width, layer.height, layer.crop, screen.GetWidth(),
                             screen.GetHeight(), Settings::values.fsr_sharpening_slider.GetValue(),
                             Fsr::SameSize() && OutputBrightness() == 0 &&
                                 !rasterizer.EnlargesScene());
    }

    // One line whenever what the screen shows changes, not every frame.
    const FsrLogState state{
        .active = plan.has_value(),
        .source_width = layer.width,
        .source_height = layer.height,
        .output_width = screen.GetWidth(),
        .output_height = screen.GetHeight(),
        .sharpness = plan ? plan->sharpness : 0.0f,
    };
    if (enabled && fsr_logged != state) {
        if (plan) {
            LOG_INFO(Render, "D3D12: FSR 1 {}x{} -> {}x{} ({:.2f}x{:.2f}), RCAS {:.2f} stops{}",
                     layer.width, layer.height, plan->output_width, plan->output_height,
                     plan->scale_x, plan->scale_y, plan->sharpness,
                     plan->WithinTunedRange() ? "" : "; beyond EASU's 2x, softer");
        } else {
            LOG_INFO(Render, "D3D12: FSR 1 selected, bilinear blit: the {}x{} screen does not "
                     "enlarge the {}x{} image", screen.GetWidth(), screen.GetHeight(),
                     layer.width, layer.height);
        }
        fsr_logged = state;
    } else if (!enabled && fsr_logged) {
        LOG_INFO(Render, "D3D12: FSR 1 off, bilinear blit");
        fsr_logged.reset();
    }
    if (!enabled || (!plan && rasterizer.EnlargesScene())) {
        present_fsr.ReleaseTarget();
    }
    return plan;
}

void RendererD3D12::BeginComposite(CommandStream* cmd, PresentFrame& frame) {
    frame.Transition(cmd, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = frame.rtv;
    constexpr float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    cmd->ClearRenderTargetView(rtv, black, 0, nullptr);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    // Letterboxed into the layout's screen rectangle, as the Vulkan presenter does.
    const auto& screen = render_window.GetFramebufferLayout().screen;
    const D3D12_VIEWPORT viewport{
        .TopLeftX = static_cast<float>(screen.left),
        .TopLeftY = static_cast<float>(screen.top),
        .Width = static_cast<float>(screen.GetWidth()),
        .Height = static_cast<float>(screen.GetHeight()),
        .MinDepth = 0.0f,
        .MaxDepth = 1.0f,
    };
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(swapchain.Width()),
                             static_cast<LONG>(swapchain.Height())};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &scissor);
}

void RendererD3D12::RecordBlit(CommandStream* cmd, const CompositeLayer& layer,
                               D3D12_GPU_DESCRIPTOR_HANDLE source_table,
                               D3D12_GPU_DESCRIPTOR_HANDLE sampler_table) {
    // The quad runs from the bottom of the screen (y = -1 in D3D12 clip space: tex_offset) to the
    // top (tex_offset + tex_scale), so the top edge samples crop.top.
    const Common::Rectangle<f32>& crop = layer.crop;
    const std::array<float, 4> tex_scale_offset{crop.right - crop.left, crop.top - crop.bottom,
                                                crop.left, crop.bottom};
    cmd->SetGraphicsRootSignature(blit_root_signature.Get());
    // blit_pipelines is the per-blend-mode present pipeline, indexed by Tegra::BlendMode.
    const size_t blend_index = static_cast<size_t>(layer.blending);
    const u32 brightness = OutputBrightness();
    if (brightness != logged_output_brightness) {
        LOG_INFO(Render, "D3D12: output brightness {} (exponent {:.2f}){}", brightness,
                 OUTPUT_BRIGHTNESS_EXPONENTS[brightness],
                 brightness_pipelines[blend_index] ? "" : ", not available: image as it is");
        logged_output_brightness = brightness;
    }
    if (brightness != 0 && brightness_pipelines[blend_index]) {
        scheduler.SetPipelineState(brightness_pipelines[blend_index].Get());
        const float exponent = OUTPUT_BRIGHTNESS_EXPONENTS[brightness];
        cmd->SetGraphicsRoot32BitConstants(0, 1, &exponent, 4);
    } else {
        scheduler.SetPipelineState(blit_pipelines[blend_index].Get());
    }
    cmd->SetGraphicsRoot32BitConstants(0, 4, tex_scale_offset.data(), 0);
    const u32 runtime_data[12]{};
    cmd->SetGraphicsRoot32BitConstants(1, 12, runtime_data, 0);
    cmd->SetGraphicsRootDescriptorTable(2, source_table);
    cmd->SetGraphicsRootDescriptorTable(3, sampler_table);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(3, 1, 0, 0);
}

} // namespace D3D12
