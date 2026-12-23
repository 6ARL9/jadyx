// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>

#include "video_core/renderer_d3d12/d3d12_device.h"
#include "video_core/renderer_d3d12/d3d12_fsr_plan.h"
#include "video_core/renderer_d3d12/d3d12_scene_enlarge_plan.h"

namespace D3D12 {

class CpuDescriptorAllocator;
class DescriptorRing;
class SamplerHeap;
class Scheduler;
class ShaderCompiler;

/// FSR 1 in the place where the game enlarges its own picture.
///
/// The guest's draw stays as it is, with its shader, target and state. Only the texture it samples
/// changes: EASU enlarges the source to the size of the draw's target, RCAS sharpens that, and the
/// draw reads the result one texel per pixel. Whatever else its shader does to the color still
/// happens, and what the game draws afterwards (the interface) is not filtered at all, as
/// ffx_fsr1.h asks. The present then leaves the image alone (RendererD3D12::PlanFsr).
class SceneEnlarger {
public:
    explicit SceneEnlarger(const Device& device, const ShaderCompiler& shader_compiler,
                           Scheduler& scheduler, DescriptorRing& descriptor_ring,
                           SamplerHeap& sampler_heap, CpuDescriptorAllocator& view_descriptors,
                           CpuDescriptorAllocator& sampler_descriptors,
                           CpuDescriptorAllocator& rtv_descriptors);
    ~SceneEnlarger();

    SceneEnlarger(const SceneEnlarger&) = delete;
    SceneEnlarger& operator=(const SceneEnlarger&) = delete;

    /// Called right before the passes are recorded: the guest's queries must not count them.
    void SetBeforePasses(std::function<void()> callback) {
        before_passes = std::move(callback);
    }

    /// Whether draws should be looked at: switched on, FSR chosen, and nothing failed so far.
    [[nodiscard]] bool Wanted() const;

    /// Whether the image the display last showed is stored as sRGB: the passes before it then hold
    /// linear light in their UNORM targets.
    void SetDisplayIsSrgb(bool srgb) noexcept {
        display_is_srgb = srgb;
    }
    [[nodiscard]] bool DisplayIsSrgb() const noexcept {
        return display_is_srgb;
    }

    /// The game's picture has been enlarged here since it started.
    [[nodiscard]] bool Used() const noexcept {
        return used;
    }

    struct Source {
        D3D12_CPU_DESCRIPTOR_HANDLE srv; ///< offline, the one the draw would have sampled
        u32 width;
        u32 height;
        bool linear;     ///< its samples are linear light
        bool wide_alpha; ///< the draw writes an alpha of more than 2 bits
    };
    /// Records both passes and returns the offline SRV of the result, in a readable state. The
    /// caller has put the source in PIXEL_SHADER_RESOURCE and recorded nothing of its draw yet:
    /// this may flush the list. A null handle: the draw keeps its own texture.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Enlarge(const Source& source, u32 target_width,
                                                      u32 target_height, u64 pixel_shader);

    /// Logs once per pixel shader a draw that enlarges a picture in a way this does not handle.
    void NoteUnsupported(const SceneEnlarge::Draw& draw, u64 pixel_shader);

private:
    struct Pass {
        ComPtr<ID3D12Resource> texture; ///< in PIXEL_SHADER_RESOURCE between uses
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        D3D12_CPU_DESCRIPTOR_HANDLE srv{};
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    };
    /// Pipelines of one kind of source.
    struct Pipelines {
        ComPtr<ID3D12PipelineState> easu;
        ComPtr<ID3D12PipelineState> rcas;
    };

    void CreateRootSignatureAndSampler();
    Pipelines& EnsurePipelines(bool linear, bool wide_alpha);
    void EnsureTarget(Pass& pass, DXGI_FORMAT format, u32 width, u32 height, const wchar_t* name);
    void Record(Pass& pass, ID3D12PipelineState* pipeline, D3D12_GPU_DESCRIPTOR_HANDLE source,
                std::span<const u32> constants, u32 width, u32 height);

    const Device& device;
    const ShaderCompiler& shader_compiler;
    Scheduler& scheduler;
    DescriptorRing& descriptor_ring;
    SamplerHeap& sampler_heap;
    CpuDescriptorAllocator& view_descriptors;
    CpuDescriptorAllocator& sampler_descriptors;
    CpuDescriptorAllocator& rtv_descriptors;
    std::function<void()> before_passes;

    ComPtr<ID3D12RootSignature> root_signature;
    D3D12_CPU_DESCRIPTOR_HANDLE sampler{};
    std::array<Pipelines, 4> pipelines; ///< [linear | wide_alpha << 1]
    Pass enlarged;                      ///< EASU's output
    Pass sharpened;                     ///< RCAS's output, what the guest's draw samples
    u32 width{};
    u32 height{};

    bool failed{};
    bool display_is_srgb{};
    bool used{};
    struct Logged {
        u32 source_width{}, source_height{}, target_width{}, target_height{};
        bool linear{};
        f32 sharpness{};
        bool operator==(const Logged&) const = default;
    };
    std::optional<Logged> logged;
    std::unordered_set<u64> logged_unsupported;
};

} // namespace D3D12
