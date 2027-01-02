// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_d3d12/d3d12_picture_keeper.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <spirv_to_dxil.h>

#include "common/div_ceil.h"
#include "common/logging.h"
#include "video_core/host_shaders/d3d12_picture_keep_comp_spv.h"
#include "video_core/present_diag.h"
#include "video_core/renderer_d3d12/d3d12_command_stream.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_shader_compiler.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"

namespace D3D12 {
namespace {

// Root signature: push constants, a table of the sampled textures (t0-t4, bindings 0-4) and the
// storage image (u5), the state buffer as a root UAV (u6), spirv_to_dxil's runtime data.
constexpr u32 CONSTANTS_PARAM = 0;
constexpr u32 TABLE_PARAM = 1;
constexpr u32 STATE_PARAM = 2;
constexpr u32 RUNTIME_DATA_PARAM = 3;
constexpr u32 CONSTANT_WORDS = 9;
constexpr u32 NUM_SOURCES = 5;
constexpr u32 TABLE_SIZE = NUM_SOURCES + 1;

// As in d3d12_picture_keep.comp.
constexpr u32 STAGE_MEASURE = 0;
constexpr u32 STAGE_SETTLE = 1;
constexpr u32 STAGE_LEAVE = 2;
constexpr u32 STAGE_SHOW = 3;
constexpr u32 STAGE_KEEP = 4;
constexpr u32 HAS_BEFORE = 1;
constexpr u32 RESET = 2;
constexpr u32 ONE_SAMPLE = 4;
constexpr u32 SMOOTH = 8;
constexpr u32 GROUP_SIZE = 8;
constexpr u32 STATE_WORDS = 64;
constexpr u32 RESULT_WORDS = 52; // STATE_END
enum Word : u32 {
    MODE = 24,
    USE_BEFORE = 25,
    DIMMING = 31,
    SHARE = 42,
    WAIT_MS = 46,
};
constexpr u32 MODE_LIVE = 0;
constexpr u32 MODE_HELD = 1;
constexpr u32 MODE_SPARSE = 2;

constexpr u64 STATE_BYTES = STATE_WORDS * sizeof(u32);
constexpr u64 RESULT_BYTES = 256;
static_assert(RESULT_WORDS * sizeof(u32) <= RESULT_BYTES && STATE_BYTES <= RESULT_BYTES);

constexpr D3D12_RESOURCE_STATES READ_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr DXGI_FORMAT SHOWN_FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;
/// What is shown when its gradients are made smooth: with values between two of the picture's.
constexpr DXGI_FORMAT SMOOTH_FORMAT = DXGI_FORMAT_R10G10B10A2_UNORM;
/// Larger pictures add up one texel of each 8x8 instead of four: the sums are 32 bits.
constexpr u64 MOST_SAMPLED_TEXELS = 1280 * 720 + 1280 * 16;
constexpr u32 MAX_SIDE = 4096;
/// Copies of one picture: a game with more flat layers than this draws its interface with them.
constexpr u32 MAX_COPIES = 3;
/// Sizes of picture in one run: three textures are made for each.
constexpr u32 MAX_SIZES = 32;
constexpr double VSYNC_MS = 1000.0 / 59.94;
constexpr u64 SUMMARY_VSYNCS = 60 * 60;
constexpr u64 MAX_LOGGED = 400;

/// The formats a copy of an 8-bit colour image is made in and sampled in, UNKNOWN for any other.
/// Sampled as the present samples it: an sRGB image as the plain bytes it holds.
struct CopyFormats {
    DXGI_FORMAT resource{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT view{DXGI_FORMAT_UNKNOWN};
};

CopyFormats FormatsOf(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM};
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return {DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM};
    default:
        return {};
    }
}

bool SameShaders(const PictureKeeper::Layer& a, const PictureKeeper::Layer& b) {
    return a.vertex_shader == b.vertex_shader && a.pixel_shader == b.pixel_shader &&
           a.vertices == b.vertices;
}

/// A quad or a triangle, blended once over what is there.
bool IsLayer(const PictureKeeper::Layer& layer) {
    return layer.blends && layer.vertices != 0 && layer.vertices <= 6 && layer.instances == 1;
}

} // Anonymous namespace

PictureKeeper::PictureKeeper(const Device& device_, const ShaderCompiler& compiler_,
                             Scheduler& scheduler_, DescriptorRing& descriptor_ring_,
                             SamplerHeap& sampler_heap_, CpuDescriptorAllocator& view_descriptors_)
    : device{device_}, compiler{compiler_}, scheduler{scheduler_},
      descriptor_ring{descriptor_ring_}, sampler_heap{sampler_heap_},
      view_descriptors{view_descriptors_} {
    // The library can start another game in the same process.
    VideoCommon::PresentDiag::kept_stretches.store(0, std::memory_order_relaxed);
    VideoCommon::PresentDiag::kept_ms.store(0, std::memory_order_relaxed);
    VideoCommon::PresentDiag::kept_longest_ms.store(0, std::memory_order_relaxed);
}

PictureKeeper::~PictureKeeper() {
    // The renderer has drained the GPU before its members go away.
    const auto free = [this](D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        if (handle.ptr != 0) {
            view_descriptors.Free(handle);
        }
    };
    for (const Texture* const texture :
         {&shown[0], &shown[1], &kept, &leaving, &screens[0].before, &screens[1].before, &screens[2].before,
          &screens[3].before}) {
        free(texture->srv);
        free(texture->uav);
    }
    free(null_srv);
    free(null_uav);
}

bool PictureKeeper::Enabled() const noexcept {
    return !failed && VideoCommon::PresentDiag::PictureKeep();
}

PictureKeeper::Screen* PictureKeeper::Find(u64 address) noexcept {
    const auto it = std::ranges::find(screens, address, &Screen::address);
    return address != 0 && it != screens.end() ? &*it : nullptr;
}

PictureKeeper::Screen& PictureKeeper::FindOrAdd(u64 address) {
    if (Screen* const known = Find(address)) {
        return *known;
    }
    Screen& oldest = *std::ranges::min_element(screens, {}, &Screen::last_shown);
    Texture texture = std::move(oldest.before);
    oldest = Screen{};
    oldest.before = std::move(texture); // most likely of the size the new one needs
    oldest.address = address;
    return oldest;
}

void PictureKeeper::BeforeDraw(Image& target, const Layer& layer) {
    Screen* const screen = Find(target.gpu_addr);
    if (!screen) {
        return; // never shown so far
    }
    screen->last = layer;
    // The layer that hides the picture has no texture, or is where the last picture ended.
    if (!IsLayer(layer) || (layer.textured && !SameShaders(layer, screen->expected)) ||
        screen->copies >= MAX_COPIES) {
        ++screen->draws_after;
        return;
    }
    ID3D12Resource* const source = target.Handle();
    if (!source) {
        return;
    }
    const D3D12_RESOURCE_DESC desc = source->GetDesc();
    const CopyFormats formats = FormatsOf(desc.Format);
    if (formats.resource == DXGI_FORMAT_UNKNOWN ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || desc.Width > MAX_SIDE ||
        desc.Height > MAX_SIDE) {
        return;
    }
    Texture& copy = screen->before;
    const u32 width = static_cast<u32>(desc.Width);
    const u32 height = desc.Height;
    try {
        if (!copy.resource || copy.width != width || copy.height != height ||
            copy.format != formats.resource) {
            CreateTexture(copy, width, height, formats.resource, formats.view, false,
                          L"Picture before its layer");
        }
    } catch (const std::exception& e) {
        LOG_ERROR(Render, "D3D12: black screens stay as the game draws them: {}", e.what());
        failed = true;
        return;
    }
    target.Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    CommandStream* const cmd = scheduler.CommandList();
    TransitionResource(cmd, copy.resource.Get(), READ_STATE, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyResource(copy.resource.Get(), source);
    TransitionResource(cmd, copy.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, READ_STATE);
    screen->fresh = true;
    screen->copied = layer;
    screen->draws_after = 0;
    ++screen->copies;
}

D3D12_CPU_DESCRIPTOR_HANDLE PictureKeeper::Present(const Picture& picture) {
    if (picture.width == 0 || picture.height == 0 || picture.width > MAX_SIDE ||
        picture.height > MAX_SIDE) {
        return {};
    }
    const bool repeated = !picture.is_new && pictures != 0 && picture.address == last_address &&
                          shown[current].width == picture.width &&
                          shown[current].height == picture.height;
    if (repeated) {
        return shown[current].srv;
    }
    try {
        if (!pipeline) {
            CreatePipeline();
        }
        if (!EnsureTextures(picture.width, picture.height)) {
            return {};
        }
        Poll();
        Screen& screen = FindOrAdd(picture.address);
        screen.last_shown = ++pictures;
        const bool has_before = screen.fresh && screen.before.width == picture.width &&
                                screen.before.height == picture.height;
        const double elapsed =
            last_vsync != 0 && picture.vsync > last_vsync
                ? std::min(static_cast<double>(picture.vsync - last_vsync), 6.0) * VSYNC_MS
                : VSYNC_MS;
        const u32 flags =
            (has_before ? HAS_BEFORE : 0) | (reset ? RESET : 0) |
            (shown[0].format == SMOOTH_FORMAT ? SMOOTH : 0) |
            (static_cast<u64>(picture.width) * picture.height > MOST_SAMPLED_TEXELS ? ONE_SAMPLE : 0);
        const D3D12_CPU_DESCRIPTOR_HANDLE before = has_before ? screen.before.srv : null_srv;
        const float ms = static_cast<float>(elapsed);
        const u32 groups_x = Common::DivCeil(picture.width, GROUP_SIZE);
        const u32 groups_y = Common::DivCeil(picture.height, GROUP_SIZE);
        // One invocation of the first stage reads a whole 8x8.
        Dispatch(STAGE_MEASURE, flags, ms, picture.srv, before, nullptr,
                 Common::DivCeil(groups_x, GROUP_SIZE), Common::DivCeil(groups_y, GROUP_SIZE));
        Dispatch(STAGE_SETTLE, flags, ms, picture.srv, before, nullptr, 1, 1);
        Dispatch(STAGE_LEAVE, flags, ms, picture.srv, before, &leaving, groups_x, groups_y);
        Dispatch(STAGE_SHOW, flags, ms, picture.srv, before, &shown[current ^ 1], groups_x,
                 groups_y);
        Dispatch(STAGE_KEEP, flags, ms, picture.srv, before, &kept, groups_x, groups_y);
        RecordResult(picture, &screen, has_before);
        current ^= 1;
        reset = false;
        last_address = picture.address;
        last_vsync = picture.vsync;
        screen.expected = screen.last;
        screen.fresh = false;
        screen.copies = 0;
        screen.draws_after = 0;
        return shown[current].srv;
    } catch (const std::exception& e) {
        LOG_ERROR(Render, "D3D12: black screens stay as the game draws them: {}", e.what());
        failed = true;
        return {};
    }
}

void PictureKeeper::CreatePipeline() {
    if (!compiler.IsAvailable()) {
        throw std::runtime_error("no shader path");
    }
    const std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{{
        {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
         .NumDescriptors = NUM_SOURCES,
         .BaseShaderRegister = 0,
         .RegisterSpace = 0,
         .OffsetInDescriptorsFromTableStart = 0},
        {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
         .NumDescriptors = 1,
         .BaseShaderRegister = NUM_SOURCES,
         .RegisterSpace = 0,
         .OffsetInDescriptorsFromTableStart = NUM_SOURCES},
    }};
    std::array<D3D12_ROOT_PARAMETER, 4> params{};
    params[CONSTANTS_PARAM].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[CONSTANTS_PARAM].Constants = {.ShaderRegister = 0,
                                         .RegisterSpace = PUSH_CONSTANT_SPACE,
                                         .Num32BitValues = CONSTANT_WORDS};
    params[TABLE_PARAM].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[TABLE_PARAM].DescriptorTable = {.NumDescriptorRanges = static_cast<UINT>(ranges.size()),
                                           .pDescriptorRanges = ranges.data()};
    params[STATE_PARAM].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[STATE_PARAM].Descriptor = {.ShaderRegister = NUM_SOURCES + 1, .RegisterSpace = 0};
    params[RUNTIME_DATA_PARAM].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[RUNTIME_DATA_PARAM].Constants = {
        .ShaderRegister = 0,
        .RegisterSpace = RUNTIME_DATA_SPACE,
        .Num32BitValues = static_cast<UINT>(sizeof(dxil_spirv_compute_runtime_data) / sizeof(u32))};
    for (auto& param : params) {
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // The shader only fetches texels; its textures come with a sampler all the same.
    std::array<D3D12_STATIC_SAMPLER_DESC, NUM_SOURCES> samplers{};
    for (u32 index = 0; index < NUM_SOURCES; ++index) {
        samplers[index] = {
            .Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
            .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            .MipLODBias = 0.0f,
            .MaxAnisotropy = 1,
            .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
            .BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK,
            .MinLOD = 0.0f,
            .MaxLOD = 0.0f,
            .ShaderRegister = index,
            .RegisterSpace = 0,
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
        };
    }
    const D3D12_ROOT_SIGNATURE_DESC root_desc{
        .NumParameters = static_cast<UINT>(params.size()),
        .pParameters = params.data(),
        .NumStaticSamplers = static_cast<UINT>(samplers.size()),
        .pStaticSamplers = samplers.data(),
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE,
    };
    root_signature = CreateRootSignature(device.Get(), root_desc, "picture keeper root signature");

    state = CreateCommittedBuffer(device.Get(), STATE_BYTES, D3D12_HEAP_TYPE_DEFAULT,
                                  D3D12_RESOURCE_STATE_COMMON,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                  "CreateCommittedResource (picture keeper state)");
    readback = CreateCommittedBuffer(device.Get(), RESULT_BYTES * NUM_RESULTS,
                                     D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_FLAG_NONE,
                                     "CreateCommittedResource (picture keeper results)");

    const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{
        .Format = SHOWN_FORMAT,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1, .PlaneSlice = 0,
                      .ResourceMinLODClamp = 0.0f},
    };
    null_srv = view_descriptors.Allocate();
    device.Get()->CreateShaderResourceView(nullptr, &srv_desc, null_srv);
    const D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{
        .Format = SHOWN_FORMAT,
        .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D,
        .Texture2D = {.MipSlice = 0, .PlaneSlice = 0},
    };
    null_uav = view_descriptors.Allocate();
    device.Get()->CreateUnorderedAccessView(nullptr, nullptr, &uav_desc, null_uav);

    const std::vector<u8> dxil =
        compiler.Compile(D3D12_PICTURE_KEEP_COMP_SPV, DXIL_SPIRV_SHADER_COMPUTE);
    const D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{
        .pRootSignature = root_signature.Get(),
        .CS = {dxil.data(), dxil.size()},
    };
    ThrowIfFailed(device.Get()->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)),
                  "CreateComputePipelineState (picture keeper)");
    LOG_INFO(Render,
             "D3D12: no black between scenes: the last picture stays for up to {} s, at {}% of its "
             "brightness, under what is lit in up to {}% of a black one; the next scene comes over "
             "it in up to {} ms (at 0% the game's own fades are shown, and only a sudden black is "
             "covered); soft gradients {}",
             VideoCommon::PresentDiag::picture_keep_s.load(std::memory_order_relaxed),
             VideoCommon::PresentDiag::picture_keep_level.load(std::memory_order_relaxed),
             VideoCommon::PresentDiag::picture_keep_sparse.load(std::memory_order_relaxed),
             VideoCommon::PresentDiag::picture_keep_change_ms.load(std::memory_order_relaxed),
             VideoCommon::PresentDiag::picture_smooth.load(std::memory_order_relaxed)
                 ? "made smooth"
                 : "as the game leaves them");
}

bool PictureKeeper::EnsureTextures(u32 width, u32 height) {
    if (kept.resource && kept.width == width && kept.height == height) {
        return true;
    }
    if (++sizes > MAX_SIZES) {
        LOG_WARNING(Render, "D3D12: the game's picture changed size {} times: black screens stay as "
                    "the game draws them", sizes);
        failed = true;
        return false;
    }
    const DXGI_FORMAT format =
        VideoCommon::PresentDiag::picture_smooth.load(std::memory_order_relaxed) ? SMOOTH_FORMAT
                                                                                 : SHOWN_FORMAT;
    CreateTexture(shown[0], width, height, format, format, true, L"Picture shown 0");
    CreateTexture(shown[1], width, height, format, format, true, L"Picture shown 1");
    CreateTexture(kept, width, height, SHOWN_FORMAT, SHOWN_FORMAT, true, L"Picture kept");
    CreateTexture(leaving, width, height, SHOWN_FORMAT, SHOWN_FORMAT, true, L"Picture leaving");
    reset = true;
    return true;
}

void PictureKeeper::Release(Texture& texture) {
    if (texture.resource) {
        scheduler.DeferRelease(std::move(texture.resource));
    }
    for (D3D12_CPU_DESCRIPTOR_HANDLE* const handle : {&texture.srv, &texture.uav}) {
        if (handle->ptr != 0) {
            view_descriptors.Free(*handle);
        }
    }
    texture = Texture{};
}

void PictureKeeper::CreateTexture(Texture& texture, u32 width, u32 height, DXGI_FORMAT format,
                                  DXGI_FORMAT view_format, bool uav, const wchar_t* name) {
    Release(texture);
    ID3D12Device* const dev = device.Get();
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = 0,
        .Width = width,
        .Height = height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = format,
        .SampleDesc = {.Count = 1, .Quality = 0},
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        .Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE,
    };
    ComPtr<ID3D12Resource> resource;
    ThrowIfFailed(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, READ_STATE,
                                               nullptr, IID_PPV_ARGS(&resource)),
                  "CreateCommittedResource (picture keeper)");
    resource->SetName(name);
    const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{
        .Format = view_format,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1, .PlaneSlice = 0,
                      .ResourceMinLODClamp = 0.0f},
    };
    texture.srv = view_descriptors.Allocate();
    dev->CreateShaderResourceView(resource.Get(), &srv_desc, texture.srv);
    if (uav) {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{
            .Format = view_format,
            .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D,
            .Texture2D = {.MipSlice = 0, .PlaneSlice = 0},
        };
        texture.uav = view_descriptors.Allocate();
        dev->CreateUnorderedAccessView(resource.Get(), nullptr, &uav_desc, texture.uav);
    }
    texture.resource = std::move(resource);
    texture.width = width;
    texture.height = height;
    texture.format = format;
}

void PictureKeeper::Dispatch(u32 stage, u32 flags, float elapsed_ms,
                             D3D12_CPU_DESCRIPTOR_HANDLE after, D3D12_CPU_DESCRIPTOR_HANDLE before,
                             Texture* dest, u32 groups_x, u32 groups_y) {
    // Descriptors first: a full ring flushes the command list.
    const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, TABLE_SIZE> descriptors{
        after,
        before,
        shown[current].srv, // written by the picture before: never dest
        dest == &kept ? null_srv : kept.srv,
        dest == &leaving ? null_srv : leaving.srv,
        dest ? dest->uav : null_uav,
    };
    const D3D12_GPU_DESCRIPTOR_HANDLE table = descriptor_ring.Upload(descriptors);
    CommandStream* const cmd = scheduler.CommandList();
    if (dest) {
        TransitionResource(cmd, dest->resource.Get(), READ_STATE,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    ID3D12DescriptorHeap* const heaps[] = {descriptor_ring.Heap(), sampler_heap.Heap()};
    cmd->SetDescriptorHeaps(2, heaps);
    cmd->SetComputeRootSignature(root_signature.Get());
    scheduler.SetPipelineState(pipeline.Get());
    const float limit_ms =
        1000.0f * static_cast<float>(
                      VideoCommon::PresentDiag::picture_keep_s.load(std::memory_order_relaxed));
    const float sparse =
        0.01f * static_cast<float>(
                    VideoCommon::PresentDiag::picture_keep_sparse.load(std::memory_order_relaxed));
    const float level =
        0.01f * static_cast<float>(
                    VideoCommon::PresentDiag::picture_keep_level.load(std::memory_order_relaxed));
    const float change_ms = static_cast<float>(
        VideoCommon::PresentDiag::picture_keep_change_ms.load(std::memory_order_relaxed));
    const std::array<u32, CONSTANT_WORDS> constants{
        stage,
        kept.width,
        kept.height,
        flags,
        std::bit_cast<u32>(elapsed_ms),
        std::bit_cast<u32>(limit_ms),
        std::bit_cast<u32>(sparse),
        std::bit_cast<u32>(level),
        std::bit_cast<u32>(change_ms),
    };
    cmd->SetComputeRoot32BitConstants(CONSTANTS_PARAM, CONSTANT_WORDS, constants.data(), 0);
    cmd->SetComputeRootDescriptorTable(TABLE_PARAM, table);
    cmd->SetComputeRootUnorderedAccessView(STATE_PARAM, state->GetGPUVirtualAddress());
    dxil_spirv_compute_runtime_data data{};
    data.group_count_x = groups_x;
    data.group_count_y = groups_y;
    data.group_count_z = 1;
    std::array<u32, sizeof(data) / sizeof(u32)> words{};
    std::memcpy(words.data(), &data, sizeof(data));
    cmd->SetComputeRoot32BitConstants(RUNTIME_DATA_PARAM, static_cast<UINT>(words.size()),
                                      words.data(), 0);
    cmd->Dispatch(groups_x, groups_y, 1);
    if (dest) {
        TransitionResource(cmd, dest->resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           READ_STATE);
    }
    // Every stage reads what the one before left in the state.
    const D3D12_RESOURCE_BARRIER barrier = UavBarrier(state.Get());
    cmd->ResourceBarrier(1, &barrier);
}

void PictureKeeper::RecordResult(const Picture& picture, const Screen* screen, bool has_before) {
    const u32 index = static_cast<u32>(next_result % NUM_RESULTS);
    if (results[index].pending) {
        return; // the GPU is that many pictures behind: this one goes unread
    }
    CommandStream* const cmd = scheduler.CommandList();
    TransitionResource(cmd, state.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyBufferRegion(readback.Get(), index * RESULT_BYTES, state.Get(), 0,
                          RESULT_WORDS * sizeof(u32));
    TransitionResource(cmd, state.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    results[index] = Result{
        .tick = scheduler.CurrentTick(),
        .vsync = picture.vsync,
        .layer = screen->copied,
        .draws_after = screen->draws_after,
        .had_before = has_before,
        .pending = true,
    };
    ++next_result;
}

void PictureKeeper::Poll() {
    while (next_to_read != next_result) {
        const u32 index = static_cast<u32>(next_to_read % NUM_RESULTS);
        Result& result = results[index];
        if (!scheduler.IsFree(result.tick)) {
            break;
        }
        const u64 base = index * RESULT_BYTES;
        const D3D12_RANGE read_range{base, base + RESULT_WORDS * sizeof(u32)};
        u8* mapped = nullptr;
        if (SUCCEEDED(readback->Map(0, &read_range, reinterpret_cast<void**>(&mapped)))) {
            std::array<u32, RESULT_WORDS> words{};
            std::memcpy(words.data(), mapped + base, sizeof(words));
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
            Note(result, words);
        }
        result.pending = false;
        ++next_to_read;
    }
}

void PictureKeeper::Note(const Result& result, std::span<const u32> words) {
    const u32 mode = words[MODE];
    const bool used_before = words[USE_BEFORE] != 0;
    undone += words[DIMMING] != 0 ? 1 : 0;
    held_back += std::bit_cast<float>(words[WAIT_MS]) > 0.0f ? 1 : 0;
    const float share = std::bit_cast<float>(words[SHARE]);
    if (used_before) {
        ++uncovered;
        ++uncovered_run;
        // Which draw of the game hides its picture: once for each, for the next version.
        const u64 shader = result.layer.pixel_shader;
        if (logged_layer_count < logged_layers.size() &&
            std::ranges::find(logged_layers, shader) == logged_layers.end()) {
            logged_layers[logged_layer_count++] = shader;
            LOG_INFO(Render,
                     "D3D12: a black layer over the picture is made lighter: {} vertices, VS {:016x} "
                     "PS {:016x}, {}, {} draws after it",
                     result.layer.vertices, result.layer.vertex_shader, shader,
                     result.layer.textured ? "textured" : "no texture", result.draws_after);
        }
    }
    if (mode == MODE_LIVE) {
        VideoCommon::PresentDiag::lit_pictures.fetch_add(1, std::memory_order_relaxed);
        if (stretch) {
            const u64 lasted = result.vsync - std::min(result.vsync, stretch->first_vsync);
            const bool natural = stretch->released == stretch->pictures; // shown as it is
            ++(natural ? naturals : stretches);
            if (!natural) {
                kept_vsyncs += lasted;
                longest = std::max(longest, lasted);
            }
            VideoCommon::PresentDiag::kept_stretches.store(stretches, std::memory_order_relaxed);
            VideoCommon::PresentDiag::kept_ms.store(
                static_cast<u64>(static_cast<double>(kept_vsyncs) * VSYNC_MS),
                std::memory_order_relaxed);
            VideoCommon::PresentDiag::kept_longest_ms.store(
                static_cast<u64>(static_cast<double>(longest) * VSYNC_MS),
                std::memory_order_relaxed);
            if (logged++ < MAX_LOGGED) {
                LOG_INFO(Render,
                         "D3D12: black for {:.0f} ms (from vsync {}), {}: {} pictures, {} of them "
                         "with something on black (up to {:.1f}%), {} shown as they were; {}",
                         static_cast<double>(lasted) * VSYNC_MS, stretch->first_vsync,
                         natural ? "the game's own, shown as it is"
                                 : "the last picture shown instead",
                         stretch->pictures, stretch->sparse, 100.0f * stretch->most_share,
                         stretch->released,
                         stretch->layer ? "the scene had gone under a black layer"
                                        : "no black layer seen before it");
            }
            stretch.reset();
            uncovered_run = 0;
        }
        if (!used_before) {
            uncovered_run = 0;
        }
    } else {
        if (!stretch) {
            stretch = Stretch{.first_vsync = result.vsync, .layer = uncovered_run != 0};
        }
        stretch->last_vsync = result.vsync;
        ++stretch->pictures;
        stretch->sparse += mode == MODE_SPARSE ? 1 : 0;
        stretch->most_share = std::max(stretch->most_share, mode == MODE_SPARSE ? share : 0.0f);
        if (mode != MODE_HELD && mode != MODE_SPARSE) {
            ++stretch->released;
            ++released_total;
        }
    }
    if (result.vsync >= summary_vsync + SUMMARY_VSYNCS || result.vsync < summary_vsync) {
        LogSummary(result.vsync);
    }
}

void PictureKeeper::LogSummary(u64 vsync) {
    summary_vsync = vsync;
    LOG_INFO(Render,
             "D3D12: no black between scenes, so far: {} black stretches covered, {:.1f} s in all, "
             "the longest {:.1f} s, and {} of the game's own shown; {} pictures with their black layer made lighter, {} with a fade "
             "made lighter; {} black ones shown as they were, {} of the dark end of a fade not shown",
             stretches, static_cast<double>(kept_vsyncs) * VSYNC_MS / 1000.0,
             static_cast<double>(longest) * VSYNC_MS / 1000.0, naturals, uncovered, undone, released_total,
             held_back);
}

} // namespace D3D12
