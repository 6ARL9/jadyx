// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>

#include "video_core/renderer_d3d12/d3d12_device.h"

namespace D3D12 {

class CommandStream;
class CpuDescriptorAllocator;
class DescriptorRing;
class Image;
class SamplerHeap;
class Scheduler;
class ShaderCompiler;

/// No black screens between two scenes of a game (boot.cfg "picture_keep=1").
///
/// A game hides a scene change: it draws a black layer over its finished picture, more opaque in
/// every frame, or it stops drawing the scene while it loads. Here the screen gets a little darker
/// with the layer, never black; the last good picture stays while there is nothing else, and the
/// next scene comes over it little by little, from its first picture on. The game's own images are never touched: only what the present
/// samples changes, so nothing the game reads back or draws later can differ.
///
/// The GPU decides (host_shaders/d3d12_picture_keep.comp), because only it knows what the picture
/// holds by the time it is presented. GPU thread only.
class PictureKeeper {
public:
    explicit PictureKeeper(const Device& device, const ShaderCompiler& compiler,
                           Scheduler& scheduler, DescriptorRing& descriptor_ring,
                           SamplerHeap& sampler_heap, CpuDescriptorAllocator& view_descriptors);
    ~PictureKeeper();

    PictureKeeper(const PictureKeeper&) = delete;
    PictureKeeper& operator=(const PictureKeeper&) = delete;

    /// Switched on, and nothing failed so far.
    [[nodiscard]] bool Enabled() const noexcept;

    struct Layer {
        u64 vertex_shader{};
        u64 pixel_shader{};
        u32 vertices{};
        u32 instances{};
        bool blends{};
        bool textured{}; ///< its pixel shader samples something
    };
    /// Before a draw on target, a render target already found for it: copies the picture when the
    /// draw may be the layer that hides it. Records copies and barriers only, never flushes.
    void BeforeDraw(Image& target, const Layer& layer);

    struct Picture {
        D3D12_CPU_DESCRIPTOR_HANDLE srv; ///< offline; its image can be sampled by any stage
        u32 width;
        u32 height;
        u64 address; ///< GPU address of the image
        u64 vsync;
        bool is_new; ///< the game queued it just now
    };
    /// What to present for the game's picture: an offline SRV of the same size, in a readable
    /// state, or a null handle to present the picture itself. May flush the list.
    [[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Present(const Picture& picture);

private:
    struct Texture {
        ComPtr<ID3D12Resource> resource; ///< in READ_STATE between uses
        D3D12_CPU_DESCRIPTOR_HANDLE srv{};
        D3D12_CPU_DESCRIPTOR_HANDLE uav{};
        u32 width{};
        u32 height{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    };
    /// One of the images the game presents in turn.
    struct Screen {
        u64 address{};
        u64 last_shown{};
        Texture before;      ///< the picture before its last layer
        bool fresh{};        ///< before belongs to the picture being drawn
        u32 copies{};        ///< this picture's
        Layer last{};        ///< the last draw on it
        Layer expected{};    ///< the last draw on the picture before
        Layer copied{};      ///< the draw before was taken for
        u32 draws_after{};   ///< draws since then
    };
    /// What the shader leaves behind a picture, as d3d12_picture_keep.comp numbers it.
    struct Result {
        u64 tick{};
        u64 vsync{};
        Layer layer{};
        u32 draws_after{};
        bool had_before{};
        bool pending{};
    };

    void CreatePipeline();
    bool EnsureTextures(u32 width, u32 height);
    void CreateTexture(Texture& texture, u32 width, u32 height, DXGI_FORMAT format,
                       DXGI_FORMAT view_format, bool uav, const wchar_t* name);
    void Release(Texture& texture);
    Screen* Find(u64 address) noexcept;
    Screen& FindOrAdd(u64 address);
    void Dispatch(u32 stage, u32 flags, float elapsed_ms, D3D12_CPU_DESCRIPTOR_HANDLE after,
                  D3D12_CPU_DESCRIPTOR_HANDLE before, Texture* dest, u32 groups_x, u32 groups_y);
    void RecordResult(const Picture& picture, const Screen* screen, bool has_before);
    void Poll();
    void Note(const Result& result, std::span<const u32> words);
    void LogSummary(u64 vsync);

    const Device& device;
    const ShaderCompiler& compiler;
    Scheduler& scheduler;
    DescriptorRing& descriptor_ring;
    SamplerHeap& sampler_heap;
    CpuDescriptorAllocator& view_descriptors;

    bool failed{};
    ComPtr<ID3D12RootSignature> root_signature;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12Resource> state;    ///< counters and decisions, on the GPU
    ComPtr<ID3D12Resource> readback; ///< the decisions, for the log and the launch screen
    D3D12_CPU_DESCRIPTOR_HANDLE null_srv{};
    D3D12_CPU_DESCRIPTOR_HANDLE null_uav{};

    std::array<Texture, 2> shown; ///< what the screen shows, this picture and the last in turn
    Texture kept;
    Texture leaving; ///< on the screen when the next scene began to come over it
    u32 current{};
    u32 sizes{};
    bool reset{true};
    u64 last_address{};
    u64 last_vsync{};
    u64 pictures{};
    std::array<Screen, 4> screens{};

    static constexpr u32 NUM_RESULTS = 8;
    std::array<Result, NUM_RESULTS> results{};
    u64 next_result{};
    u64 next_to_read{};

    // The log: one line per black stretch, one summary a minute.
    struct Stretch {
        u64 first_vsync{};
        u64 last_vsync{};
        u32 pictures{};
        u32 sparse{};
        u32 released{};
        float most_share{};
        bool layer{};
    };
    std::optional<Stretch> stretch;
    u64 stretches{};
    u64 naturals{};       ///< the game's own blacks, shown (picture_keep_level=0)
    u64 kept_vsyncs{};
    u64 longest{};
    u64 uncovered{};      ///< pictures shown without their black layer
    u64 uncovered_run{};
    u64 undone{};         ///< pictures the game darkened itself, shown brighter
    u64 held_back{};      ///< pictures of the dark end of such a fade
    u64 released_total{};
    u64 summary_vsync{};
    u64 logged{};
    std::array<u64, 8> logged_layers{};
    u32 logged_layer_count{};
};

} // namespace D3D12
