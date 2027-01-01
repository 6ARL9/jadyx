// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_d3d12/d3d12_texture_cache_internal.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <utility>

#include <fmt/format.h>

#include "common/alignment.h"
#include "common/literals.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/diagnostics/full_capture.h"
#include "video_core/frame_trace.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_d3d12/d3d12_barrier_batch.h"
#include "video_core/renderer_d3d12/d3d12_checkpoint_readback.h"
#include "video_core/renderer_d3d12/d3d12_blit_image.h"
#include "video_core/renderer_d3d12/d3d12_render_corrections.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/render_targets.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/texture_cache/texture_cache.h"

namespace D3D12 {
namespace {
// Image::Transition logs the first case of each; the GPU thread alone records bindings.
bool logged_copy_into_uav{};
bool logged_copy_after_uav_work{};
bool logged_copy_left_after_uav_work{};
} // Anonymous namespace
std::optional<D3D12_RESOURCE_STATES> Image::DiagnosticState(ID3D12Resource* tracked_resource) const {
    if (!tracked_resource) return std::nullopt;
    if (tracked_resource == Handle()) return state;
    if (const size_t index = ReinterpretedIndex(tracked_resource);
        index < reinterpreted_sync.Count()) {
        return reinterpreted_states[index];
    }
    if (tracked_resource == slice_array.Get()) return slice_array_state;
    if (tracked_resource == volume.Get()) return volume_state;
    if (tracked_resource == cube.Get()) return cube_state;
    if (depth_feedback && tracked_resource == depth_feedback->Handle()) return depth_feedback->State();
    return std::nullopt;
}

void Image::DiagnosticTransition(ID3D12Resource* tracked_resource, D3D12_RESOURCE_STATES next) {
    if (!tracked_resource) throw std::runtime_error("null diagnostic resource");
    untouched = false;
    const size_t copy = ReinterpretedIndex(tracked_resource);
    auto* tracked = tracked_resource == Handle() ? &state : copy < reinterpreted_sync.Count()
        ? &reinterpreted_states[copy] : tracked_resource == slice_array.Get() ? &slice_array_state
        : tracked_resource == volume.Get() ? &volume_state
        : tracked_resource == cube.Get() ? &cube_state : nullptr;
    if (tracked) {
        if (*tracked != next) TextureDetail::TransitionBuffer(runtime->scheduler.CommandList(), tracked_resource, *tracked, next);
        *tracked = next;
    } else if (depth_feedback && tracked_resource == depth_feedback->Handle()) {
        depth_feedback->DiagnosticTransition(tracked_resource, next);
    } else {
        throw std::runtime_error("full capture resource is not tracked by image");
    }
}


using namespace TextureDetail;
using namespace Common::Literals;

bool TextureCacheRuntime::CanCheckpointImage(
    const Image& image, std::span<const VideoCommon::BufferImageCopy> copies) const {
    constexpr u64 Limit = 8ULL * 1024 * 1024;
    if (image.guest_size_bytes > Limit || image.unswizzled_size_bytes > Limit) return false;
    std::vector<Image::GcCopy> plan;
    const u64 size = image.PlanGcDownload(copies, plan);
    return size != 0 && size <= Limit && !plan.empty();
}

std::vector<u8> TextureCacheRuntime::ReadCheckpointImage(
    Image& image, std::span<const VideoCommon::BufferImageCopy> copies) {
    if (!CanCheckpointImage(image, copies)) {
        throw std::runtime_error("Pulse: texture requires an unsupported or oversized readback");
    }
    std::vector<Image::GcCopy> plan;
    const u64 size = image.PlanGcDownload(copies, plan);
    std::vector<u8> result(image.unswizzled_size_bytes);
    std::span<u8> mapped;
    auto resource = CreateMappedBuffer(device.Get(), size, D3D12_HEAP_TYPE_READBACK, mapped);
    auto charge = std::make_shared<Common::MemoryCharge>(Common::MemoryAccount::StagingReadback,
                                                       Common::AlignUp<u64>(size, 65536));
    scheduler.DeferRelease(resource, [charge] {});
    const StagingBufferRef ref{.buffer = resource.Get(), .offset = 0,
        .mapped_span = mapped, .usage = MemoryUsage::Download, .log2_level = 0,
        .index = 0, .capacity = size};
    image.RecordGcDownload(ref, plan);
    scheduler.Finish();
    ThrowIfFailed(device.Get()->GetDeviceRemovedReason(), "Pulse texture readback device");
    const D3D12_RANGE range{0, static_cast<SIZE_T>(size)};
    void* data{};
    ThrowIfFailed(resource->Map(0, &range, &data), "Map Pulse texture readback");
    SCOPE_EXIT {
        const D3D12_RANGE written{0, 0};
        resource->Unmap(0, &written);
    };
    // Copy tight rows directly into the logical image. No temporary transfer buffers or normal
    // staging-pool entries survive this operation, and no in-place compaction needs a third copy.
    const auto* source = static_cast<const u8*>(data);
    for (const auto& copy : plan) {
        if (!CopyCheckpointRows({source, static_cast<size_t>(size)}, result, copy.rows)) {
            throw std::runtime_error("Pulse: invalid texture footprint bounds");
        }
    }
    return result;
}


void SetBcArrayDecode(bool enabled) {
    decode_bc_arrays.store(enabled, std::memory_order_relaxed);
}

void SetBc3dDecode(u8 mode) {
    decode_bc_3d.store(mode, std::memory_order_relaxed);
}

void SetBcArrayAlias(u8 mode) {
    bc_array_alias.store(mode, std::memory_order_relaxed);
}

void SetBcVolumeStreaming(bool enabled) {
    stream_bc_volumes.store(enabled, std::memory_order_relaxed);
}

void SetVolumesInGpuMemory(bool enabled) {
    volumes_in_gpu_memory.store(enabled, std::memory_order_relaxed);
}

void TextureCacheRuntime::BeginGpuSection() {
    scheduler.BeginSection();
}

void TextureCacheRuntime::EndGpuSection() {
    scheduler.EndSection();
}

void SetVolumeUploadBudget(u32 mib) {
    VideoCommon::streamed_volume_budget_mib.store(std::clamp<u32>(mib, 1, 64),
                                                  std::memory_order_relaxed);
}

void SetScratchRelease(u32 seconds) {
    VideoCommon::scratch_release_seconds.store((std::min)(seconds, 600U),
                                               std::memory_order_relaxed);
}

void SetGcReloadKeep(u32 seconds) {
    VideoCommon::gc_reload_keep_frames.store((std::min)(seconds, 600U) * 60,
                                             std::memory_order_relaxed);
}

namespace {
/// Colour feedback copies one frame may make (Image::PrepareColorFeedback): 256 MiB are about
/// 1.5 ms of the Series S GPU. Past it, draws read their target in place.
std::atomic<u64> color_feedback_budget{256ULL << 20};
} // Anonymous namespace

void SetColorFeedbackBudget(u64 bytes) {
    color_feedback_budget.store(bytes, std::memory_order_relaxed);
}

void SetLargeTextureKeep(u32 seconds) {
    VideoCommon::gc_large_keep_frames.store((std::min)(seconds, 600U) * 60,
                                            std::memory_order_relaxed);
}

namespace {
std::atomic<bool> image_recycle{false};
std::atomic<bool> light_textures_on{false};

constexpr u64 RECYCLED_IMAGE_BYTES = 48ULL << 20;
constexpr u64 RECYCLED_IMAGE_MAX = 4ULL << 20;
/// Over the texture cap or short of memory: only small ones (render targets of effects, and the
/// 260x260 pieces of ground of Tears of the Kingdom, 576 KiB each and dozens a second).
constexpr u64 RECYCLED_SMALL_BYTES = 24ULL << 20;
constexpr u64 RECYCLED_SMALL_MAX = 704ULL << 10;
constexpr size_t RECYCLED_IMAGE_ENTRIES = 1024;
constexpr u64 RECYCLED_IMAGE_FRAMES = 300;

bool SameRequest(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width &&
           a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize &&
           a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality && a.Layout == b.Layout &&
           a.Flags == b.Flags;
}
} // namespace

void SetImageRecycle(bool enabled) {
    image_recycle.store(enabled, std::memory_order_relaxed);
}

void SetLightTextures(bool enabled) {
    light_textures_on.store(enabled, std::memory_order_relaxed);
}

bool TextureCacheRuntime::AllowTargets(Image& image) {
    return image.AllowTargets();
}

bool TextureCacheRuntime::KeepRecycledImage(RecycledImage&& entry) {
    const u64 total = recycle_small_only ? RECYCLED_SMALL_BYTES : RECYCLED_IMAGE_BYTES;
    const u64 largest = recycle_small_only ? RECYCLED_SMALL_MAX : RECYCLED_IMAGE_MAX;
    if (entry.bytes == 0 || entry.bytes > largest || recycled_image_bytes + entry.bytes > total ||
        recycled_images.size() >= RECYCLED_IMAGE_ENTRIES) {
        return false;
    }
    entry.tick = scheduler.CurrentTick();
    entry.frame = recycled_frame;
    recycled_image_bytes += entry.bytes;
    recycled_images.push_back(std::move(entry));
    ++image_recycle_kept;
    return true;
}

std::optional<TextureCacheRuntime::RecycledImage> TextureCacheRuntime::TakeRecycledImage(
    const D3D12_RESOURCE_DESC& desc, u32 block_bytes, u32 block_width, u32 block_height) {
    if (!image_recycle.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    for (size_t i = 0; i < recycled_images.size(); ++i) {
        RecycledImage& entry = recycled_images[i];
        if (!SameRequest(entry.desc, desc) || entry.block_bytes != block_bytes ||
            entry.block_width != block_width || entry.block_height != block_height ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        RecycledImage taken = std::move(entry);
        if (i + 1 != recycled_images.size()) {
            entry = std::move(recycled_images.back());
        }
        recycled_images.pop_back();
        recycled_image_bytes -= taken.bytes;
        ++image_recycle_hits;
        return taken;
    }
    ++image_recycle_misses;
    return std::nullopt;
}

void TextureCacheRuntime::TickRecycledImages(bool short_of_memory) {
    ++recycled_frame;
    recycle_small_only = short_of_memory;
    const bool emergency = pressure_level >= CachePressure::Emergency;
    for (size_t i = 0; i < recycled_images.size();) {
        RecycledImage& entry = recycled_images[i];
        const bool expired = recycled_frame - entry.frame >= RECYCLED_IMAGE_FRAMES;
        if (!expired && !emergency && !(short_of_memory && entry.bytes > RECYCLED_SMALL_MAX)) {
            ++i;
            continue;
        }
        recycled_image_bytes -= entry.bytes;
        texture_allocator.DeferRelease(
            {std::move(entry.resource), std::move(entry.allocation), true});
        if (i + 1 != recycled_images.size()) {
            entry = std::move(recycled_images.back());
        }
        recycled_images.pop_back();
    }
    if (recycled_frame % 1800 == 0 && image_recycle_hits + image_recycle_kept != 0) {
        LOG_INFO(Render, "D3D12: recycled textures: {} reused, {} not found, {} kept, {} waiting "
                 "({} KiB){}", image_recycle_hits, image_recycle_misses, image_recycle_kept,
                 recycled_images.size(), recycled_image_bytes / 1024,
                 recycle_small_only ? ", small ones only" : "");
        image_recycle_hits = image_recycle_misses = image_recycle_kept = 0;
    }
}

void SetVolumeSlices(bool enabled) {
    VideoCommon::volume_slices.store(enabled, std::memory_order_relaxed);
}

void SetTextureReadPaths(bool astc_scan_direct, bool read_split) {
    VideoCommon::astc_scan_direct.store(astc_scan_direct, std::memory_order_relaxed);
    VideoCommon::texture_read_split.store(read_split, std::memory_order_relaxed);
}

void SetAstcGpuDecode(bool enabled) {
    gpu_astc_decode.store(enabled, std::memory_order_relaxed);
}

void SetBcGpuDecode(bool enabled) {
    gpu_bc_decode.store(enabled, std::memory_order_relaxed);
}

void SetAstcDropTopLevel(bool enabled) {
    astc_drop_top_level.store(enabled, std::memory_order_relaxed);
}

void SetGpuUnswizzle(bool enabled) {
    gpu_unswizzle.store(enabled, std::memory_order_relaxed);
}

void SetHeapCompaction(u64 bytes_per_frame) {
    heap_compaction_budget.store(bytes_per_frame, std::memory_order_relaxed);
}

HeapCompactionStats GetHeapCompactionStats() noexcept {
    return {heap_compaction_moved.load(std::memory_order_relaxed),
            heap_compaction_bytes.load(std::memory_order_relaxed)};
}

void SetArrayOwnMemory(bool enabled) {
    array_own_memory.store(enabled, std::memory_order_relaxed);
}

void SetArrayRewrite(bool enabled) {
    if (enabled && !array_rewrite.exchange(true, std::memory_order_relaxed)) {
        array_rewrite_generation.fetch_add(1, std::memory_order_relaxed);
    }
    array_rewrite.store(enabled, std::memory_order_relaxed);
}


void SetAstcGpuFresh(bool enabled) {
    gpu_astc_fresh.store(enabled, std::memory_order_relaxed);
}

void SetTextureMemoryCap(u64 bytes) {
    texture_memory_cap.store(bytes, std::memory_order_relaxed);
}

void SetTextureMemoryLine(u64 bytes) {
    texture_memory_line.store(bytes, std::memory_order_relaxed);
}

void SetTextureYield(bool yield) {
    texture_yield.store(yield, std::memory_order_relaxed);
}

void GetTextureMemoryUse(u64& heap_bytes, u64& cap) {
    heap_bytes = texture_heap_published.load(std::memory_order_relaxed);
    cap = texture_cap_published.load(std::memory_order_relaxed);
}

void SetAstcGpuSync(bool enabled) {
    gpu_astc_sync.store(enabled, std::memory_order_relaxed);
}

void SetForceMinMaxFilter(bool enabled) {
    force_min_max_filter.store(enabled, std::memory_order_relaxed);
}

void SetSkipMinMaxFilter(bool enabled) {
    skip_min_max_filter.store(enabled, std::memory_order_relaxed);
}

void SetEmulateMinMaxFilter(bool enabled) {
    emulate_min_max_filter.store(enabled, std::memory_order_relaxed);
}

void SetAstcGpuVerify(bool enabled) {
    gpu_astc_verify.store(enabled ? 64 : 0, std::memory_order_relaxed);
}

void SetAstcBatch(bool enabled) {
    gpu_astc_batch.store(enabled, std::memory_order_relaxed);
}

void SetStencilBlitVerify(bool enabled) {
    stencil_blit_verify.store(enabled ? 8 : 0, std::memory_order_relaxed);
}

TextureCacheRuntime::TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                         StagingBufferPool& staging_,
                                         TransferBufferPool& transfer_buffers_,
                                         CpuDescriptorAllocator& views,
                                         CpuDescriptorAllocator& samplers,
                                         CpuDescriptorAllocator& rtvs,
                                         CpuDescriptorAllocator& dsvs)
    : device{device_}, scheduler{scheduler_}, staging{staging_}, view_descriptors{views},
      sampler_descriptors{samplers}, rtv_descriptors{rtvs}, dsv_descriptors{dsvs},
      texture_allocator{device_, scheduler_}, transfer_buffers{transfer_buffers_} {
    // Retired dedicated uploads too: a loading frame can leave 100+ MiB of them behind.
    transfer_buffers.SetReclaimer([this] {
        staging.ReleaseRetiredUploads();
        texture_allocator.TrimEmptyHeaps(TextureResourceAllocator::TrimMode::All);
    });
    null_rtv = rtv_descriptors.Allocate();
    D3D12_RENDER_TARGET_VIEW_DESC null_desc{
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D,
        .Texture2D = {.MipSlice = 0, .PlaneSlice = 0},
    };
    device.Get()->CreateRenderTargetView(nullptr, &null_desc, null_rtv);
    null_rtv_ms = rtv_descriptors.Allocate();
    null_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    device.Get()->CreateRenderTargetView(nullptr, &null_desc, null_rtv_ms);
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    supports_min_max_filter =
        SUCCEEDED(device.Get()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
                                                    sizeof(options))) &&
        options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2;
    const bool reported_min_max = supports_min_max_filter;
    supports_min_max_filter |= force_min_max_filter.load(std::memory_order_relaxed);
    supports_min_max_filter &= !emulate_min_max_filter.load(std::memory_order_relaxed);
    LOG_INFO(Render, "D3D12: texture cache runtime ready (min/max sampler reduction {}{})",
             supports_min_max_filter ? "yes" : "no",
             supports_min_max_filter != reported_min_max ? ", forced by boot.cfg" : "");
    ProbeDepth24Readback();
}

TextureCacheRuntime::~TextureCacheRuntime() {
    transfer_buffers.SetReclaimer({});
    scheduler.DrainForShutdown();
    for (auto& scratch : mrt_scratch) {
        if (scratch.rtv.ptr) rtv_descriptors.Free(scratch.rtv);
        scratch.rtv = {};
        scratch.image.reset();
    }
    scheduler.DrainForShutdown();
    LOG_INFO(Render, "D3D12: normalized {} mismatched MRT draws", mrt_normalizations);
    rtv_descriptors.Free(null_rtv);
    rtv_descriptors.Free(null_rtv_ms);
    LOG_INFO(Render, "D3D12: {}", texture_allocator.Report());
    LOG_INFO(Render, "D3D12: GC readbacks queued {}, ready {}, stale {}, sync {}, pending {} KiB, peak {} KiB",
             gc_queued, gc_ready, gc_stale, gc_sync, gc_pending_bytes / 1024,
             gc_peak_pending_bytes / 1024);
}

FormatInfo TextureCacheRuntime::Format(PixelFormat format) const { return NativeFormat(format); }
void TextureCacheRuntime::Finish() { scheduler.Finish(); }
void TextureCacheRuntime::TrimCheckpointTransfers(u64 keep) {
    if (transfer_buffers.PooledBytes() <= keep) return;
    transfer_buffers.Trim(true);
    scheduler.Finish(); // the trimmed buffers are released after the work recorded so far
}
bool TextureCacheRuntime::CanAccelerateImageUpload(Image& image) const noexcept {
    if (image.IsGpuUnswizzled()) {
        return blit_helper && blit_helper->CanUnswizzle();
    }
    if (image.IsGpuBcDecoded()) {
        return blit_helper && blit_helper->CanDecodeBcn();
    }
    return image.IsGpuDecoded() && blit_helper && blit_helper->CanDecodeAstc() &&
           (image.TransferFormat().copy_format == PixelFormat::A8B8G8R8_UNORM ||
            blit_helper->CanEncodeBc());
}
StagingBufferRef TextureCacheRuntime::UploadStagingBuffer(size_t size, bool deferred) {
    return staging.Request(size, MemoryUsage::Upload, deferred);
}
StagingBufferRef TextureCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging.Request(size, MemoryUsage::Download, deferred);
}
void TextureCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) { staging.FreeDeferred(ref); }
void TextureCacheRuntime::ReleaseGcReadback(StagingBufferRef& map) {
    if (!map.buffer) return;
    gc_pending_bytes -= map.capacity;
    staging.FreeDeferred(map); // Remains fence-protected even if an obsolete copy is still in flight.
    map.buffer = nullptr;
}

bool TextureCacheRuntime::PrepareGcDownload(Image& image,
                                           std::span<const BufferImageCopy> copies,
                                           StagingBufferRef& map) {
    const VideoCore::FrameTrace::ScopedSpan trace_prepare{
        VideoCore::FrameTrace::Event::TextureGcPrepare, image.gpu_addr};
    constexpr u64 PendingBudget = GC_PENDING_BUDGET;
    const bool recover_now = pressure_snapshot.app_limit != 0 &&
                             pressure_snapshot.AppFree() < GC_RECOVERY_HEADROOM;
    auto& pending = image.gc_readback;
    if (pending && (pending->modification_tick != image.modification_tick ||
                    pending->write_version != image.write_version ||
                    True(image.flags & VideoCommon::ImageFlagBits::CpuModified))) {
        pending.reset();
        ++gc_stale;
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 2, image.gpu_addr);
    }
    if (True(image.flags & VideoCommon::ImageFlagBits::CpuModified)) return false;
    if (pending) {
        if (!scheduler.IsFree(pending->tick)) {
            if (!recover_now) return false;
            VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcSyncReason, 0, image.gpu_addr);
            {
                const VideoCore::FrameTrace::ScopedSpan trace_wait{
                    VideoCore::FrameTrace::Event::TextureGcWait, image.gpu_addr};
                scheduler.Wait(pending->tick);
            }
            ++gc_sync;
            VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 3, image.gpu_addr);
        }
        if (!pending->copies.empty() && !pending->compacted) {
            const VideoCore::FrameTrace::ScopedSpan trace_compact{
                VideoCore::FrameTrace::Event::TextureGcCompact, image.gpu_addr};
            // Map again after the fence to invalidate CPU caches where needed.
            // The pool's persistent map keeps the pointer alive after this nested Unmap.
            const D3D12_RANGE read_range{pending->map.offset,
                                        pending->map.offset + pending->footprint_bytes};
            void* data{};
            ThrowIfFailed(pending->map.buffer->Map(0, &read_range, &data), "Map GC footprint readback");
            const std::span<u8> bytes{static_cast<u8*>(data) + pending->map.offset,
                                      pending->map.mapped_span.size()};
            for (const auto& copy : pending->copies) CompactGcReadback(bytes, copy.rows);
            const D3D12_RANGE written{pending->map.offset,
                                       pending->map.offset + image.unswizzled_size_bytes};
            pending->map.buffer->Unmap(0, &written);
            pending->compacted = true;
        }
        map = pending->map;
        map.mapped_span = map.mapped_span.first(image.unswizzled_size_bytes);
        ++gc_ready;
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 1, image.gpu_addr);
        return true;
    }
    const u64 size = image.unswizzled_size_bytes;
    // Large/unsupported transfers and real allocation emergencies preserve the original
    // recovery path. Bound pinned readback memory by the dedicated pool's actual power-of-two size.
    if (recover_now || size > PendingBudget || !image.CanTransfer()) {
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcSyncReason,
                                    recover_now ? 1 : size > PendingBudget ? 2 : 3, image.gpu_addr);
        {
            const VideoCore::FrameTrace::ScopedSpan trace_staging{
                VideoCore::FrameTrace::Event::TextureGcStaging, image.gpu_addr};
            map = DownloadStagingBuffer(size);
        }
        {
            const VideoCore::FrameTrace::ScopedSpan trace_copy{
                VideoCore::FrameTrace::Event::TextureGcCopy, image.gpu_addr};
            image.DownloadMemory(map, copies);
        }
        {
            const VideoCore::FrameTrace::ScopedSpan trace_wait{
                VideoCore::FrameTrace::Event::TextureGcWait, image.gpu_addr};
            Finish();
        }
        ++gc_sync;
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 3, image.gpu_addr);
        return true;
    }
    auto readback = std::make_unique<Image::GcReadback>();
    readback->footprint_bytes = image.PlanGcDownload(copies, readback->copies);
    const u64 allocation_size = std::max(size, readback->footprint_bytes);
    // A reused buffer may be larger than this estimate; the sum form cannot underflow if the
    // pending total ends a bucket above the budget.
    const u64 reserved = DedicatedStagingSize(allocation_size);
    if (gc_pending_bytes + reserved > PendingBudget) {
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 4, image.gpu_addr);
        return false;
    }
    readback->runtime = this;
    {
        const VideoCore::FrameTrace::ScopedSpan trace_staging{
            VideoCore::FrameTrace::Event::TextureGcStaging, image.gpu_addr};
        readback->map = DownloadStagingBuffer(allocation_size, true);
    }
    gc_pending_bytes += readback->map.capacity;
    gc_peak_pending_bytes = std::max(gc_peak_pending_bytes, gc_pending_bytes);
    {
        const VideoCore::FrameTrace::ScopedSpan trace_copy{
            VideoCore::FrameTrace::Event::TextureGcCopy, image.gpu_addr};
        if (readback->copies.empty()) {
            image.DownloadMemory(readback->map, copies);
        } else {
            image.RecordGcDownload(readback->map, readback->copies);
            VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcFootprint,
                                        readback->footprint_bytes, image.gpu_addr);
        }
    }
    // DownloadMemory can write back a reinterpreted view; capture the version AFTER recording.
    readback->write_version = image.write_version;
    readback->modification_tick = image.modification_tick;
    readback->tick = scheduler.CurrentTick();
    pending = std::move(readback);
    ++gc_queued;
    VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcReadback, 0, image.gpu_addr);
    return false;
}

void TextureCacheRuntime::CompleteGcDownload(Image& image) {
    image.gc_readback.reset();
}
bool TextureCacheRuntime::HasGcDownload(const Image& image) const noexcept {
    return image.gc_readback != nullptr;
}
bool TextureCacheRuntime::CanQueueGcDownload(const Image& image) const noexcept {
    const bool recover_now = pressure_snapshot.app_limit != 0 &&
                             pressure_snapshot.AppFree() < GC_RECOVERY_HEADROOM;
    return !recover_now && image.unswizzled_size_bytes <= GC_QUEUED_LARGEST && image.CanTransfer();
}
void TextureCacheRuntime::TickFrame() {
    ++gc_frame;
    staging.TickFrame();
    color_feedback_frame_bytes = 0;
    {
        static auto last_census = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (last_tick != std::chrono::steady_clock::time_point{}) {
            frame_time.Frame(static_cast<u64>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - last_tick).count()));
        }
        last_tick = now;
        if (now - last_census >= std::chrono::seconds(10)) {
            last_census = now;
            LOG_INFO(Render, "D3D12: {}", texture_allocator.Report());
            LOG_INFO(Render, "D3D12: texture memory: pressure {}, over cap {}, cap {} MiB, "
                     "app {}/{} MiB, gpu {}/{} MiB, frames {} ms apart, unused ones go after {} ms",
                     static_cast<int>(pressure_level), over_texture_cap,
                     texture_cap / 1_MiB,
                     pressure_snapshot.app_used / 1_MiB, pressure_snapshot.app_limit / 1_MiB,
                     pressure_snapshot.gpu_used / 1_MiB, pressure_snapshot.gpu_budget / 1_MiB,
                     frame_time.Microseconds() / 1000,
                     unused_frames * frame_time.Microseconds() / 1000);
            LOG_INFO(Render, "D3D12: {}", texture_allocator.Census(6));
            if (const auto& light = light_textures.GetStats(); light.created != 0) {
                LOG_INFO(Render, "D3D12: light textures: {} made, {} became targets, the ones "
                         "alive save {} MiB", light.created, light.upgraded,
                         light.saved_now / 1_MiB);
            }
        }
    }
    if (!pressure_sampled) {
        pressure_snapshot = device.QueryCacheMemoryPressure();
        pressure_level = cache_pressure.Update(pressure_snapshot);
    }
    // Emptying the pools every frame under mere pressure made a game recreate its transfer buffers
    // and texture heaps each frame: ~9 committed resources, about 8 ms of the GPU thread, to save
    // at most a few tens of MiB. Only Critical and worse release the heaps; transfer buffers go
    // only in an Emergency, Critical keeps the ones recent copies used. An allocation the system
    // refuses still reclaims everything (TransferBufferPool::ReclaimAfterOutOfMemory).
    // In an Emergency every empty heap goes at once: waiting for them to settle kept 144 MiB of
    // them while a loading screen ran out of memory.
    // Over the texture cap the heaps the GC drained are released too, after they settle, so the
    // cap bounds the heaps and not only the textures living in them.
    // The cap was sized when the guest left little memory free. Now it is only a floor: in a game
    // that leaves headroom the textures keep whatever sits above the line, and evict back down
    // to the floor as the headroom shrinks, before guest swap and the pressure levels act.
    if (const u64 floor = texture_memory_cap.load(std::memory_order_relaxed); floor != 0) {
        // Every frame: the free ranges of hundreds of heaps are only walked for the log line.
        const u64 heap_bytes = texture_allocator.HeapBytes();
        const u64 cap = TextureCapForHeadroom(
            floor, texture_memory_line.load(std::memory_order_relaxed), heap_bytes,
            pressure_snapshot);
        texture_cap = cap;
        texture_heap_published.store(heap_bytes, std::memory_order_relaxed);
        texture_cap_published.store(cap, std::memory_order_relaxed);
        // 64 MiB below the cap before leaving it, so one heap more or less does not flip it.
        const bool over = over_texture_cap ? heap_bytes + 64_MiB > cap : heap_bytes > cap;
        if (over != over_texture_cap) {
            const auto stats = texture_allocator.GetStats();
            over_texture_cap = over;
            LOG_INFO(Render, "D3D12: texture cap {}: heaps {} MiB, live {} MiB, free {} MiB "
                     "(largest {} MiB), pending {} MiB, cap {} MiB, pressure {}",
                     over ? "exceeded" : "cleared", stats.heap_bytes / 1_MiB,
                     stats.reserved_bytes / 1_MiB, stats.free_bytes / 1_MiB,
                     stats.largest_free_range / 1_MiB, stats.pending_bytes / 1_MiB, cap / 1_MiB,
                     static_cast<int>(pressure_level));
        }
    } else {
        over_texture_cap = false;
        texture_cap = 0;
    }
    const bool release_idle = pressure_level >= CachePressure::Critical || over_texture_cap ||
                              texture_yield.load(std::memory_order_relaxed);
    // Before the trim: what goes back here can empty a heap.
    TickRecycledImages(release_idle);
    texture_allocator.TrimEmptyHeaps(
        pressure_level >= CachePressure::Emergency ? TextureResourceAllocator::TrimMode::All
        : pressure_level >= CachePressure::Critical ? TextureResourceAllocator::TrimMode::Settled
        : release_idle ? TextureResourceAllocator::TrimMode::SettledKeepTargets
                       : TextureResourceAllocator::TrimMode::KeepWarm);
    if (pressure_level >= CachePressure::Critical) {
        transfer_buffers.TrimStale(pressure_level >= CachePressure::Emergency);
    } else {
        transfer_buffers.Trim(false);
    }
    if (VideoCore::FrameTrace::Active()) {
        const auto stats = texture_allocator.GetStats();
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureHeapUsage,
                                    stats.heap_bytes, stats.reserved_bytes);
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureHeapFree,
                                    stats.free_bytes, stats.largest_free_range);
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureHeapPending,
                                    stats.pending_bytes, gc_pending_bytes);
    }
    pressure_sampled = false;
}
std::optional<VideoCommon::TextureGcPolicy> TextureCacheRuntime::GetTextureGcPolicy(bool second_pass) {
    if (!second_pass) {
        unused_frames = 0;
    }
    if (!second_pass && !pressure_sampled) {
        pressure_sampled = true;
        pressure_snapshot = device.QueryCacheMemoryPressure();
        pressure_level = cache_pressure.Update(pressure_snapshot);
    }
    if (!second_pass) {
        VideoCore::FrameTrace::Mark(VideoCore::FrameTrace::Event::TextureGcBudget,
                                    pressure_snapshot.app_limit ? pressure_snapshot.AppFree() : UINT64_MAX,
                                    static_cast<u64>(pressure_level));
    }
    if (!second_pass) {
        // At half used or less: 0.3.9.62 stayed over a 512 MiB cap with 750-910 MiB of heaps for
        // 480-520 MiB live, its free space spread over heaps that each kept a few survivors.
        sparse_heaps = over_texture_cap ? texture_allocator.SparseHeaps(50) : std::vector<bool>{};
        has_sparse_heaps = std::find(sparse_heaps.begin(), sparse_heaps.end(), true) !=
                           sparse_heaps.end();
    }
    if (!pressure_snapshot.Known()) return std::nullopt;
    // Over the texture cap the clean textures nobody sampled for a while go before the app runs
    // short: they decode again from guest memory when used, and render targets are kept.
    CachePressure level = pressure_level;
    const auto for_frame_time = [this](VideoCommon::TextureGcPolicy policy) {
        if (texture_age_by_time.load(std::memory_order_relaxed)) {
            policy = PolicyForFrameTime(policy, frame_time.Microseconds());
        }
        // An Emergency, or a GPU budget that runs out, takes what it can at once.
        if (texture_evict_by_need.load(std::memory_order_relaxed) &&
            pressure_level < CachePressure::Emergency && pressure_snapshot.app_limit != 0 &&
            (pressure_snapshot.gpu_budget == 0 ||
             pressure_snapshot.gpu_used < pressure_snapshot.gpu_budget / 5 * 4)) {
            const u64 line = texture_memory_line.load(std::memory_order_relaxed);
            policy = PolicyForNeed(
                policy, pressure_snapshot.AppFree(),
                line != 0 ? line : u64{texture_pressure_mib.load(std::memory_order_relaxed)} << 20,
                frame_time.Microseconds());
        }
        unused_frames = policy.min_age;
        policy.save_age = SaveAge(texture_save_idle_s.load(std::memory_order_relaxed),
                                  frame_time.Microseconds());
        return policy;
    };
    // Yielding to the guest: below Critical the yield's shorter age applies, over the cap or not.
    if (level < CachePressure::Critical && texture_yield.load(std::memory_order_relaxed)) {
        return for_frame_time(CachePressureController::YieldPolicy());
    }
    if (level == CachePressure::Normal) {
        // Neither short of memory nor over the cap: nothing hurries.
        if (!over_texture_cap) {
            if (const u32 idle = texture_idle_s.load(std::memory_order_relaxed); idle != 0) {
                return IdleTexturePolicy(idle, frame_time.Microseconds(), pressure_snapshot,
                                         gc_frame);
            }
            return CachePressureController::Policy(level, second_pass);
        }
        level = CachePressure::Pressure;
    }
    return for_frame_time(CachePressureController::Policy(level, second_pass,
        CachePressureController::RequiresImmediateRecovery(pressure_snapshot)));
}
bool TextureCacheRuntime::InSparseHeap(const Image& image) const {
    if (!image.resource_allocation) return false;
    const size_t heap = TextureResourceAllocator::HeapOf(*image.resource_allocation);
    return heap < sparse_heaps.size() && sparse_heaps[heap];
}
u64 TextureCacheRuntime::HeapCompactionBudget() const noexcept {
    return has_sparse_heaps ? heap_compaction_budget.load(std::memory_order_relaxed) : 0;
}
bool TextureCacheRuntime::RelocateImage(Image& image) {
    return InSparseHeap(image) && image.Relocate(sparse_heaps);
}
u64 TextureCacheRuntime::GetDeviceLocalMemory() const { return device.CacheMemoryBudget(); }
u64 TextureCacheRuntime::GetDeviceMemoryUsage() const {
    return pressure_sampled ? device.CacheMemoryUsage(pressure_snapshot) : device.CacheMemoryUsage();
}

bool TextureCacheRuntime::SupportsView(DXGI_FORMAT format, D3D12_FORMAT_SUPPORT1 support1,
                                       D3D12_FORMAT_SUPPORT2 support2) const {
    if (format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{.Format = format};
    {
        std::scoped_lock lock{format_support_mutex};
        if (const auto it = format_support.find(format); it != format_support.end()) {
            support = it->second;
        } else {
            const HRESULT hr = device.Get()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                                                 &support, sizeof(support));
            if (FAILED(hr)) {
                support.Support1 = D3D12_FORMAT_SUPPORT1_NONE;
                support.Support2 = D3D12_FORMAT_SUPPORT2_NONE;
            }
            LOG_INFO(Render, "D3D12: format {} support 0x{:08x} / 0x{:08x} (hr 0x{:08x})",
                     static_cast<u32>(format), static_cast<u32>(support.Support1),
                     static_cast<u32>(support.Support2), static_cast<u32>(hr));
            format_support.emplace(format, support);
        }
    }
    const bool reported = (support.Support1 & support1) == support1 &&
                          (support.Support2 & support2) == support2;
    // What feature level 11.0 guarantees counts even when the driver does not report it: the
    // console answers "no typed UAV loads" for R8G8B8A8_UNORM, which D3D12 requires.
    const bool wants_render_target = (support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
    const bool wants_uav_store = (support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
    const D3D12_FORMAT_SUPPORT1 other1 = support1 & ~D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
    const D3D12_FORMAT_SUPPORT2 other2 = support2 & ~D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    const bool guaranteed = other1 == D3D12_FORMAT_SUPPORT1_NONE &&
                            other2 == D3D12_FORMAT_SUPPORT2_NONE &&
                            (!wants_render_target || RequiredRenderTarget(format)) &&
                            (!wants_uav_store || RequiredTypedUavStore(format));
    return reported || guaranteed;
}
namespace {
[[nodiscard]] TextureShape ShapeOf(const D3D12_RESOURCE_DESC& desc) {
    return {.format = static_cast<u32>(desc.Format),
            .dimension = static_cast<u32>(desc.Dimension),
            .width = desc.Width,
            .height = desc.Height,
            .layers = desc.DepthOrArraySize,
            .levels = desc.MipLevels};
}
} // Anonymous namespace

Image::Image(TextureCacheRuntime& runtime_, const VideoCommon::ImageInfo& info_, GPUVAddr gpu_addr_,
             VAddr cpu_addr_, bool native_blocks)
    : VideoCommon::ImageBase{info_, gpu_addr_, cpu_addr_}, runtime{&runtime_},
      format{runtime_.Format(info_.format)} {
    // Taken here: the images this one may make for itself are not the cache's.
    const bool sampled_only = std::exchange(runtime->next_image_sampled, false) &&
                              light_textures_on.load(std::memory_order_relaxed);
    // Padding a sampled BC image changes normalized coordinates, wrap boundaries and
    // every mip's virtual dimensions. Decode only these unsupported top-level extents,
    // using the existing decoded representation for BC arrays. Internal block-copy proxies
    // intentionally keep their padded physical storage and are never sampled.
    // Cache/format optimizations must preserve info.size at every sampled mip: a
    // 717x717 image is not a 720x720 image with unused texels. The latter exposes
    // block padding to wrap/linear sampling and changes LOD dimensions (358 != 360).
    // Keep this distinction covered by tools/xbox/tests/bc-npot.cpp, including the
    // aligned native path: only physical block-copy proxies may retain padded extents.
    // A device with unaligned block-compressed textures (OPTIONS8) takes these as they are: the
    // RGBA8 decode costs 8 times BC1's memory, over a gigabyte in some area loads.
    const bool unaligned_native = runtime_.device.SupportsUnalignedBlockTextures();
    const bool unaligned_bc_extent =
        !unaligned_native && (info_.size.width % 4 != 0 || info_.size.height % 4 != 0);
    // Small BC1-3 textures read the guest's palette (SetSmallBcGuestPalette).
    const bool guest_palette =
        GetSmallBcGuestPalette() && IsSmallGuestPaletteBc(info_.format, guest_size_bytes);
    // BC 3D textures (SetBc3dDecode): the volume's depth slices may be misread like the layers of
    // a BC 2D array. The GPU decoder writes 2D arrays only, so these decode on the CPU.
    const u8 bc_3d_mode = decode_bc_3d.load(std::memory_order_relaxed);
    bool bc_3d = !native_blocks && info_.type == ImageType::e3D && info_.num_samples == 1 &&
                 info_.size.depth > 1 &&
                 (bc_3d_mode == 2 ||
                  (bc_3d_mode == 1 && (info_.format == PixelFormat::BC6H_UFLOAT ||
                                       info_.format == PixelFormat::BC6H_SFLOAT)));
    if (!native_blocks && info_.type == ImageType::e3D && info_.num_samples == 1 &&
        info_.format == PixelFormat::BC6H_UFLOAT) {
        runtime_.RequestBcVolumeProbe(info_);
    }
    if (bc_3d) {
        // Decoded, a volume takes four times its blocks (Metroid Prime Remastered: 310 MiB for a
        // 640x192x496 light volume, two of them in an area the game had already filled to 4.5 of
        // the app's 5 GiB; the second failed to allocate and the game stopped). One that would
        // not leave this much free stays compressed: the Series may read it wrong, but goes on.
        static constexpr u64 DECODED_VOLUME_HEADROOM = 384ULL << 20;
        const CacheMemorySnapshot& app_memory = runtime_.pressure_snapshot;
        if (runtime_.bc_3d_reserved_at != app_memory.app_used) {
            runtime_.bc_3d_reserved_at = app_memory.app_used;
            runtime_.bc_3d_reserved = 0;
        }
        const u64 volume_bytes =
            u64{info_.size.width} * info_.size.height * info_.size.depth * 4;
        const u64 app_free = app_memory.AppFree() > runtime_.bc_3d_reserved
                                 ? app_memory.AppFree() - runtime_.bc_3d_reserved
                                 : 0;
        if (runtime_.pressure_sampled && app_memory.app_limit != 0 &&
            app_free < volume_bytes + DECODED_VOLUME_HEADROOM) {
            bc_3d = false;
            LOG_WARNING(Render, "D3D12: BC {} {}x{}x{} stays compressed: decoded it takes {} MiB "
                        "and the app has {} MiB free", info_.format, info_.size.width,
                        info_.size.height, info_.size.depth, volume_bytes >> 20, app_free >> 20);
        } else {
            runtime_.bc_3d_reserved += volume_bytes;
        }
    }
    // A BC 2D array the emulator would decode stays compressed when an integer texture of one
    // texel a block takes the same memory (SetBcArrayAlias): the copy engine writes that one and
    // the texture unit reads every layer right (the BC array probe, 6 of 6 shapes of Metroid
    // Prime Remastered). No decode, no kept blocks, an eighth of the memory for BC6H.
    const u8 array_alias_mode = bc_array_alias.load(std::memory_order_relaxed);
    D3D12_RESOURCE_DESC block_alias_desc{};
    bool alias_blocks = false;
    if (array_alias_mode != 0 && !native_blocks && info_.type == ImageType::e2D &&
        info_.num_samples == 1 && info_.resources.layers > 1 && !unaligned_bc_extent &&
        !guest_palette && info_.size.width % 4 == 0 && info_.size.height % 4 == 0 &&
        decode_bc_arrays.load(std::memory_order_relaxed) &&
        DecodedBcFormat(info_.format, info_.type).has_value()) {
        const u32 block_bytes = VideoCore::Surface::BytesPerBlock(info_.format);
        const u32 levels = static_cast<u32>(info_.resources.levels);
        // Every level whole blocks in both: the integer texture's levels halve in blocks.
        bool levels_match = levels == 1 || array_alias_mode >= 2;
        for (u32 level = 1; level < levels && levels_match; ++level) {
            levels_match =
                std::max(1U, (info_.size.width / 4) >> level) ==
                    Common::DivCeil(std::max(1U, info_.size.width >> level), 4U) &&
                std::max(1U, (info_.size.height / 4) >> level) ==
                    Common::DivCeil(std::max(1U, info_.size.height >> level), 4U);
        }
        if ((block_bytes == 8 || block_bytes == 16) && levels_match) {
            const D3D12_RESOURCE_DESC bc_desc{
                .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Alignment = 0,
                .Width = info_.size.width, .Height = info_.size.height,
                .DepthOrArraySize = static_cast<u16>(info_.resources.layers),
                .MipLevels = static_cast<u16>(levels), .Format = format.resource,
                .SampleDesc = {.Count = 1, .Quality = 0},
                .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN, .Flags = D3D12_RESOURCE_FLAG_NONE,
            };
            block_alias_desc = bc_desc;
            block_alias_desc.Width = info_.size.width / 4;
            block_alias_desc.Height = info_.size.height / 4;
            block_alias_desc.Format = block_bytes == 16 ? DXGI_FORMAT_R32G32B32A32_UINT
                                                        : DXGI_FORMAT_R32G32_UINT;
            ID3D12Device* const alias_device = runtime_.device.Get();
            const D3D12_RESOURCE_ALLOCATION_INFO bc_info =
                alias_device->GetResourceAllocationInfo(0, 1, &bc_desc);
            const D3D12_RESOURCE_ALLOCATION_INFO alias_info =
                alias_device->GetResourceAllocationInfo(0, 1, &block_alias_desc);
            alias_blocks = bc_info.SizeInBytes != UINT64_MAX &&
                           bc_info.SizeInBytes == alias_info.SizeInBytes &&
                           bc_info.Alignment == alias_info.Alignment;
        }
    }
    if (bc_3d || (!native_blocks && info_.type == ImageType::e2D && info_.num_samples == 1 &&
                  (unaligned_bc_extent || guest_palette ||
                   (decode_bc_arrays.load(std::memory_order_relaxed) &&
                    info_.resources.layers > 1 && !alias_blocks)))) {
        if (const std::optional<FormatInfo> decoded = DecodedBcFormat(info_.format, info_.type)) {
            if (!bc_3d && !unaligned_bc_extent && !guest_palette &&
                info_.resources.layers > 1) {
                runtime_.RequestBcArrayProbe(info_);
            }
            format = *decoded;
            // The compute shader writes the texels from the guest blocks on upload; the CPU
            // decode (ConvertImage on the GPU thread) took up to hundreds of ms on area loads.
            const BlitImageHelper* const helper = runtime->blit_helper;
            gpu_bc_decoded = !bc_3d && gpu_bc_decode.load(std::memory_order_relaxed) &&
                             helper && helper->CanDecodeBcn() &&
                             CanDecodeBcnOnGpu(info_.format);
            static std::atomic<u32> gpu_images{};
            static std::atomic<u32> cpu_images{};
            const u32 count = (gpu_bc_decoded ? gpu_images : cpu_images)
                                  .fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 4 || count % 64 == 0) {
                LOG_INFO(Render, "D3D12: decoded BC {} {}x{}x{} ({} layers) on the {}: {} on the "
                         "GPU, {} on the CPU", info_.format, info_.size.width, info_.size.height,
                         info_.size.depth, info_.resources.layers, gpu_bc_decoded ? "GPU" : "CPU",
                         gpu_images.load(std::memory_order_relaxed),
                         cpu_images.load(std::memory_order_relaxed));
            }
        }
    }
    if (VideoCore::Surface::IsPixelFormatASTC(info_.format)) {
        // Per image: arrays may stay RGBA8 when the rest is recompressed (see
        // VideoCommon::AstcArrayMode).
        format = AstcFormatFor(info_);
        // How much the opaque images re-encoded as BC1 and the alpha masks as BC4 save
        // (VideoCommon::SetOpaqueAstcToBc1).
        static std::atomic<u32> astc_images{};
        static std::atomic<u32> bc1_images{};
        static std::atomic<u32> bc4_images{};
        static std::atomic<u64> half_saved_bytes{};
        if ((format.copy_format == PixelFormat::BC1_RGBA_UNORM && info_.astc_opaque) ||
            format.copy_format == PixelFormat::BC4_UNORM) {
            (format.copy_format == PixelFormat::BC4_UNORM ? bc4_images : bc1_images)
                .fetch_add(1, std::memory_order_relaxed);
            half_saved_bytes.fetch_add(converted_size_bytes, std::memory_order_relaxed);
        }
        if (const u32 count = astc_images.fetch_add(1, std::memory_order_relaxed) + 1;
            count <= 4 || count % 64 == 0) {
            LOG_INFO(Render,
                     "D3D12: {} ASTC images, {} without alpha as BC1, {} alpha masks as BC4 "
                     "({} MiB saved)",
                     count, bc1_images.load(std::memory_order_relaxed),
                     bc4_images.load(std::memory_order_relaxed),
                     half_saved_bytes.load(std::memory_order_relaxed) >> 20);
        }
        // GPU mode decodes RGBA8 images straight into the image. BC1 and BC3 ones, arrays
        // included, go through the bounded scratch texture and the GPU BC encoder, one layer at a
        // time.
        const BlitImageHelper* const helper = runtime->blit_helper;
        gpu_decoded = gpu_astc_decode.load(std::memory_order_relaxed) && helper &&
                      helper->CanDecodeAstc() &&
                      info_.type == ImageType::e2D && info_.size.depth == 1 &&
                      info_.num_samples == 1 &&
                      (format.copy_format == PixelFormat::A8B8G8R8_UNORM ||
                       ((format.copy_format == PixelFormat::BC3_UNORM ||
                         format.copy_format == PixelFormat::BC1_RGBA_UNORM ||
                         format.copy_format == PixelFormat::BC4_UNORM) &&
                        helper->CanEncodeBc()));
    }
    if (format.converted) {
        flags |= VideoCommon::ImageFlagBits::Converted | VideoCommon::ImageFlagBits::CostlyLoad;
        // Games stream these volumes again on area loads (Metroid Prime Remastered: two
        // 512x256x368 BC6H light volumes, most of a second to decode even on four cores). On the
        // texture decoder thread the frame goes on with the previous contents instead of freezing.
        if (bc_3d) {
            flags |= VideoCommon::ImageFlagBits::AsynchronousDecode;
        }
    } else if (stream_bc_volumes.load(std::memory_order_relaxed) &&
               info_.type == ImageType::e3D && info_.num_samples == 1 &&
               info_.resources.levels == 1 && info_.resources.layers == 1 &&
               info_.size.depth > 1 && VideoCore::Surface::IsPixelFormatBCn(info_.format) &&
               unswizzled_size_bytes >= (16ULL << 20)) {
        // A large BC volume kept compressed: Metroid Prime Remastered rewrites its 29-58 MiB
        // light volumes piece by piece on area loads, and each write re-uploaded them whole, up
        // to 18 times (1 GiB) a frame for five frames (0.4.4.6). Read and unswizzled on the
        // texture decoder thread instead, uploaded a few slices a frame; a write while one runs
        // waits for it, and bytes that hash as the last upload's upload nothing.
        flags |= VideoCommon::ImageFlagBits::AsynchronousDecode;
    }
    // Big block-linear color uploads: the CPU copies the guest bytes as they are and a compute
    // shader unswizzles them. Only where the host keeps the guest's texel blocks unchanged.
    const BlitImageHelper* const unswizzler = runtime->blit_helper;
    gpu_unswizzled =
        !native_blocks && !format.converted && !gpu_decoded && !alias_blocks &&
        gpu_unswizzle.load(std::memory_order_relaxed) && unswizzler &&
        unswizzler->CanUnswizzle() && info_.type == ImageType::e2D && info_.num_samples == 1 &&
        guest_size_bytes >= GPU_UNSWIZZLE_MIN_BYTES &&
        VideoCore::Surface::GetFormatType(info_.format) == SurfaceType::ColorTexture &&
        VideoCore::Surface::BytesPerBlock(format.copy_format) ==
            VideoCore::Surface::BytesPerBlock(info_.format) &&
        VideoCore::Surface::DefaultBlockWidth(format.copy_format) ==
            VideoCore::Surface::DefaultBlockWidth(info_.format) &&
        VideoCore::Surface::DefaultBlockHeight(format.copy_format) ==
            VideoCore::Surface::DefaultBlockHeight(info_.format);
    if (gpu_decoded || gpu_bc_decoded || gpu_unswizzled) {
        flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
    }
    const auto type = VideoCore::Surface::GetFormatType(info_.format);
    const bool is_color = type == SurfaceType::ColorTexture;
    const bool is_msaa = info_.num_samples > 1;
    D3D12_RESOURCE_FLAGS resource_flags{};
    if (is_color && info_.type != ImageType::e1D &&
        runtime->SupportsView(format.view, D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        resource_flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    // Depth-stencil resources may only be 1D/2D.
    if (!is_color && info_.type != ImageType::e3D) {
        resource_flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }
    // Multisampled resources cannot have UAVs.
    // The ASTC and BCn decoders write through UNORM or SNORM UAVs, sRGB images included.
    const bool decoder_writes_image =
        (gpu_decoded && format.copy_format == PixelFormat::A8B8G8R8_UNORM) || gpu_bc_decoded;
    if (is_color && !is_msaa &&
        (decoder_writes_image || runtime->SupportsView(format.view, D3D12_FORMAT_SUPPORT1_NONE,
                                              D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))) {
        resource_flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    // SetAstcDropTopLevel: big sampled ASTC textures with their own smaller levels, whose
    // level 1 is still whole blocks.
    static constexpr u32 DROP_TOP_LEVEL_MIN_SIZE = 1024;
    if (VideoCore::Surface::IsPixelFormatASTC(info_.format) &&
        astc_drop_top_level.load(std::memory_order_relaxed) && info_.type == ImageType::e2D &&
        info_.num_samples == 1 && info_.resources.levels >= 2 &&
        std::max(info_.size.width, info_.size.height) >= DROP_TOP_LEVEL_MIN_SIZE &&
        (info_.size.width >> 1) % 4 == 0 && (info_.size.height >> 1) % 4 == 0) {
        level_bias = 1;
        static std::atomic<u32> dropped_images{};
        static std::atomic<u64> dropped_bytes{};
        const u64 top_bytes = converted_size_bytes -
                              converted_size_bytes / 4; // ~3/4 of a mip chain is its top
        const u32 count = dropped_images.fetch_add(1, std::memory_order_relaxed) + 1;
        const u64 bytes = dropped_bytes.fetch_add(top_bytes, std::memory_order_relaxed) + top_bytes;
        if (count <= 4 || count % 64 == 0) {
            LOG_INFO(Render, "D3D12: {} ASTC images without their top level ({} MiB saved)",
                     count, bytes >> 20);
        }
    }
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info_.num_samples);
    u64 width = std::max<u64>(1, (info_.size.width >> level_bias) >> samples_x);
    u32 height = std::max(1U, (info_.size.height >> level_bias) >> samples_y);
    // D3D12 requires block-compressed top levels to be whole blocks unless the device supports
    // unaligned ones; the guest's may not be. Converted formats keep the padding their encoders
    // write.
    const u32 block_w = VideoCore::Surface::DefaultBlockWidth(format.copy_format);
    const u32 block_h = VideoCore::Surface::DefaultBlockHeight(format.copy_format);
    if ((block_w > 1 || block_h > 1) && (native_blocks || format.converted || !unaligned_native)) {
        width = Common::AlignUp(width, block_w);
        height = Common::AlignUp(height, block_h);
    }
    D3D12_RESOURCE_DESC desc{
        .Dimension = Dimension(info_.type), .Alignment = 0, .Width = width, .Height = height,
        .DepthOrArraySize = static_cast<u16>(info_.type == ImageType::e3D ? info_.size.depth
                                                                          : info_.resources.layers),
        .MipLevels = static_cast<u16>(info_.resources.levels - static_cast<s32>(level_bias)),
        .Format = format.resource,
        .SampleDesc = {.Count = info_.num_samples, .Quality = 0},
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN, .Flags = resource_flags,
    };
    runtime->multisampled_seen |= is_color && is_msaa;
    if (sampled_only && is_color && !is_msaa && !runtime->multisampled_seen &&
        resource_flags != D3D12_RESOURCE_FLAG_NONE && !format.converted && !native_blocks &&
        !alias_blocks && !decoder_writes_image && info_.type != ImageType::e1D) {
        const HeapPacking::TexelBlock texel_block{
            .bytes = VideoCore::Surface::BytesPerBlock(format.copy_format),
            .width = block_w,
            .height = block_h};
        D3D12_RESOURCE_DESC light = desc;
        light.Flags = D3D12_RESOURCE_FLAG_NONE;
        const TextureShape shape = ShapeOf(desc);
        light_saving = runtime->light_textures.Saving(shape, [&] {
            const auto& allocator = runtime->texture_allocator;
            return std::pair{allocator.PlacedSize(desc, texel_block),
                             allocator.PlacedSize(light, texel_block)};
        });
        if (light_saving != 0) {
            missing_flags = resource_flags;
            desc = light;
            runtime->light_textures.Created(shape, light_saving);
        }
    }
    {
        VideoCore::Perf::ScopedTimer timer{VideoCore::Perf::Counter::ResourceCreateUs,
                                           VideoCore::Perf::Counter::ResourcesCreated};
        VideoCore::Perf::ScopedTimer image_timer{VideoCore::Perf::Counter::ImageCreateUs,
                                                 VideoCore::Perf::Counter::ImagesCreated};
        const VideoCore::Perf::ScopedFaults image_faults{
            VideoCore::Perf::Counter::ResourceCreateFaults};
        // Plain sampled textures may sit where the CPU writes them (SetCpuTextureWrites). Not a
        // BC array kept compressed: WriteToSubresource lays out its layers right but takes up
        // to 850 ms for 30 MiB of them (Metroid Prime Remastered's light maps, 0.4.4.5), where
        // the copy through its block alias takes the copy engine's time. A 3D texture only with
        // volumes_in_gpu_memory off (the default): sized to fit, its heap is made without waste.
        const bool plain = resource_flags == D3D12_RESOURCE_FLAG_NONE && !is_msaa &&
                           !gpu_decoded && !gpu_bc_decoded && !alias_blocks &&
                           !(info_.type == ImageType::e3D &&
                             volumes_in_gpu_memory.load(std::memory_order_relaxed));
        const auto create_begin = std::chrono::steady_clock::now();
        const u32 block_bytes = VideoCore::Surface::BytesPerBlock(format.copy_format);
        TextureResourceAllocator::Resource allocated;
        bool recycled_texture = false;
        if (!alias_blocks) {
            recyclable = true;
            recycle_desc = desc;
            recycle_block_bytes = block_bytes;
            recycle_block_width = block_w;
            recycle_block_height = block_h;
            if (auto recycled =
                    runtime->TakeRecycledImage(desc, block_bytes, block_w, block_h)) {
                // The GPU is done with it, in the state its last image left it.
                allocated.resource = std::move(recycled->resource);
                allocated.allocation = std::move(recycled->allocation);
                allocated.placed = true;
                state = recycled->state;
                untouched = false;
                recycled_texture = true;
            }
        }
        if (!recycled_texture) {
            allocated = runtime->texture_allocator.Create(
                desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                {.bytes = block_bytes, .width = block_w, .height = block_h}, plain);
        }
        // The hitch report counts creation time, not what was created (heaps included).
        if (const auto create_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - create_begin).count();
            create_ms >= 50) {
            LOG_WARNING(Render, "D3D12: slow resource creation: {} ms for a texture {} {}x{}x{} "
                        "levels {} layers {} ({}, {}{})", create_ms, info_.format,
                        info_.size.width, info_.size.height, info_.size.depth,
                        info_.resources.levels, info_.resources.layers,
                        allocated.placed ? "placed" : "committed",
                        allocated.cpu_writable ? "CPU-writable" : "GPU-only",
                        plain ? ", plain" : "");
        }
        cpu_writable = allocated.cpu_writable;
        resource = std::move(allocated.resource);
        resource_allocation = std::move(allocated.allocation);
        // A recycled texture kept its memory to itself: nothing else was placed over it.
        needs_placed_init = allocated.placed && !recycled_texture &&
                            (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                               D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
        if (alias_blocks && resource) {
            CreateBlockAlias(block_alias_desc);
        }
        if (!resource) {
            // Name the image: an invalid desc (size UINT64_MAX) fails without any other log line.
            const D3D12_RESOURCE_ALLOCATION_INFO allocation_info =
                runtime->device.Get()->GetResourceAllocationInfo(0, 1, &desc);
            throw std::runtime_error(fmt::format(
                "D3D12: texture allocator returned no resource for image {} (format {} dim {} "
                "{}x{}x{} levels {} samples {} flags 0x{:x}; allocation size 0x{:x} align 0x{:x})",
                info_.format, static_cast<u32>(desc.Format), static_cast<u32>(desc.Dimension),
                desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels,
                desc.SampleDesc.Count, static_cast<u32>(desc.Flags), allocation_info.SizeInBytes,
                allocation_info.Alignment));
        }
    }
    CheckRemovedAfter(runtime->device.Get(), [&] {
        return fmt::format("creating image {} ({} dim {} {}x{}x{} levels {} samples {} flags 0x{:x})",
                           info_.format, static_cast<u32>(desc.Format),
                           static_cast<u32>(desc.Dimension), desc.Width, desc.Height,
                           desc.DepthOrArraySize, desc.MipLevels, desc.SampleDesc.Count,
                           static_cast<u32>(desc.Flags));
    });
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    runtime->device.Get()->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr,
                                                 nullptr);
    footprint_format = footprint.Footprint.Format;
}

Image::Image(const VideoCommon::NullImageParams& params) : VideoCommon::ImageBase{params} {}

Image::GcReadback::~GcReadback() {
    if (runtime) runtime->ReleaseGcReadback(map);
}

Image::Image(Image&&) noexcept = default;

Image::~Image() {
    ReleaseResources();
}

void Image::ReleaseResources() {
    if (runtime && block_alias) {
        runtime->scheduler.DeferRelease(std::move(block_alias));
    }
    if (runtime && resource) {
        if (light_saving != 0) {
            runtime->light_textures.Released(std::exchange(light_saving, 0));
        }
        bool kept = false;
        if (recyclable && resource_allocation && !cpu_writable && !block_alias &&
            image_recycle.load(std::memory_order_relaxed)) {
            const u64 bytes = TextureResourceAllocator::SizeOf(*resource_allocation);
            kept = runtime->KeepRecycledImage({.desc = recycle_desc,
                                               .block_bytes = recycle_block_bytes,
                                               .block_width = recycle_block_width,
                                               .block_height = recycle_block_height,
                                               .resource = resource,
                                               .allocation = resource_allocation,
                                               .state = state,
                                               .bytes = bytes});
        }
        if (kept) {
            resource.Reset();
            resource_allocation.reset();
        } else {
            runtime->texture_allocator.DeferRelease({std::move(resource),
                                                     std::move(resource_allocation),
                                                     resource_allocation != nullptr});
        }
    }
    // The placed resources hold it until their deferred release.
    block_alias_heap.Reset();
    if (runtime && slice_array) {
        runtime->scheduler.DeferRelease(std::move(slice_array));
    }
    if (runtime && volume) {
        runtime->scheduler.DeferRelease(std::move(volume));
    }
    if (runtime && cube) {
        runtime->scheduler.DeferRelease(std::move(cube));
    }
    for (size_t index = 0; index < reinterpreted_sync.Count(); ++index) {
        if (runtime && reinterpreted[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted[index]));
        }
        if (runtime && reinterpreted_snapshots[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted_snapshots[index]));
        }
    }
    reinterpreted_sync = {};
    guest_blocks.reset();
    depth_feedback.reset();
}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        gc_readback.reset();
        ReleaseResources();
        static_cast<VideoCommon::ImageBase&>(*this) = std::move(other);
        allocation_tick = other.allocation_tick;
        runtime = other.runtime;
        gc_readback = std::move(other.gc_readback);
        resource = std::move(other.resource);
        resource_allocation = std::move(other.resource_allocation);
        block_alias = std::move(other.block_alias);
        block_alias_heap = std::move(other.block_alias_heap);
        block_alias_format = other.block_alias_format;
        format = other.format;
        gpu_decoded = other.gpu_decoded;
        gpu_bc_decoded = other.gpu_bc_decoded;
        gpu_unswizzled = other.gpu_unswizzled;
        cpu_writable = other.cpu_writable;
        untouched = other.untouched;
        level_bias = other.level_bias;
        footprint_format = other.footprint_format;
        state = other.state;
        needs_placed_init = other.needs_placed_init;
        missing_flags = other.missing_flags;
        light_saving = other.light_saving;
        recyclable = other.recyclable;
        recycle_desc = other.recycle_desc;
        recycle_block_bytes = other.recycle_block_bytes;
        recycle_block_width = other.recycle_block_width;
        recycle_block_height = other.recycle_block_height;
        write_version = other.write_version;
        uav_work = other.uav_work;
        left_uav_in_work = other.left_uav_in_work;
        guest_blocks = std::move(other.guest_blocks);
        guest_blocks_coverage = std::move(other.guest_blocks_coverage);
        guest_blocks_version = other.guest_blocks_version;
        guest_blocks_upload_pending = other.guest_blocks_upload_pending;
        depth_feedback = std::move(other.depth_feedback);
        depth_feedback_failed = other.depth_feedback_failed;
        depth_feedback_stale = other.depth_feedback_stale;
        color_feedback_barrier = other.color_feedback_barrier;
        color_feedback_reader = other.color_feedback_reader;
        color_feedback_levels = other.color_feedback_levels;
        slice_array = std::move(other.slice_array);
        slice_array_state = other.slice_array_state;
        slice_array_version = other.slice_array_version;
        volume = std::move(other.volume);
        volume_state = other.volume_state;
        volume_version = other.volume_version;
        volume_level_bias = other.volume_level_bias;
        volume_unsupported = other.volume_unsupported;
        cube = std::move(other.cube);
        cube_state = other.cube_state;
        cube_version = other.cube_version;
        reinterpreted = std::move(other.reinterpreted);
        reinterpreted_families = other.reinterpreted_families;
        reinterpreted_states = other.reinterpreted_states;
        reinterpreted_snapshots = std::move(other.reinterpreted_snapshots);
        reinterpreted_sync = std::exchange(other.reinterpreted_sync, {});
        reinterpreted_refused = other.reinterpreted_refused;
    }
    return *this;
}

Image::SnapshotCopy Image::PrepareColorSnapshot(ID3D12Resource* reinterpreted_copy,
                                                s32 first_level, s32 num_levels) {
    if (!reinterpreted_copy) {
        const s32 begin = std::clamp(first_level, 0, 63);
        const s32 end = std::clamp(first_level + std::max(num_levels, 1), begin + 1, 64);
        const u64 below_end = end >= 64 ? ~u64{} : (u64{1} << end) - 1;
        const u64 wanted = below_end & ~((u64{1} << begin) - 1);
        const u64 stale_before = depth_feedback_stale;
        SnapshotCopy copy;
        if (!RefreshSnapshot(wanted, &copy)) {
            return SnapshotCopy::Failed;
        }
        if (copy != SnapshotCopy::Reused) {
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 24) {
                LOG_INFO(Render,
                         "D3D12: color snapshot {} {}x{}x{}, {} levels, {} layers, {} samples; "
                         "view levels {}+{}; stale {:#x}; {}",
                         info.format, info.size.width, info.size.height, info.size.depth,
                         info.resources.levels, info.resources.layers, info.num_samples,
                         first_level, num_levels, stale_before,
                         copy == SnapshotCopy::Full ? "full copy" : "level copy");
            }
        }
        // Back to the target state without outdating the snapshot: nothing wrote the image.
        TransitionTarget(-1, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        return copy;
    }
    // The view's SRV is in the reinterpreted copy's family, which a copy of the image (in the
    // image's own) does not take: the snapshot is of the copy instead.
    const size_t index = ReinterpretedIndex(reinterpreted_copy);
    if (!runtime || index == reinterpreted_sync.Count()) {
        return SnapshotCopy::Failed;
    }
    constexpr D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto* const commands = runtime->scheduler.CommandList();
    ComPtr<ID3D12Resource>& snapshot = reinterpreted_snapshots[index];
    if (snapshot) {
        TransitionBuffer(commands, snapshot.Get(), READ, D3D12_RESOURCE_STATE_COPY_DEST);
    } else {
        D3D12_RESOURCE_DESC desc = reinterpreted_copy->GetDesc();
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(runtime->device.Get()->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&snapshot)))) {
            snapshot.Reset();
            return SnapshotCopy::Failed;
        }
    }
    RefreshReinterpreted(index);
    TransitionReinterpreted(index, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyResource(snapshot.Get(), reinterpreted_copy);
    TransitionBuffer(commands, snapshot.Get(), D3D12_RESOURCE_STATE_COPY_DEST, READ);
    Transition(D3D12_RESOURCE_STATE_RENDER_TARGET);
    return SnapshotCopy::Full;
}

Image* Image::RefreshSnapshot(u64 wanted, SnapshotCopy* copy) {
    *copy = SnapshotCopy::Failed;
    if (depth_feedback_failed || !runtime || !resource) {
        return nullptr;
    }
    if (!depth_feedback) {
        depth_feedback = std::make_unique<Image>(*runtime, info, 0, 0);
        if (!depth_feedback->Handle()) {
            depth_feedback.reset();
            depth_feedback_failed = true;
            return nullptr;
        }
        // A new allocation holds nothing of the image yet.
        depth_feedback_stale = ~u64{};
    }
    if (ReinterpretedAhead() || needs_placed_init) {
        // The transition to COPY_SOURCE rewrites the whole image before the copy.
        depth_feedback_stale = ~u64{};
    }
    // The direct queue orders earlier draws, this copy and the next draw; no CPU fence is needed.
    const s32 levels = info.resources.levels;
    const u64 all_levels = levels >= 64 ? ~u64{} : (u64{1} << levels) - 1;
    const u64 stale = depth_feedback_stale & wanted & all_levels;
    if (stale == 0) {
        *copy = SnapshotCopy::Reused;
        return depth_feedback.get();
    }
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    depth_feedback->Transition(D3D12_RESOURCE_STATE_COPY_DEST);
    auto* const commands = runtime->scheduler.CommandList();
    if (stale == all_levels || info.num_samples > 1) {
        // CopyResource preserves every mip, layer and both depth/stencil planes, including MSAA,
        // whose levels copy only as a whole resource.
        commands->CopyResource(depth_feedback->Handle(), Handle());
        depth_feedback_stale = 0;
        *copy = SnapshotCopy::Full;
    } else {
        // A pyramid rendered level by level: only the wanted levels drawn since the last
        // snapshot, each copied whole as depth-stencil subresources must be.
        const s32 layers = info.type == ImageType::e3D ? 1 : info.resources.layers;
        const u32 planes = IsDepthStencilPlanar() ? 2 : 1;
        for (s32 level = 0; level < levels; ++level) {
            if (((stale >> level) & 1) == 0) {
                continue;
            }
            for (s32 layer = 0; layer < layers; ++layer) {
                for (u32 plane = 0; plane < planes; ++plane) {
                    const u32 subresource = Subresource(level, layer, plane);
                    const D3D12_TEXTURE_COPY_LOCATION source{
                        .pResource = Handle(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                        .SubresourceIndex = subresource};
                    const D3D12_TEXTURE_COPY_LOCATION target{
                        .pResource = depth_feedback->Handle(),
                        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                        .SubresourceIndex = subresource};
                    commands->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
                }
            }
        }
        depth_feedback_stale &= ~stale;
        *copy = SnapshotCopy::Partial;
    }
    depth_feedback->Transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return depth_feedback.get();
}

bool Image::PrepareColorFeedback(s32 first_level, s32 num_levels, u64 reader) {
    const s32 begin = std::clamp(first_level, 0, 63);
    const s32 end = std::clamp(first_level + std::max(num_levels, 1), begin + 1, 64);
    const u64 below_end = end >= 64 ? ~u64{} : (u64{1} << end) - 1;
    const u64 wanted = below_end & ~((u64{1} << begin) - 1);
    const u64 barrier = runtime ? runtime->guest_texture_barriers : 0;
    // ~0 stale: something other than a draw wrote the image (a copy, a clear, an upload), which
    // the guest orders by itself.
    const bool same_reader = depth_feedback && color_feedback_barrier == barrier &&
                             color_feedback_reader == reader && depth_feedback_stale != ~u64{} &&
                             !ReinterpretedAhead() && !needs_placed_init;
    if (same_reader && (color_feedback_levels & wanted) == wanted) {
        TransitionTarget(-1, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        ++runtime->color_feedback_stats.reuses;
        return true;
    }
    if (runtime && 
                       runtime->color_feedback_frame_bytes >=
                           color_feedback_budget.load(std::memory_order_relaxed)) {
        ++runtime->color_feedback_stats.over_budget;
        return false;
    }
    const SnapshotCopy copy = PrepareColorSnapshot(nullptr, first_level, num_levels);
    if (copy == SnapshotCopy::Failed) {
        return false;
    }
    if (copy != SnapshotCopy::Reused) {
        // A partial copy is one level of a pyramid: at most a quarter of the whole.
        const u64 bytes = copy == SnapshotCopy::Full ? guest_size_bytes : guest_size_bytes / 4;
        ++runtime->color_feedback_stats.copies;
        runtime->color_feedback_stats.bytes += bytes;
        runtime->color_feedback_frame_bytes += bytes;
    }
    color_feedback_levels = same_reader ? color_feedback_levels | wanted : wanted;
    color_feedback_barrier = barrier;
    color_feedback_reader = reader;
    return true;
}

Image* Image::TakeSnapshot() {
    SnapshotCopy copy;
    return RefreshSnapshot(~u64{}, &copy);
}

Image* Image::PrepareDepthFeedback() {
    const bool allocated = depth_feedback != nullptr;
    SnapshotCopy copy;
    Image* const snapshot = RefreshSnapshot(~u64{}, &copy);
    if (!snapshot) {
        return nullptr;
    }
    if (!allocated) {
        LOG_INFO(Render, "D3D12: depth feedback snapshot allocated ({} {}x{}, {} samples)",
                 info.format, info.size.width, info.size.height, info.num_samples);
    }
    if (copy == SnapshotCopy::Reused) {
        return snapshot;
    }
    TransitionTarget(-1, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr);
    ++runtime->depth_feedback_copies;
    VideoCore::Perf::Add(VideoCore::Perf::Counter::DepthFeedbackCopies, 1);
    return snapshot;
}

void Image::TransitionTarget(s32 level, D3D12_RESOURCE_STATES next, BarrierBatch* batch) {
    const u64 stale = depth_feedback_stale;
    // Writing back the reinterpreted copy or initializing a placed resource rewrites every level.
    const bool rewrites = ReinterpretedAhead() || needs_placed_init;
    Transition(next, batch);
    if (rewrites) {
        return;
    }
    constexpr D3D12_RESOURCE_STATES TARGET_WRITES =
        D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE;
    if ((next & TARGET_WRITES) == 0 || level == -1) {
        // level -1: the caller only returns the image to its target state after a snapshot;
        // the draw's own transition marks the level it writes.
        depth_feedback_stale = stale;
    } else if (level >= 0 && level < 64) {
        depth_feedback_stale = stale | (u64{1} << level);
    }
}

void Image::TransitionDepthTarget(s32 level, D3D12_RESOURCE_STATES next, BarrierBatch* batch) {
    TransitionTarget(level, next, batch);
}

void Image::TransitionColorTarget(s32 level, BarrierBatch* batch) {
    TransitionTarget(level, D3D12_RESOURCE_STATE_RENDER_TARGET, batch);
}

u32 Image::Subresource(s32 level, s32 layer, u32 plane) const noexcept {
    // Callers skip the levels a level bias leaves out; clamp in case one does not.
    const u32 levels = static_cast<u32>(info.resources.levels) - level_bias;
    const u32 layers = info.type == ImageType::e3D ? 1U : static_cast<u32>(info.resources.layers);
    const u32 resource_level =
        static_cast<u32>(std::max<s32>(0, level - static_cast<s32>(level_bias)));
    return resource_level + static_cast<u32>(layer) * levels + plane * levels * layers;
}

void Image::Transition(D3D12_RESOURCE_STATES next, BarrierBatch* batch) {
    if (!resource) return;
    untouched = false;
    constexpr D3D12_RESOURCE_STATES WRITE_STATES =
        D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
        D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
        D3D12_RESOURCE_STATE_RESOLVE_DEST;
    const bool ahead = ReinterpretedAhead();
    if ((next & WRITE_STATES) != 0 || ahead || needs_placed_init) {
        // Any write but a target's (TransitionTarget) outdates the whole snapshot.
        depth_feedback_stale = ~u64{};
    }
    if (ahead || needs_placed_init) {
        // Both record commands on the image: its pending barriers must come first.
        if (batch) {
            batch->Flush();
        }
        if (ahead) {
            WriteBackReinterpreted();
        }
        if (needs_placed_init) {
            InitializePlacedResource();
        }
    }
    const u64 work = runtime->scheduler.Work();
    if (work != 0 && uav_work == work && state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
        (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
         ((next & WRITE_STATES) == 0 && next != D3D12_RESOURCE_STATE_COPY_SOURCE))) {
        // Another binding of this draw or dispatch writes it: it stays a UAV (Scheduler::BeginWork),
        // and its UAV barrier is in. AMD hardware, the Series included, samples it there too.
        return;
    }
    if (work != 0 && uav_work == work &&
        (state == D3D12_RESOURCE_STATE_COPY_SOURCE || state == D3D12_RESOURCE_STATE_COPY_DEST) &&
        (next & WRITE_STATES) == 0 && next != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        // The images' side of Buffer::Transition's upload between bindings: a copy or upload
        // between this work's bindings took the image it writes out of UAV, and a later read
        // binding would leave it in a read state. The next reader in that state then got no
        // barrier and sampled it while the work still wrote it. Keep it a UAV; do not drop this
        // when optimizing transitions. It costs one transition only in this case.
        if (!logged_copy_into_uav) {
            const D3D12_RESOURCE_DESC desc = resource->GetDesc();
            LOG_INFO(Render, "D3D12: an image a work writes took a copy between its bindings "
                             "({} {}x{}x{})",
                     info.format, desc.Width, desc.Height, desc.DepthOrArraySize);
            logged_copy_into_uav = true;
        }
        next = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && work != 0) {
        uav_work = work;
    }
    BarrierBatch local{runtime->scheduler};
    BarrierBatch& barriers = batch ? *batch : local;
    // A work wrote it as a UAV but left it in a copy state (its last binding was a copy). The
    // copy's transition ran before the work, so the next use in that same state needs its own
    // wait for the work's writes.
    const bool unordered_write = left_uav_in_work != 0 && left_uav_in_work != work;
    if (unordered_write) {
        left_uav_in_work = 0;
    }
    if (state == next) {
        // Writes in one state are unordered without a barrier (see Buffer::Transition).
        if (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            ++write_version;
            barriers.Uav(resource.Get());
        } else if (unordered_write) {
            if (!logged_copy_after_uav_work) {
                LOG_INFO(Render, "D3D12: an image a work wrote was used again in its copy state");
                logged_copy_after_uav_work = true;
            }
            if (next == D3D12_RESOURCE_STATE_COPY_DEST) {
                ++write_version;
            }
            barriers.Transition(resource.Get(), next, D3D12_RESOURCE_STATE_COMMON);
            barriers.Transition(resource.Get(), D3D12_RESOURCE_STATE_COMMON, next);
        } else if (next == D3D12_RESOURCE_STATE_COPY_DEST) {
            ++write_version;
            barriers.Transition(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_COMMON);
            barriers.Transition(resource.Get(), D3D12_RESOURCE_STATE_COMMON,
                                D3D12_RESOURCE_STATE_COPY_DEST);
        }
    } else {
        if ((next & WRITE_STATES) != 0) {
            ++write_version;
        }
        if (unordered_write) {
            // The transition out of the copy state waits for the copy, not for the work's UAV
            // writes after it: a texture read in the next draw sampled the image half written.
            if (!logged_copy_left_after_uav_work) {
                LOG_INFO(Render, "D3D12: an image a work wrote left its copy state for another");
                logged_copy_left_after_uav_work = true;
            }
            barriers.Uav(resource.Get());
        }
        barriers.Transition(resource.Get(), state, next);
        state = next;
    }
    if (work != 0 && uav_work == work && next != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        left_uav_in_work = work;
    }
    if (!batch) {
        local.Flush();
    }
}

void Image::InitializePlacedResource() {
    needs_placed_init = false;
    const bool depth =
        (resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const D3D12_RESOURCE_STATES target =
        depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    const D3D12_RESOURCE_BARRIER barriers[2]{
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
         .Aliasing = {.pResourceBefore = nullptr, .pResourceAfter = resource.Get()}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {.pResource = resource.Get(),
                        .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        .StateBefore = state, .StateAfter = target}},
    };
    auto* const commands = runtime->scheduler.CommandList();
    commands->ResourceBarrier(2, barriers);
    // The heap range may hold another resource's data; RT/DS metadata must be initialized.
    commands->DiscardResource(resource.Get());
    state = target;
    ++write_version;
}

void Image::CreateBlockAlias(D3D12_RESOURCE_DESC alias_desc) {
    static std::atomic<u32> block_aliased_count{};
    static std::atomic<u32> own_heaps{};
    static std::atomic<u32> failures{};
    static std::atomic<u64> saved_bytes{};
    ID3D12Device* const dev = runtime->device.Get();
    const D3D12_RESOURCE_DESC base_desc = resource->GetDesc();
    alias_desc.Alignment = base_desc.Alignment;
    if (resource_allocation) {
        block_alias = runtime->texture_allocator.CreateAlias(*resource_allocation, alias_desc,
                                                             D3D12_RESOURCE_STATE_COMMON);
    }
    if (!block_alias) {
        // A committed resource, or an alias that does not fit where the allocator put it: the
        // pair in a heap of their own, before anything was recorded on the first one.
        D3D12_RESOURCE_DESC bc_desc = base_desc;
        bc_desc.Alignment = 0;
        alias_desc.Alignment = 0;
        const D3D12_RESOURCE_ALLOCATION_INFO bc_info =
            dev->GetResourceAllocationInfo(0, 1, &bc_desc);
        const D3D12_RESOURCE_ALLOCATION_INFO alias_info =
            dev->GetResourceAllocationInfo(0, 1, &alias_desc);
        const D3D12_HEAP_DESC heap_desc{
            .SizeInBytes = (std::max)(bc_info.SizeInBytes, alias_info.SizeInBytes),
            .Properties = {.Type = D3D12_HEAP_TYPE_DEFAULT},
            .Alignment = (std::max)(bc_info.Alignment, alias_info.Alignment),
            .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES,
        };
        ComPtr<ID3D12Heap> heap;
        ComPtr<ID3D12Resource> placed;
        ComPtr<ID3D12Resource> alias;
        if (SUCCEEDED(dev->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap))) &&
            SUCCEEDED(dev->CreatePlacedResource(heap.Get(), 0, &bc_desc,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&placed))) &&
            SUCCEEDED(dev->CreatePlacedResource(heap.Get(), 0, &alias_desc,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&alias)))) {
            runtime->texture_allocator.DeferRelease(
                {std::move(resource), std::move(resource_allocation), true});
            resource = std::move(placed);
            resource_allocation.reset();
            block_alias = std::move(alias);
            block_alias_heap = std::move(heap);
            cpu_writable = false;
            state = D3D12_RESOURCE_STATE_COMMON;
            own_heaps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!block_alias) {
        // The array stays compressed without it: its layers may read wrong, the game goes on.
        if (failures.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render, "D3D12: BC array {} {}x{}x{} got no block alias; it is written "
                        "through the BC resource", info.format, info.size.width,
                        info.size.height, info.resources.layers);
        }
        return;
    }
    block_alias_format = alias_desc.Format;
    // What decoding it would have taken, less its blocks: BC1/BC4 decode to 8 times their size,
    // the 16-byte formats to 4 times (RGBA8) or more (BC6H).
    const u64 blocks = dev->GetResourceAllocationInfo(0, 1, &base_desc).SizeInBytes;
    const u64 decoded = blocks * (VideoCore::Surface::BytesPerBlock(info.format) == 8 ? 8 : 4);
    const u64 saved = saved_bytes.fetch_add(decoded - blocks, std::memory_order_relaxed) +
                      (decoded - blocks);
    const u32 count = block_aliased_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8 || count % 64 == 0) {
        LOG_INFO(Render, "D3D12: BC array {} {}x{}x{} levels {} kept compressed through a block "
                 "alias: {} arrays ({} in their own heap), at least {} MiB not decoded",
                 info.format, info.size.width, info.size.height, info.resources.layers,
                 info.resources.levels, count, own_heaps.load(std::memory_order_relaxed),
                 saved >> 20);
    }
}

void Image::BeginBlockAliasCopy(D3D12_RESOURCE_STATES alias_state) {
    const D3D12_RESOURCE_BARRIER barriers[] = {
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
         .Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE,
         .Aliasing = {.pResourceBefore = resource.Get(), .pResourceAfter = block_alias.Get()}},
        TransitionBarrier(block_alias.Get(), D3D12_RESOURCE_STATE_COMMON, alias_state),
    };
    runtime->scheduler.CommandList()->ResourceBarrier(2, barriers);
}

void Image::EndBlockAliasCopy(D3D12_RESOURCE_STATES alias_state) {
    const D3D12_RESOURCE_BARRIER barriers[] = {
        TransitionBarrier(block_alias.Get(), alias_state, D3D12_RESOURCE_STATE_COMMON),
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
         .Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE,
         .Aliasing = {.pResourceBefore = block_alias.Get(), .pResourceAfter = resource.Get()}},
    };
    runtime->scheduler.CommandList()->ResourceBarrier(2, barriers);
}

size_t Image::HeapIndex() const noexcept {
    return resource_allocation ? TextureResourceAllocator::HeapOf(*resource_allocation) : SIZE_MAX;
}

bool Image::Relocate(const std::vector<bool>& avoid) {
    // A pending GC readback copies out of the current resource. A move would leave the block
    // alias behind, and the copy engine reads its layers wrong.
    if (!resource || !resource_allocation || gc_readback || block_alias) return false;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    auto moved = runtime->texture_allocator.CreateInUsedHeaps(
        desc, D3D12_RESOURCE_STATE_COPY_DEST, cpu_writable, avoid);
    if (!moved.resource) return false;
    // Also writes back a reinterpreted copy drawn to and initializes a target never drawn.
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto* const commands = runtime->scheduler.CommandList();
    // The range may have held another resource; copying the whole resource initializes a placed
    // render target or depth stencil, every mip, layer, plane and sample.
    const D3D12_RESOURCE_BARRIER alias{
        .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
        .Aliasing = {.pResourceBefore = nullptr, .pResourceAfter = moved.resource.Get()}};
    commands->ResourceBarrier(1, &alias);
    commands->CopyResource(moved.resource.Get(), resource.Get());
    const u64 bytes = runtime->device.Get()->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    runtime->texture_allocator.DeferRelease(
        {std::move(resource), std::move(resource_allocation), true});
    resource = std::move(moved.resource);
    resource_allocation = std::move(moved.allocation);
    cpu_writable = moved.cpu_writable;
    untouched = false;
    needs_placed_init = false;
    state = D3D12_RESOURCE_STATE_COPY_DEST;
    uav_work = 0;
    left_uav_in_work = 0;
    ++write_version;
    const u64 count = heap_compaction_moved.fetch_add(1, std::memory_order_relaxed) + 1;
    const u64 total = heap_compaction_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (count == 1 || count % 256 == 0) {
        LOG_INFO(Render, "D3D12: {} textures moved out of sparse heaps ({} MiB)", count,
                 total / 1_MiB);
    }
    return true;
}

bool Image::AllowTargets() {
    if (missing_flags == D3D12_RESOURCE_FLAG_NONE || !resource) return false;
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    desc.Alignment = 0;
    desc.Flags = missing_flags;
    auto full = runtime->texture_allocator.Create(desc, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!full.resource) {
        // As for an image that cannot be made at all: drawing on without it corrupts the picture.
        throw std::runtime_error(fmt::format(
            "D3D12: no memory to turn image {} {}x{} into a render target", info.format,
            desc.Width, desc.Height));
    }
    // What this image keeps in other formats was made without the flags too. The transition writes
    // back whatever is only there.
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (size_t index = 0; index < reinterpreted_sync.Count(); ++index) {
        if (reinterpreted[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted[index]));
        }
        if (reinterpreted_snapshots[index]) {
            runtime->scheduler.DeferRelease(std::move(reinterpreted_snapshots[index]));
        }
    }
    reinterpreted_sync = {};
    auto* const commands = runtime->scheduler.CommandList();
    if (full.placed) {
        const D3D12_RESOURCE_BARRIER alias{
            .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
            .Aliasing = {.pResourceBefore = nullptr, .pResourceAfter = full.resource.Get()}};
        commands->ResourceBarrier(1, &alias);
    }
    // Copying the whole resource initializes a placed render target, every level and layer.
    commands->CopyResource(full.resource.Get(), resource.Get());
    const bool was_placed = resource_allocation != nullptr;
    runtime->texture_allocator.DeferRelease(
        {std::move(resource), std::move(resource_allocation), was_placed});
    resource = std::move(full.resource);
    resource_allocation = std::move(full.allocation);
    cpu_writable = false;
    untouched = false;
    needs_placed_init = false;
    state = D3D12_RESOURCE_STATE_COPY_DEST;
    uav_work = 0;
    left_uav_in_work = 0;
    ++write_version;
    recycle_desc.Flags = missing_flags;
    missing_flags = D3D12_RESOURCE_FLAG_NONE;
    runtime->light_textures.Upgraded(ShapeOf(desc), std::exchange(light_saving, 0));
    return true;
}

bool Image::MoveToOwnMemory() {
    if (!resource || !resource_allocation || gc_readback || block_alias) return false;
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    desc.Alignment = 0;
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> moved;
    if (FAILED(runtime->device.Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&moved)))) {
        return false;
    }
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    runtime->scheduler.CommandList()->CopyResource(moved.Get(), resource.Get());
    runtime->texture_allocator.DeferRelease(
        {std::move(resource), std::move(resource_allocation), true});
    resource = std::move(moved);
    cpu_writable = false;
    untouched = false;
    needs_placed_init = false;
    state = D3D12_RESOURCE_STATE_COPY_DEST;
    uav_work = 0;
    left_uav_in_work = 0;
    ++write_version;
    return true;
}

void Image::RewriteThroughCopy() {
    if (!resource || gc_readback || block_alias) return;
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    desc.Alignment = 0;
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> scratch;
    if (FAILED(runtime->device.Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&scratch)))) {
        return;
    }
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto* const commands = runtime->scheduler.CommandList();
    commands->CopyResource(scratch.Get(), resource.Get());
    const D3D12_RESOURCE_BARRIER to_source{
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {.pResource = scratch.Get(),
                       .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                       .StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
                       .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE}};
    commands->ResourceBarrier(1, &to_source);
    Transition(D3D12_RESOURCE_STATE_COPY_DEST);
    commands->CopyResource(resource.Get(), scratch.Get());
    runtime->scheduler.DeferRelease(std::move(scratch));
    ++write_version;
}

bool TextureCacheRuntime::ArrayExperimentsOn() const noexcept {
    return array_own_memory.load(std::memory_order_relaxed) ||
           array_rewrite.load(std::memory_order_relaxed);
}

bool TextureCacheRuntime::ArrayExperiment(Image& image) {
    using namespace VideoCore::Surface;
    if (image.info.type != VideoCommon::ImageType::e2D || image.info.resources.layers < 8 ||
        !image.Handle()) {
        return false;
    }
    // The resource's own format: ASTC arrays are recompressed to BC1/BC3/BC4 on the host.
    const DXGI_FORMAT resource_format = image.Handle()->GetDesc().Format;
    const bool host_bc = (resource_format >= DXGI_FORMAT_BC1_TYPELESS &&
                          resource_format <= DXGI_FORMAT_BC5_SNORM) ||
                         (resource_format >= DXGI_FORMAT_BC6H_TYPELESS &&
                          resource_format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    if (!host_bc) {
        return false;
    }
    static std::atomic<u32> moved_count{}, rewritten_count{};
    bool moved = false;
    if (array_own_memory.load(std::memory_order_relaxed) && image.MoveToOwnMemory()) {
        moved = true;
        const u32 count = moved_count.fetch_add(1, std::memory_order_relaxed) + 1;
        LOG_INFO(Render, "D3D12 array A/B: moved array @{:x} ({} layers) to its own memory ({})",
                 image.gpu_addr, image.info.resources.layers, count);
        VideoCommon::FullCapture::Event("array_own_memory", fmt::format(
            "{{\"gpu\":{},\"layers\":{}}}", image.gpu_addr, image.info.resources.layers));
    }
    const u32 generation = array_rewrite_generation.load(std::memory_order_relaxed);
    if (array_rewrite.load(std::memory_order_relaxed) &&
        (image.rewritten_version != image.DiagnosticWriteVersion() ||
         image.rewritten_generation != generation)) {
        image.RewriteThroughCopy();
        image.rewritten_version = image.DiagnosticWriteVersion();
        image.rewritten_generation = generation;
        const u32 count = rewritten_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 64 || count % 256 == 0) {
            LOG_INFO(Render, "D3D12 array A/B: rewrote array @{:x} ({} layers) in place ({})",
                     image.gpu_addr, image.info.resources.layers, count);
        }
        VideoCommon::FullCapture::Event("array_rewrite", fmt::format(
            "{{\"gpu\":{},\"layers\":{}}}", image.gpu_addr, image.info.resources.layers));
    }
    return moved;
}

namespace {
/// Commits a texture for a copy of an image seen through another dimension or layer count.
/// The desc comes from the image's GetDesc(), which keeps the image's placement alignment:
/// 4 KiB for small placed textures, valid only for that exact layout. A 3D or six-layer copy of
/// such an image no longer fits 64 KiB, and D3D12 rejects it with E_INVALIDARG, so the copy
/// takes the default alignment.
ComPtr<ID3D12Resource> CreateCopyTexture(ID3D12Device* device, D3D12_RESOURCE_DESC desc,
                                         const char* what) {
    desc.Alignment = 0;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> texture;
    ThrowIfFailed(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&texture)),
                  what);
    return texture;
}
} // Anonymous namespace

ID3D12Resource* Image::SliceArray() {
    if (slice_array || !resource || info.type != ImageType::e3D) {
        return slice_array.Get();
    }
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    slice_array = CreateCopyTexture(runtime->device.Get(), desc, "Create 3D image slice array");
    CheckRemovedAfter(runtime->device.Get(), [&] {
        return fmt::format("creating the slice array of 3D image {} (format {} {}x{}x{} levels {})",
                           info.format, static_cast<u32>(desc.Format), desc.Width, desc.Height,
                           desc.DepthOrArraySize, desc.MipLevels);
    });
    slice_array_state = D3D12_RESOURCE_STATE_COMMON;
    slice_array_version = 0;
    LOG_INFO(Render, "D3D12: 3D image {} {}x{}x{} @{:x} read as a 2D array through a slice copy",
             info.format, desc.Width, desc.Height, desc.DepthOrArraySize, gpu_addr);
    return slice_array.Get();
}

ID3D12Resource* Image::Volume() {
    if (volume || volume_unsupported || !resource || info.type != ImageType::e2D) {
        return volume.Get();
    }
    const D3D12_RESOURCE_DESC image_desc = resource->GetDesc();
    if (image_desc.DepthOrArraySize != 1 || image_desc.SampleDesc.Count > 1 ||
        (image_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        return nullptr;
    }
    // 3D textures stop at 2048 texels a side: start at the first level that fits. The view
    // shifts its levels by the same bias, so sampling reads the same texels from there down.
    u32 bias = 0;
    while (bias + 1 < image_desc.MipLevels &&
           std::max<u64>(image_desc.Width >> bias, image_desc.Height >> bias) >
               D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION) {
        ++bias;
    }
    D3D12_RESOURCE_DESC desc = image_desc;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Alignment = 0;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    desc.Width = std::max<u64>(1, image_desc.Width >> bias);
    desc.Height = std::max(1U, image_desc.Height >> bias);
    desc.MipLevels = static_cast<u16>(image_desc.MipLevels - bias);
    // The runtime's own rules decide (size, format, block alignment): depth families such as
    // R24G8 have no 3D layout, and an image too big even at its last level has none either.
    if (runtime->device.Get()->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes == UINT64_MAX) {
        volume_unsupported = true;
        LOG_WARNING(Render,
                    "D3D12: 2D image {} (format {} {}x{} levels {}) @{:x} has no 3D layout; "
                    "shaders sampling it as 3D read zero",
                    info.format, static_cast<u32>(image_desc.Format), image_desc.Width,
                    image_desc.Height, image_desc.MipLevels, gpu_addr);
        return nullptr;
    }
    volume = CreateCopyTexture(runtime->device.Get(), desc, "Create 2D image volume");
    CheckRemovedAfter(runtime->device.Get(), [&] {
        return fmt::format("creating the volume of 2D image {} (format {} {}x{} levels {})",
                           info.format, static_cast<u32>(desc.Format), desc.Width, desc.Height,
                           desc.MipLevels);
    });
    volume_level_bias = bias;
    volume_state = D3D12_RESOURCE_STATE_COMMON;
    volume_version = 0;
    LOG_INFO(Render, "D3D12: 2D image {} {}x{} @{:x} read as 3D through a one-slice copy{}",
             info.format, image_desc.Width, image_desc.Height, gpu_addr,
             bias ? fmt::format(" from level {}", bias) : std::string{});
    return volume.Get();
}

void Image::RefreshVolume() {
    if (!Volume() || volume_version == write_version || !CanTransfer()) {
        return;
    }
    // A 2D level and the matching one-slice 3D level share the buffer footprint.
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto* const commands = runtime->scheduler.CommandList();
    if (volume_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        TransitionBuffer(commands, volume.Get(), volume_state, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    CopyThroughBuffer(resource.Get(), volume.Get(), volume_level_bias);
    volume_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    TransitionBuffer(commands, volume.Get(), D3D12_RESOURCE_STATE_COPY_DEST, volume_state);
    volume_version = write_version;
}

ID3D12Resource* Image::Cube() {
    if (cube || !resource || info.type != ImageType::e2D) {
        return cube.Get();
    }
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.DepthOrArraySize != 1 || desc.Width != desc.Height || desc.SampleDesc.Count > 1 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        return nullptr;
    }
    desc.DepthOrArraySize = 6;
    cube = CreateCopyTexture(runtime->device.Get(), desc, "Create 2D image cube");
    CheckRemovedAfter(runtime->device.Get(), [&] {
        return fmt::format("creating the cube of 2D image {} (format {} {}x{} levels {})",
                           info.format, static_cast<u32>(desc.Format), desc.Width, desc.Height,
                           desc.MipLevels);
    });
    cube_state = D3D12_RESOURCE_STATE_COMMON;
    cube_version = 0;
    LOG_INFO(Render, "D3D12: 2D image {} {}x{} @{:x} read as a cube through a six-face copy",
             info.format, desc.Width, desc.Height, gpu_addr);
    return cube.Get();
}

void Image::RefreshCube() {
    if (!Cube() || cube_version == write_version || !CanTransfer()) {
        return;
    }
    // Same dimension and format: each level copies straight into every face.
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto* const commands = runtime->scheduler.CommandList();
    if (cube_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        TransitionBuffer(commands, cube.Get(), cube_state, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    const u32 levels = resource->GetDesc().MipLevels;
    for (u32 face = 0; face < 6; ++face) {
        for (u32 level = 0; level < levels; ++level) {
            const D3D12_TEXTURE_COPY_LOCATION from{
                .pResource = resource.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                .SubresourceIndex = level};
            const D3D12_TEXTURE_COPY_LOCATION to{
                .pResource = cube.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                .SubresourceIndex = face * levels + level};
            commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    }
    cube_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    TransitionBuffer(commands, cube.Get(), D3D12_RESOURCE_STATE_COPY_DEST, cube_state);
    cube_version = write_version;
}

ID3D12Resource* Image::Reinterpreted(DXGI_FORMAT family) {
    for (size_t index = 0; index < reinterpreted_sync.Count(); ++index) {
        if (reinterpreted_families[index] == family) {
            return reinterpreted[index].Get();
        }
    }
    // A copy of a BC array kept compressed would go through the copy engine's layer layout.
    if (!resource || reinterpreted_sync.Full() || block_alias ||
        family == reinterpreted_refused) {
        return nullptr;
    }
    D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.SampleDesc.Count > 1) {
        return nullptr; // multisampled texels cannot go through a buffer
    }
    desc.Format = family;
    desc.Alignment = 0; // the image's is for its place in a heap, and may not suit the family
    desc.Flags &= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    // The one uncompressed color family most devices cannot render to: asking for a render
    // target in it is an invalid call. Shaders still read the copy.
    if (family == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        !runtime->SupportsView(family, D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    }
    const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> copy;
    const HRESULT hr = runtime->device.Get()->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&copy));
    if (FAILED(hr)) {
        if (FAILED(runtime->device.Get()->GetDeviceRemovedReason())) {
            ThrowIfFailed(hr, "Create reinterpreted image");
        }
        // The view falls back to the image in its own format: maybe wrong colors, but the game
        // goes on. Out of memory may pass; a refused description will not.
        if (hr != E_OUTOFMEMORY) {
            reinterpreted_refused = family;
        }
        BUG_TRACK_KEY(ApiCallFailed,
                      static_cast<u64>(static_cast<u32>(hr)) << 32 ^
                          static_cast<u64>(desc.Format) << 16 ^ static_cast<u64>(info.format),
                      "no DXGI {} copy of image {} (HRESULT 0x{:08X}): dimension {} {}x{}x{} "
                      "levels {} flags 0x{:X}",
                      static_cast<u32>(family), info.format, static_cast<u32>(hr),
                      static_cast<u32>(desc.Dimension), desc.Width, desc.Height,
                      desc.DepthOrArraySize, desc.MipLevels, static_cast<u32>(desc.Flags));
        const Common::BugTracker::TapMute bug_tracker_mute;
        LOG_WARNING(Render,
                    "D3D12: no DXGI {} copy of image {} @{:x} (HRESULT 0x{:08X}): dimension {} "
                    "{}x{}x{} levels {} flags 0x{:X}",
                    static_cast<u32>(family), info.format, gpu_addr, static_cast<u32>(hr),
                    static_cast<u32>(desc.Dimension), desc.Width, desc.Height,
                    desc.DepthOrArraySize, desc.MipLevels, static_cast<u32>(desc.Flags));
        return nullptr;
    }
    CheckRemovedAfter(runtime->device.Get(), [&] {
        return fmt::format("creating the DXGI {} copy of image {}", static_cast<u32>(family),
                           info.format);
    });
    const size_t index = reinterpreted_sync.Add();
    reinterpreted[index] = std::move(copy);
    reinterpreted_families[index] = family;
    reinterpreted_states[index] = D3D12_RESOURCE_STATE_COMMON;
    LOG_INFO(Render, "D3D12: image {} {}x{} @{:x} viewed as DXGI {} through copy {}",
             info.format, desc.Width, desc.Height, gpu_addr, static_cast<u32>(family), index);
    return reinterpreted[index].Get();
}

ID3D12Resource* Image::ReinterpretedSnapshot(ID3D12Resource* copy) const noexcept {
    const size_t index = ReinterpretedIndex(copy);
    return index < reinterpreted_sync.Count() ? reinterpreted_snapshots[index].Get() : nullptr;
}

size_t Image::ReinterpretedIndex(const ID3D12Resource* copy) const noexcept {
    size_t index = 0;
    while (index < reinterpreted_sync.Count() && (!copy || reinterpreted[index].Get() != copy)) {
        ++index;
    }
    return index;
}

void Image::RefreshReinterpreted(size_t index) {
    if (reinterpreted_sync.WriteBackBefore(index)) {
        // Another copy's draws reach this one through the image.
        WriteBackReinterpreted();
    }
    if (!reinterpreted_sync.Stale(index, write_version) || !CanTransfer()) {
        return;
    }
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionReinterpreted(index, D3D12_RESOURCE_STATE_COPY_DEST);
    CopyThroughBuffer(resource.Get(), reinterpreted[index].Get());
    reinterpreted_sync.Refreshed(index, write_version);
}

void Image::WriteBackReinterpreted() {
    // Taken first: the Transition below comes back here otherwise.
    const std::optional<size_t> index = reinterpreted_sync.TakeAhead();
    if (!index) {
        return;
    }
    TransitionReinterpreted(*index, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(D3D12_RESOURCE_STATE_COPY_DEST);
    CopyThroughBuffer(reinterpreted[*index].Get(), resource.Get());
    // The image's new version: this copy matches it, every other copy is stale.
    reinterpreted_sync.Refreshed(*index, write_version);
}

void Image::ReadReinterpreted(ID3D12Resource* copy) {
    const size_t index = ReinterpretedIndex(copy);
    if (index == reinterpreted_sync.Count()) {
        return;
    }
    RefreshReinterpreted(index);
    TransitionReinterpreted(index, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Image::RenderToReinterpreted(ID3D12Resource* copy) {
    const size_t index = ReinterpretedIndex(copy);
    if (index == reinterpreted_sync.Count()) {
        return;
    }
    RefreshReinterpreted(index);
    TransitionReinterpreted(index, D3D12_RESOURCE_STATE_RENDER_TARGET);
    reinterpreted_sync.Rendered(index);
}

void Image::TransitionReinterpreted(size_t index, D3D12_RESOURCE_STATES next) {
    D3D12_RESOURCE_STATES& current = reinterpreted_states[index];
    if (current != next) {
        TransitionBuffer(runtime->scheduler.CommandList(), reinterpreted[index].Get(), current,
                         next);
        current = next;
    }
}

void Image::CopyThroughBuffer(ID3D12Resource* src, ID3D12Resource* dst, u32 src_first_level) {
    // Same texel size, so both resources share the buffer layout: each subresource goes to its
    // footprint in the source's format and comes back in the destination's. The caller has put
    // src in COPY_SOURCE and dst in COPY_DEST. dst subresource i is src subresource
    // i + src_first_level, so dst sets the count (a volume holds only the levels that fit).
    const D3D12_RESOURCE_DESC src_desc = src->GetDesc();
    const D3D12_RESOURCE_DESC dst_desc = dst->GetDesc();
    const DXGI_FORMAT dst_format = dst_desc.Format;
    const u32 count =
        dst_desc.MipLevels * (dst_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                  ? 1U
                                  : dst_desc.DepthOrArraySize);
    ASSERT(src_first_level == 0 || (src_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
                                    src_desc.DepthOrArraySize == 1));
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
    u64 total_bytes = 0;
    runtime->device.Get()->GetCopyableFootprints(&src_desc, src_first_level, count, 0,
                                                 footprints.data(), nullptr, nullptr,
                                                 &total_bytes);
    ComPtr<ID3D12Resource> transfer =
        runtime->transfer_buffers.Acquire(total_bytes, false, "reinterpret");
    auto* const commands = runtime->scheduler.CommandList();
    for (u32 subresource = 0; subresource < count; ++subresource) {
        const D3D12_TEXTURE_COPY_LOCATION from{
            .pResource = src, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = subresource + src_first_level};
        const D3D12_TEXTURE_COPY_LOCATION to{.pResource = transfer.Get(),
                                             .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                             .PlacedFootprint = footprints[subresource]};
        commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    TransitionBuffer(commands, transfer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (u32 subresource = 0; subresource < count; ++subresource) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = footprints[subresource];
        footprint.Footprint.Format = dst_format;
        const D3D12_TEXTURE_COPY_LOCATION from{.pResource = transfer.Get(),
                                               .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                               .PlacedFootprint = footprint};
        const D3D12_TEXTURE_COPY_LOCATION to{
            .pResource = dst, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = subresource};
        commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    runtime->transfer_buffers.Release(std::move(transfer));
}

void Image::RefreshSliceArray() {
    if (!SliceArray() || slice_array_version == write_version || !CanTransfer()) {
        return;
    }
    // D3D12 copies between a 3D and a 2D texture only through a buffer: every slice of every
    // level goes to the footprint of its array subresource, then from there into the array.
    const D3D12_RESOURCE_DESC desc = slice_array->GetDesc();
    const u32 levels = desc.MipLevels;
    const u32 layers = desc.DepthOrArraySize;
    const u32 count = levels * layers;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
    u64 total_bytes = 0;
    runtime->device.Get()->GetCopyableFootprints(&desc, 0, count, 0, footprints.data(), nullptr,
                                                 nullptr, &total_bytes);
    ComPtr<ID3D12Resource> transfer =
        runtime->transfer_buffers.Acquire(total_bytes, false, "slice array");
    auto* const commands = runtime->scheduler.CommandList();
    Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    const auto slices = [&](u32 level) { return std::min(layers, std::max(1U, layers >> level)); };
    for (u32 level = 0; level < levels; ++level) {
        for (u32 z = 0; z < slices(level); ++z) {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint = footprints[level + z * levels];
            const D3D12_TEXTURE_COPY_LOCATION src{
                .pResource = resource.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                .SubresourceIndex = level};
            const D3D12_TEXTURE_COPY_LOCATION dst{.pResource = transfer.Get(),
                                                  .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                                  .PlacedFootprint = footprint};
            const D3D12_BOX box{0, 0, z, footprint.Footprint.Width, footprint.Footprint.Height,
                                z + 1};
            commands->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
    }
    TransitionBuffer(commands, transfer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (slice_array_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        TransitionBuffer(commands, slice_array.Get(), slice_array_state,
                         D3D12_RESOURCE_STATE_COPY_DEST);
    }
    for (u32 level = 0; level < levels; ++level) {
        for (u32 z = 0; z < slices(level); ++z) {
            const u32 subresource = level + z * levels;
            const D3D12_TEXTURE_COPY_LOCATION src{.pResource = transfer.Get(),
                                                  .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                                  .PlacedFootprint = footprints[subresource]};
            const D3D12_TEXTURE_COPY_LOCATION dst{
                .pResource = slice_array.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                .SubresourceIndex = subresource};
            commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
    }
    slice_array_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    TransitionBuffer(commands, slice_array.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                     slice_array_state);
    runtime->transfer_buffers.Release(std::move(transfer));
    slice_array_version = write_version;
}
void TextureCacheRuntime::TransitionImageLayout(Image& image) {
    image.Transition(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
template class VideoCommon::TextureCache<TextureCacheParams>;

} // namespace D3D12
