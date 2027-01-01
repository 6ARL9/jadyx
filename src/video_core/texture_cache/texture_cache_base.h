// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <span>
#include <type_traits>
// TODO: find out which don't require stable iters
#include <unordered_map>
#include <unordered_set>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include <queue>

#include "common/common_types.h"
#include "common/hash.h"
#include "common/literals.h"
#include "common/lru_cache.h"
#include <ranges>
#include "common/scratch_buffer.h"
#include "common/slot_vector.h"
#include "common/thread_worker.h"
#include "core/device_memory_manager.h"
#include "video_core/compatible_formats.h"
#include "video_core/control/channel_state_cache.h"
#include "video_core/delayed_destruction_ring.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/present_diag.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/descriptor_table.h"
#include "video_core/texture_cache/gc_saves.h"
#include "video_core/texture_cache/gc_walk.h"
#include "video_core/texture_cache/image_base.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view_base.h"
#include "video_core/texture_cache/render_targets.h"
#include "video_core/texture_cache/recurrent_reads.h"
#include "video_core/texture_cache/view_users.h"
#include "video_core/texture_cache/tiny_readback_log.h"
#include "video_core/texture_cache/types.h"
#include "video_core/textures/texture.h"

namespace Tegra {
namespace Control {
struct ChannelState;
}
} // namespace Tegra

namespace VideoCommon {

using Tegra::Texture::TICEntry;
using Tegra::Texture::TSCEntry;
using VideoCore::Surface::PixelFormat;
using namespace Common::Literals;

/// Streamed volume parts uploaded per frame, in MiB ("volume_upload_mib=N", 1 to 64; 6 by
/// default, one part of up to 8 MiB a frame). At 32 MiB (five or six parts a frame) Metroid Prime
/// Remastered's GPU took 50 to 255 ms in some of those frames.
inline std::atomic<u32> streamed_volume_budget_mib{6};

/// Seconds the large scratch memory of texture uploads may stay unused before it goes back to
/// the system ("scratch_release_s=N", 0 to 600; 0 keeps it for the whole session, as before).
/// Metroid Prime Remastered's light volumes left ~140 MiB of input and swizzle buffers held all
/// session; on a console a few hundred MiB short, that much more of the guest's memory went to
/// the swap file and came back with every thread paused.
inline std::atomic<u32> scratch_release_seconds{0};
/// Frames an image made again soon after the GC evicted it stays through the GCs that are not
/// aggressive (0: none). Metroid Prime Remastered evicted 1466 images in a session and made 492
/// of them (733 MiB) again within 600 frames (0.4.4.25): their uploads were paid twice.
inline std::atomic<u32> gc_reload_keep_frames{0};
/// Frames an image of LARGE_IMAGE_BYTES and more stays after its last use, through GCs that are
/// not aggressive. Bringing one back is a visible pause: the 57 MiB ground texture of Breath of
/// the Wild, dropped and made again four times in a session, took 134 ms in one of them.
inline std::atomic<u32> gc_large_keep_frames{0};
inline constexpr u32 LARGE_IMAGE_BYTES = 8U << 20;
/// The alpha scan of an ASTC image reads its blocks where guest memory holds them, on the helper
/// threads, instead of copying them into swizzle_data_buffer first ("astc_scan_direct=1"): the
/// scan of a Metroid Prime Remastered room load took 13 ms of 125, mostly that copy (0.4.4.26).
inline std::atomic<bool> astc_scan_direct{false};
/// A texture read for a GPU decode flushes the buffer cache once per run of device memory
/// instead of every 64 KiB page, and large reads copy on the helper threads
/// ("texture_read_split=1"): 66 MiB of a room load took 19.9 ms to read (0.4.4.26).
inline std::atomic<bool> texture_read_split{false};
/// A streamed BC volume's chunks unswizzled slice by slice from the guest bytes, with no
/// unswizzled copy of the whole volume ("volume_slices=1").
inline std::atomic<bool> volume_slices{false};

/// Draws whose render target registers are clean skip preparing the bound attachments again while
/// no image changed in a way that preparing them would act on (default; boot.cfg "rt_early_out=0"
/// prepares them on every draw).
void SetRenderTargetEarlyOut(bool enabled) noexcept;
[[nodiscard]] bool RenderTargetEarlyOut() noexcept;

/// What graphics image views and samplers resolved from the descriptor tables depend on beyond
/// the table entries themselves. Equal stamps mean an entry that still holds the same descriptor
/// resolves to the same, already prepared, view and sampler.
struct GraphicsBindingStamp {
    u64 epoch{};    ///< image changes that preparing a view acts on (uploads, aliases, deletions)
    u64 frame{};    ///< frame tick, for the LRU touch of the images
    u64 bindings{}; ///< table addresses and limits
    u64 tables{};   ///< graphics table entries read with a new descriptor
    const void* channel{};

    bool operator==(const GraphicsBindingStamp&) const = default;
};

/// Depth targets at a mip level of an existing mipmapped image render into that level (default)
/// instead of a separate aliased image. Boot.cfg "mip_rt=0" turns it off to reproduce the alias
/// path.
void SetMipRenderTargets(bool enabled) noexcept;
[[nodiscard]] bool MipRenderTargets() noexcept;
/// Images a new one supersedes are released when it is created instead of when the GC ages them
/// out: a single-level 2D image re-created at the same address and format with another size gives
/// the new one its contents, and a single-level image overlapping it in an incompatible layout
/// (what the GC already evicts without a download) goes when unused for two frames. Dynamic
/// resolution re-creates every render target in the same memory with each size; the old ones
/// held gigabytes until the GC reached them. Boot.cfg "rt_reclaim=0" leaves them to the GC.
void SetReclaimSupersededImages(bool enabled) noexcept;
[[nodiscard]] bool ReclaimSupersededImages() noexcept;

/// A render target drawn to or sampled at another size (dynamic resolution) takes its contents
/// from the previous size on the GPU, which is then deleted, instead of uploading stale guest
/// memory.
/// Older sizes at the same address without GPU contents are deleted as well.
/// Boot.cfg "rt_inherit=0" turns both off to reproduce the upload.
void SetRenderTargetInheritance(bool enabled) noexcept;
[[nodiscard]] bool RenderTargetInheritance() noexcept;

struct ImageViewInOut {
    u32 index{};
    bool blacklist{};
    ImageViewId id{};
    bool storage{}; ///< read or written as a storage image: the backend may need a UAV
};

struct AsyncDecodeContext {
    ImageId image_id;
    Common::ScratchBuffer<u8> decoded_data;
    boost::container::small_vector<BufferImageCopy, 16> copies;
    std::mutex mutex;
    std::atomic_bool complete;
    /// The image was deleted while the worker decoded it: drop the result (GPU thread only).
    bool cancelled{};
    /// The unswizzled guest blocks the worker decoded, handed back for the next decode.
    std::vector<u8> input;
    /// Depth slices already uploaded, for volumes uploaded a few slices per frame.
    u32 uploaded_slices{};

    /// Streamed decode (large BC volumes): the worker decodes a few slices at a time into chunks
    /// the GPU thread uploads as they come, so the whole decoded volume never sits in memory.
    struct Chunk {
        u32 first_slice;
        u32 num_slices;
        std::vector<u8> data;
    };
    bool streaming{};
    bool unchanged{}; ///< The guest bytes hash as the last decode's: nothing to upload (mutex).
    u64 hash{};       ///< Hash of the guest bytes this decode read (mutex).
    BufferImageCopy stream_copy{}; ///< The whole level as uploaded (tight rows, offset 0).
    std::deque<Chunk> ready_chunks;               ///< Decoded, waiting for upload (mutex).
    std::atomic_bool stop{}; ///< Cancelled: the worker decodes no further chunk.
};

using TextureCacheGPUMap = ::Common::unordered_map<u64, std::vector<ImageId>, Common::IdentityHash<u64>>;

class TextureCacheChannelInfo : public ChannelInfo {
public:
    TextureCacheChannelInfo() = delete;
    TextureCacheChannelInfo(Tegra::Control::ChannelState& state) noexcept;
    TextureCacheChannelInfo(const TextureCacheChannelInfo& state) = delete;
    TextureCacheChannelInfo& operator=(const TextureCacheChannelInfo&) = delete;

    DescriptorTable<TICEntry> graphics_image_table;
    DescriptorTable<TSCEntry> graphics_sampler_table;
    DescriptorTable<TICEntry> compute_image_table;
    DescriptorTable<TSCEntry> compute_sampler_table;

    // TODO: still relies on bad iterators :(
    std::unordered_map<TICEntry, ImageViewId> image_views;
    std::unordered_map<TSCEntry, SamplerId> samplers;

    ::Common::unordered_map<u32, SamplerId> sampler_ids;
    ::Common::unordered_map<u32, ImageViewId> image_view_ids;
    ViewUsers<TICEntry> view_users; ///< of the two maps above, with TextureViewUsers()

    /// The next draw that reads that place of its table (of compute, if tagged) resolves it again.
    void ForgetImage(u32 place) noexcept {
        if ((place & Common::SlotId::TAGGED_VALUE) != 0) {
            compute_image_table.Forget(place & ~Common::SlotId::TAGGED_VALUE);
        } else {
            graphics_image_table.Forget(place);
        }
    }

    TextureCacheGPUMap* gpu_page_table = nullptr;
    TextureCacheGPUMap* sparse_page_table = nullptr;
    /// Where gpu_page_table sits in the cache's page table storage; sparse_page_table follows it.
    size_t gpu_page_table_index = 0;
};

template <class P>
class TextureCache : public VideoCommon::ChannelSetupCaches<TextureCacheChannelInfo> {
    /// Address shift for caching images into a hash table
    static constexpr u64 YUZU_PAGEBITS = 20;

    /// Enables debugging features to the texture cache
    static constexpr bool ENABLE_VALIDATION = P::ENABLE_VALIDATION;
    /// Implement blits as copies between framebuffers
    static constexpr bool FRAMEBUFFER_BLITS = P::FRAMEBUFFER_BLITS;
    /// True when some copies have to be emulated
    static constexpr bool HAS_EMULATED_COPIES = P::HAS_EMULATED_COPIES;
    /// True when the API can provide info about the memory of the device.
    static constexpr bool HAS_DEVICE_MEMORY_INFO = P::HAS_DEVICE_MEMORY_INFO;
    /// True when the API can do asynchronous texture downloads.
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = P::IMPLEMENTS_ASYNC_DOWNLOADS;

    static constexpr size_t UNSET_CHANNEL{(std::numeric_limits<size_t>::max)()};

#ifdef YUZU_LEGACY
    static constexpr s64 TARGET_THRESHOLD = 3_GiB;
#else
    static constexpr s64 TARGET_THRESHOLD = 4_GiB;
#endif

    static constexpr s64 DEFAULT_EXPECTED_MEMORY = 1_GiB + 125_MiB;
    static constexpr s64 DEFAULT_CRITICAL_MEMORY = 1_GiB + 625_MiB;
    static constexpr size_t GC_EMERGENCY_COUNTS = 2;

    using Runtime = typename P::Runtime;
    using Image = typename P::Image;
    static constexpr bool HAS_CHECKPOINT_READBACK =
        requires(Runtime& runtime, Image& image, std::span<const BufferImageCopy> copies) {
            runtime.ReadCheckpointImage(image, copies);
        };
    using ImageAlloc = typename P::ImageAlloc;
    using ImageView = typename P::ImageView;
    using Sampler = typename P::Sampler;
    using Framebuffer = typename P::Framebuffer;
    using AsyncBuffer = typename P::AsyncBuffer;
    using BufferType = typename P::BufferType;

    struct PendingUnswizzle {
        ImageId image_id;
        VideoCommon::ImageInfo info;
        size_t current_offset = 0;
        size_t total_size = 0;
        AsyncBuffer staging_buffer;
        size_t last_submitted_offset = 0;
        size_t bytes_per_slice;
        bool initialized = false;
    };

    struct BlitImages {
        ImageId dst_id;
        ImageId src_id;
        PixelFormat dst_format;
        PixelFormat src_format;
    };

public:
    explicit TextureCache(Runtime&, Tegra::MaxwellDeviceMemoryManager&);

    /// What the Pulse capture downloads (DownloadMemory with modified_only), for its memory log.
    struct CheckpointDownloads {
        size_t images{};
        u64 largest{};
        u64 pooled{}; ///< the most the copies' transfer buffers held at once
    } checkpoint_downloads;
    [[nodiscard]] size_t SwizzleScratchBytes() const {
        return swizzle_data_buffer.capacity();
    }

    /// Notify the cache that a new frame has been queued
    void TickFrame();

    /// Return a constant reference to the given image view id
    [[nodiscard]] const ImageView& GetImageView(ImageViewId id) const noexcept;

    /// Return a reference to the given image view id
    [[nodiscard]] ImageView& GetImageView(ImageViewId id) noexcept;

    /// Get the imageview from the graphics descriptor table in the specified index
    [[nodiscard]] ImageView& GetImageView(u32 index) noexcept;

    /// Mark an image as modified from the GPU
    void MarkModification(ImageId id) noexcept;

    /// Fill image_view_ids with the graphics/compute images in indices
    void FillImageViews(std::span<ImageViewInOut> views, bool compute, bool blacklist = true);

    /// Changes when a render target took the place of an image that was only sampled: the views
    /// resolved before then may be of the old one.
    [[nodiscard]] u64 TargetUpgrades() const noexcept {
        return target_upgrades;
    }

    /// Handle feedback loops during draws.
    void CheckFeedbackLoop(std::span<const ImageViewInOut> views);

    /// Get the sampler from the graphics/compute descriptor table in the specified index
    Sampler* GetSampler(u32 index, bool compute);

    /// Get the sampler id from the graphics/compute descriptor table in the specified index
    SamplerId GetSamplerId(u32 index, bool compute);

    /// Return a constant reference to the given sampler id
    [[nodiscard]] const Sampler& GetSampler(SamplerId id) const noexcept;

    /// Return a reference to the given sampler id
    [[nodiscard]] Sampler& GetSampler(SamplerId id) noexcept;

    /// Refresh the state for graphics/compute image view and sampler descriptors
    void SynchronizeDescriptors(bool compute);

    /// See GraphicsBindingStamp. Call after SynchronizeDescriptors(false).
    [[nodiscard]] GraphicsBindingStamp CurrentGraphicsBindingStamp() const noexcept {
        return {binding_epoch, frame_tick, texture_bindings_serial, graphics_table_generation,
                channel_state};
    }

    /// True when graphics TIC (TSC) entry index was read before and still holds that descriptor.
    [[nodiscard]] bool GraphicsImageEntryMatches(u32 index) const noexcept {
        return channel_state->graphics_image_table.Matches(*gpu_memory, index);
    }
    [[nodiscard]] bool GraphicsSamplerEntryMatches(u32 index) const noexcept {
        return channel_state->graphics_sampler_table.Matches(*gpu_memory, index);
    }

    /// Updates the Render Targets if they can be rescaled
    /// @retval True if the Render Targets have been rescaled.
    bool RescaleRenderTargets();

    /// Update bound render targets and upload memory if necessary
    /// @param is_clear True when the render targets are being used for clears
    void UpdateRenderTargets(bool is_clear);

private:
    /// Records whether the attachments UpdateRenderTargets just prepared may skip it next time.
    void RecordPreparedRenderTargets();

public:

    /// Find a framebuffer with the currently bound render targets
    /// UpdateRenderTargets should be called before this
    Framebuffer* GetFramebuffer();

    /// Mark images in a range as modified from the CPU
    void WriteMemory(DAddr cpu_addr, size_t size);

    /// Download contents of host images to guest memory in a region. modified_only keeps the
    /// images the GPU wrote and the CPU has not overwritten since (Pulse's region fallback).
    void DownloadMemory(DAddr cpu_addr, size_t size, bool modified_only = false);

    // Checkpoint-only, with mutex held and producers parked. Throws before reading any texture
    // if an authoritative image cannot be downloaded within the operation's scratch budget.
    void ValidateCheckpointMemory(
        const std::function<bool(DAddr, u64)>& buffer_overlap = {}) requires HAS_CHECKPOINT_READBACK;
    void DownloadCheckpointMemory() requires HAS_CHECKPOINT_READBACK;
    [[nodiscard]] bool IsRegionRegisteredForCheckpoint(DAddr addr, size_t size);

    std::optional<VideoCore::RasterizerDownloadArea> GetFlushArea(DAddr cpu_addr, u64 size);

    /// Leaves out of [start, end) the images holding GPU data that the read of [read_start,
    /// read_end) did not touch: nothing flushed them for it, and the core that reads takes the
    /// whole area as checked.
    void ExcludeUnreadImages(DAddr read_start, DAddr read_end, DAddr& start, DAddr& end);

    /// Remove images in a region
    void UnmapMemory(DAddr cpu_addr, size_t size);

    /// Remove images in a region
    void UnmapGPUMemory(size_t as_id, GPUVAddr gpu_addr, size_t size);

    /// Blit an image with the given parameters
    bool BlitImage(const Tegra::Engines::Fermi2D::Surface& dst,
                   const Tegra::Engines::Fermi2D::Surface& src,
                   const Tegra::Engines::Fermi2D::Config& copy);

    /// Try to find a cached image view in the given CPU address
    [[nodiscard]] std::pair<ImageView*, bool> TryFindFramebufferImageView(
        const Tegra::FramebufferConfig& config, DAddr cpu_addr);

    /// What the last TryFindFramebufferImageView found. Under the cache's mutex like it.
    [[nodiscard]] const FramebufferLookup& LastFramebufferLookup() const noexcept {
        return last_framebuffer_lookup;
    }

    /// Return true when there are uncommitted images to be downloaded
    [[nodiscard]] bool HasUncommittedFlushes() const noexcept;

    /// Return true when the caller should wait for async downloads
    [[nodiscard]] bool ShouldWaitAsyncFlushes() const noexcept;

    /// Commit asynchronous downloads
    void CommitAsyncFlushes();

    /// Pop asynchronous downloads
    void PopAsyncFlushes();

    [[nodiscard]] ImageId DmaImageId(const Tegra::DMA::ImageOperand& operand, bool is_upload);

    [[nodiscard]] std::pair<Image*, BufferImageCopy> DmaBufferImageCopy(
        const Tegra::DMA::ImageCopy& copy_info, const Tegra::DMA::BufferOperand& buffer_operand,
        const Tegra::DMA::ImageOperand& image_operand, ImageId image_id, bool modifies_image);

    void DownloadImageIntoBuffer(Image* image, BufferType buffer, size_t buffer_offset,
                                 std::span<const VideoCommon::BufferImageCopy> copies,
                                 GPUVAddr address = 0, size_t size = 0);

    /// Return true when a CPU region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(DAddr addr, size_t size);

    [[nodiscard]] bool IsRescaling() const noexcept;

    [[nodiscard]] bool IsRescaling(const ImageViewBase& image_view) const noexcept;

    /// Create channel state.
    void CreateChannel(Tegra::Control::ChannelState& channel) final override;

    /// Prepare an image to be used
    void PrepareImage(ImageId image_id, bool is_modification, bool invalidate);

    std::recursive_mutex mutex;

private:
    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachCPUPage(DAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> YUZU_PAGEBITS;
        for (u64 page = addr >> YUZU_PAGEBITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    template <typename Func>
    static void ForEachGPUPage(GPUVAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> YUZU_PAGEBITS;
        for (u64 page = addr >> YUZU_PAGEBITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    void OnGPUASRegister(size_t map_id) final override;

    /// Runs the Garbage Collector.
    void RunGarbageCollector();

    /// Find or create an image view in the guest descriptor table
    ImageViewId VisitImageView(u32 index, bool compute);

    /// Find or create a framebuffer with the given render target parameters
    FramebufferId GetFramebufferId(const RenderTargets& key);

    /// Refresh the contents (pixel data) of an image
    [[nodiscard]] bool IsDownloadable(const ImageBase& image) const noexcept;
    [[nodiscard]] Tegra::MemoryManager& CheckpointMemoryForImage(const ImageBase& image);

    void RefreshContents(Image& image, ImageId image_id);

    /// Upload data from guest to an image
    template <typename StagingBuffer>
    void UploadImageContents(Image& image, StagingBuffer& staging_buffer);

    /// Create a new image view from a guest descriptor
    [[nodiscard]] ImageViewId CreateImageView(const TICEntry& config);

    /// Find or create an image from the given parameters
    [[nodiscard]] ImageId FindOrInsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                            RelaxedOptions options = RelaxedOptions{});

    /// Find an image from the given parameters
    [[nodiscard]] ImageId FindImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                    RelaxedOptions options);

    /// Create an image from the given parameters
    [[nodiscard]] ImageId InsertImage(const ImageInfo& info, GPUVAddr gpu_addr,
                                      RelaxedOptions options);

    /// Create a new image and join perfectly matching existing images
    /// Remove joined images from the cache
    [[nodiscard]] ImageId JoinImages(const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr);

    /// False, with a rate-limited warning, for images no host can create (image_limits.h).
    [[nodiscard]] static bool IsCreatableImage(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Whether the new image replaces an aliased one (SetReclaimSupersededImages).
    [[nodiscard]] bool IsResizedImage(const ImageBase& new_image, const ImageBase& old) const;
    /// Whether a bad overlap of a new image can go now (SetReclaimSupersededImages).
    [[nodiscard]] bool IsSupersededOverlap(const ImageBase& old) const;

    [[nodiscard]] ImageId FindDMAImage(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Return a blit image pair from the given guest blit parameters
    [[nodiscard]] std::optional<BlitImages> GetBlitImages(
        const Tegra::Engines::Fermi2D::Surface& dst, const Tegra::Engines::Fermi2D::Surface& src,
        const Tegra::Engines::Fermi2D::Config& copy);

    /// True when the blit rewrites the whole destination, which then needs no upload. Only
    /// backends that report whether each blit drew (Runtime::BlitCanReplaceDestination and a bool
    /// BlitImage) take part.
    [[nodiscard]] bool BlitOverwritesDestination(const BlitImages& images,
                                                 const Tegra::Engines::Fermi2D::Surface& src,
                                                 const Tegra::Engines::Fermi2D::Config& copy);

    /// Undoes BlitOverwritesDestination's skipped upload after a blit that drew nothing.
    void RestoreBlitDestination(ImageId image_id, ImageFlagBits flags, u64 tick);

    /// Find or create a sampler from a guest descriptor sampler
    [[nodiscard]] SamplerId FindSampler(const TSCEntry& config, bool compute);

    /// Find or create an image view for the given color buffer index
    [[nodiscard]] ImageViewId FindColorBuffer(size_t index);

    /// Find or create an image view for the depth buffer
    [[nodiscard]] ImageViewId FindDepthBuffer();

    /// Find or create a view for a render target with the given image parameters
    [[nodiscard]] ImageViewId FindRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Find a view of the mip level of a mipmapped image that a render target starts at, or null
    [[nodiscard]] ImageViewId FindMipRenderTargetView(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Iterates over all the images in a region calling func
    template <typename Func>
    void ForEachImageInRegion(DAddr cpu_addr, size_t size, Func&& func);

    template <typename Func>
    void ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size, Func&& func);

    template <typename Func>
    void ForEachSparseImageInRegion(size_t as_id, GPUVAddr gpu_addr, size_t size, Func&& func);

    /// Iterates over all the images in a region calling func
    template <typename Func>
    void ForEachSparseSegment(ImageBase& image, Func&& func);

    /// Find or create an image view in the given image with the passed parameters
    [[nodiscard]] ImageViewId FindOrEmplaceImageView(ImageId image_id, const ImageViewInfo& info);

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageBase& image, ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageBase& image, ImageId image_id);

    /// Delete image from the cache
    void DeleteImage(ImageId image, bool immediate_delete = false);

    /// Why an image left the cache, for the gpu_profile churn report.
    enum class ImageDeleteReason : u8 {
        Evicted,             ///< garbage collector, contents dropped
        EvictedWithDownload, ///< garbage collector, GPU contents written back first
        Unmapped,            ///< the guest unmapped its memory
        JoinDropped,         ///< a new overlapping image replaced it without copying
        JoinMerged,          ///< a new overlapping image absorbed it
        Superseded,          ///< the same render target at another size took its contents
        Count,
    };

    /// Why a new image was uploaded from guest memory instead of inheriting its contents.
    enum class InheritFallback : u8 {
        NewAddress,    ///< nothing overlaps it
        Layout,        ///< mipmapped, multisampled, not 2D, or absorbing other images
        NoPredecessor, ///< nothing in its range holds GPU-only contents
        NewerOverlap,  ///< the newest GPU contents belong to another kind of image
        CpuData,       ///< the guest wrote over the previous size after the GPU did
        Count,
    };

    /// The previous size of a new image, when it holds the newest GPU contents at its address.
    /// JoinImages helper; empty when the contents have to be uploaded.
    [[nodiscard]] ImageId FindPreviousSize(const ImageInfo& info, GPUVAddr gpu_addr);

    /// Deletes the older sizes at a new image's address that hold no GPU contents and were not
    /// used this frame or the previous one. JoinImages helper.
    void RetireStaleSizes(const Image& new_image);

    [[nodiscard]] bool UsedSinceLastFrame(const ImageBase& image) const noexcept {
        return lru_cache.Tick(image.lru_index) + 1 >= frame_tick;
    }

    /// gpu_profile only: counts image creations and deletions per guest address and logs, every
    /// few hundred frames, which addresses keep being recreated and why they were deleted.
    void NoteImageCreated(const Image& image);
    void NoteImageDeleted(const Image& image, ImageDeleteReason reason);
    void ReportImageChurn();

    /// gpu_profile only: each time the live images grow by another step, logs what holds the
    /// memory, grouped by format and size, with how long ago each group was last used.
    void ReportLiveImages();

    /// Host memory an image takes, as the cache accounts it.
    [[nodiscard]] u64 HostSizeBytes(const ImageBase& image) const noexcept;

    /// Remove image views references from the cache
    void RemoveImageViewReferences(std::span<const ImageViewId> removed_views);

    /// After RemoveImageViewReferences: the descriptor tables resolve again what may have changed.
    void InvalidateImageTables();

    /// Remove framebuffers using the given image views from the cache
    void RemoveFramebuffers(std::span<const ImageViewId> removed_views);

    /// Mark an image as modified from the GPU
    void MarkModification(ImageBase& image) noexcept;

    /// read_images_kept: queues a download of an image the CPU reads, after a GPU write to it.
    void QueueReadImageDownload(ImageId image_id);

    /// Whether a download of the image is queued or on its way and has not landed.
    [[nodiscard]] bool HasPendingDownload(ImageId image_id) const;

    /// Forgets the image's queued downloads; one already committed keeps its place in the staging
    /// buffer and is skipped when its fence releases.
    void DropPendingDownloads(ImageId image_id);

    /// tiny_reads_exact: logs what landed in guest memory for a target of a few texels.
    void LogTinyReadback(const ImageBase& image, std::span<const u8> texels, bool waited);

    /// Synchronize image aliases, copying data if needed
    void SynchronizeAliases(ImageId image_id);

    /// Prepare an image view to be used
    void PrepareImageView(ImageViewId image_view_id, bool is_modification, bool invalidate);

    /// Execute copies from one image to the other, even if they are incompatible
    void CopyImage(ImageId dst_id, ImageId src_id, std::vector<ImageCopy> copies);

    /// Bind an image view as render target, downloading resources preemtively if needed
    void BindRenderTarget(ImageViewId* old_id, ImageViewId new_id);

    /// Create a render target from a given image and image view parameters
    [[nodiscard]] std::pair<FramebufferId, ImageViewId> RenderTargetFromImage(
        ImageId, const ImageViewInfo& view_info);

    /// Returns true if the current clear parameters clear the whole image of a given image view
    [[nodiscard]] bool IsFullClear(ImageViewId id);

    [[nodiscard]] std::pair<u32, u32> PrepareDmaImage(ImageId dst_id, GPUVAddr base_addr,
                                                      bool mark_as_modified);

    bool ImageCanRescale(ImageBase& image);
    void InvalidateScale(Image& image);
    /// Drops every view of the image and the framebuffers using them; they are made again on
    /// next use, from the image's current resource.
    void ReleaseImageViews(Image& image);
    /// Before the image is drawn to, or written by a shader: a backend that made it only to be
    /// sampled makes it a full one now, and its views go.
    void AllowTargets(ImageId image_id);
    /// Moves images the GC kept in sparse heaps into fuller ones, within the runtime's budget.
    void CompactSparseHeaps();

    /// Drops an image the GC chose. saved: its contents went to the guest's memory just before.
    void EvictUnused(ImageId image_id, bool saved);

    /// TextureGcPolicy::save_age: images the GPU wrote and nobody used for `age` frames.
    void SaveUnusedTargets(u64 age, u64 budget_us);
    bool ScaleUp(Image& image);
    bool ScaleDown(Image& image);
    u64 GetScaledImageSizeBytes(const ImageBase& image);

    void QueueAsyncDecode(Image& image, ImageId image_id);
    void TickAsyncDecode();

    void QueueAsyncUnswizzle(Image& image, ImageId image_id);
    void TickAsyncUnswizzle();

    /// Gives back the upload scratch that grew for large images once none came for
    /// scratch_release_seconds (TickFrame).
    void ReleaseIdleScratch();

    Runtime& runtime;

    Tegra::MaxwellDeviceMemoryManager& device_memory;
    std::deque<TextureCacheGPUMap> gpu_page_table_storage;

    RenderTargets render_targets;
    u64 render_targets_serial = 0;
    u32 rt_active_mask = 0;
    std::array<ImageId, 8> rt_image_id{};
    ImageId rt_depth_image_id{};
    u64 texture_bindings_serial = 0;
    u64 graphics_table_generation = 0;
    u64 binding_epoch = 0;
    /// The attachments prepared by the last UpdateRenderTargets, under RenderTargetEarlyOut: preparing
    /// them again is a no-op while binding_epoch and frame_tick stay the same.
    bool rt_prepared_valid = false;
    u64 rt_prepared_epoch = 0;
    u64 rt_prepared_frame = 0;
    const void* rt_prepared_engine = nullptr;
    u64 last_feedback_loop_serial = 0;
    u64 last_feedback_texture_serial = 0;
    bool last_feedback_loop_result = false;
    FramebufferId last_framebuffer_id{};
    u64 last_framebuffer_serial = 0;

    ::Common::unordered_map<RenderTargets, FramebufferId> framebuffers;
    /// Views some framebuffer was made of, with TextureViewUsers(): most images never were.
    std::unordered_set<u32> framebuffer_views;
    ::Common::unordered_map<u64, std::vector<ImageMapId>, Common::IdentityHash<u64>> page_table;
    ::Common::unordered_map<ImageId, boost::container::small_vector<ImageViewId, 16>> sparse_views;

    DAddr virtual_invalid_space{};

    bool has_deleted_images = false;
    bool creating_target = false; ///< the image looked for is to be drawn to or written
    u64 target_upgrades = 0;      ///< images AllowTargets replaced, dropping their views
    bool is_rescaling = false;
    u64 total_used_memory = 0;
    u64 minimum_memory;
    u64 expected_memory;
    u64 critical_memory;
    size_t gpu_unswizzle_maxsize = 0;
    size_t swizzle_chunk_size = 0;
    u32 swizzle_slices_per_batch = 0;

    struct BufferDownload {
        GPUVAddr address;
        size_t size;
    };

    struct PendingDownload {
        bool is_swizzle;
        size_t async_buffer_id;
        Common::SlotId object_id;
        /// The image was deleted after its download was committed: its slot may hold another
        /// image now. The aligned bytes it took in the staging buffer, so the offsets still add up.
        bool dropped{};
        size_t dropped_bytes{};
        /// Queued by read_images_kept: its write-back is timed.
        bool kept{};
        /// Taken at commit: the image may be deleted, and its slot reused, before the fence.
        GPUVAddr gpu_addr{};
        DAddr cpu_addr{};
        ImageInfo info{};
        u32 size{};
        bool sparse{};
    };

    /// Writes an image's pixels back to guest memory. The bound channel may belong to another
    /// address space (an applet's), so a contiguous image goes by its device address.
    void WriteBack(GPUVAddr gpu_addr, DAddr cpu_addr, bool sparse, const ImageInfo& info,
                   std::span<const BufferImageCopy> copies, std::span<const u8> memory);
    void WriteBack(const ImageBase& image, std::span<const BufferImageCopy> copies,
                   std::span<const u8> memory);

    Common::SlotVector<Image> slot_images;
    Common::SlotVector<ImageMapView> slot_map_views;
    Common::SlotVector<ImageView> slot_image_views;
    Common::SlotVector<ImageAlloc> slot_image_allocs;
    Common::SlotVector<Sampler> slot_samplers;
    Common::SlotVector<Framebuffer> slot_framebuffers;
    Common::SlotVector<BufferDownload> slot_buffer_downloads;

    // TODO: This data structure is not optimal and it should be reworked

    std::vector<PendingDownload> uncommitted_downloads;
    std::deque<std::vector<PendingDownload>> committed_downloads;
    std::vector<AsyncBuffer> uncommitted_async_buffers;
    std::deque<std::vector<AsyncBuffer>> async_buffers;
    std::deque<AsyncBuffer> async_buffers_death_ring;

    struct LRUItemParams {
        using ObjectType = ImageId;
        using TickType = u64;
    };
    Common::LeastRecentlyUsedCache<LRUItemParams> lru_cache;

 #ifdef YUZU_LEGACY
    static constexpr size_t TICKS_TO_DESTROY = 6;
 #else
    static constexpr size_t TICKS_TO_DESTROY = 8;
#endif
    DelayedDestructionRing<Image, TICKS_TO_DESTROY> sentenced_images;
    DelayedDestructionRing<ImageView, TICKS_TO_DESTROY> sentenced_image_view;
    DelayedDestructionRing<Framebuffer, TICKS_TO_DESTROY> sentenced_framebuffers;

    ::Common::unordered_map<GPUVAddr, ImageAllocId> image_allocs_table;

    Common::ScratchBuffer<u8> swizzle_data_buffer;
    Common::ScratchBuffer<u8> unswizzle_data_buffer;
    /// astc_scan_direct: where guest memory holds the image being scanned.
    std::vector<Common::Permafrost::HostRange> scan_runs;
    std::vector<std::span<const u8>> scan_pieces;
    /// texture_read_split: the copies of a texture read.
    std::vector<Core::DeviceCopyRun> read_runs;

    u64 modification_tick = 0;
    u64 frame_tick = 0;
    FramebufferLookup last_framebuffer_lookup;
    bool logged_read_image_kept{};

    /// CPU reads of images the CPU had read before (no flush: they read what the last download
    /// left in guest memory), by image, logged every 30 s: how often a game reads them again and
    /// which bytes, to tell an image it keeps reading from one it read once.
    struct RepeatReadStats {
        DAddr cpu_addr{};
        VideoCore::Surface::PixelFormat format{};
        u32 width{};
        u32 height{};
        u64 bytes{};
        u64 reads{};
        u64 min_offset{};
        u64 max_end{};
        u64 total_reads{};
        /// Reads of this window answered with the page read instead of the whole image, so the next
        /// read of another page is seen too (PAGE_PROBES at most).
        u32 page_probes{};
    };
    static constexpr u32 PAGE_PROBES = 64;
    static constexpr size_t MAX_REPEAT_READ_IMAGES = 8;
    std::array<RepeatReadStats, MAX_REPEAT_READ_IMAGES> repeat_reads{};
    size_t repeat_read_images{};
    u64 repeat_reads_other{};
    std::chrono::steady_clock::time_point repeat_reads_logged{};
    /// Returns whether this read should be answered with its page only (a page probe).
    bool NoteRepeatRead(const ImageBase& image, DAddr cpu_addr, u64 size);
    void LogRepeatReads();
    TinyReadbackLog tiny_readbacks;
    /// tiny_reads_exact: targets of a few texels the guest reads every frame, not waited for.
    RecurrentReads recurrent_tiny_reads;
    u64 replaced_resized_images = 0;
    u64 reclaimed_overlaps = 0;
    std::array<u64, 6> diag_join{};
    std::array<u64, 4> diag_gc{};
    /// Readbacks per frame the sparse heap pass may start for render targets it evicts.
    static constexpr size_t SPARSE_GC_DOWNLOADS = 2;
    /// Frames a walk of the texture GC rests for after a round with nothing to evict: half a second.
    static constexpr u32 GC_REST_FRAMES = 15;
    /// Where each walk of the texture GC goes on in the next frame.
    GcWalk gc_sparse_walk;
    GcWalk gc_walk;
    GcWalk gc_aggressive_walk;
    GcWalk gc_saves_walk;
    GcSaves<ImageId> gc_saves;
    struct {
        u64 saved, saved_bytes, covered, covered_bytes, us;
    } diag_saves{};
    u64 diag_sparse_evicted = 0;
    /// An image the GC evicted that the guest asks for again soon after is a reload: its
    /// upload is paid twice. Counts and bytes measure what a smarter eviction order could save.
    static constexpr u64 GC_RELOAD_WINDOW = 600;
    std::unordered_map<GPUVAddr, u64> gc_evicted_at; ///< address -> frame it was evicted
    std::array<u64, 2> diag_reload{};
    u64 diag_large_kept = 0; ///< GC visits that kept an image for gc_large_keep_frames
    u64 diag_reload_kept = 0; ///< GC visits that kept an image for gc_reload_keep_frames

    struct ChurnAddress {
        u32 creates = 0;
        u32 deletes = 0;
        u32 young_deletes = 0; ///< deleted within two frames of being created
        ImageInfo info{};
        ImageDeleteReason last_reason = ImageDeleteReason::Count;
        bool gpu_modified = false;
    };
    static constexpr size_t NUM_DELETE_REASONS = static_cast<size_t>(ImageDeleteReason::Count);
    std::unordered_map<GPUVAddr, ChurnAddress> churn_addresses;
    std::array<u32, NUM_DELETE_REASONS> churn_deletes{};
    std::array<u32, NUM_DELETE_REASONS> churn_young_deletes{};
    std::array<u64, NUM_DELETE_REASONS> churn_deleted_bytes{};
    static constexpr size_t NUM_INHERIT_FALLBACKS = static_cast<size_t>(InheritFallback::Count);
    u32 churn_inherited = 0;
    std::array<u32, NUM_INHERIT_FALLBACKS> churn_inherit_fallbacks{};
    u64 churn_window_start = 0;
    u64 live_report_bytes = 0;

    std::vector<std::unique_ptr<AsyncDecodeContext>> async_decodes;
    /// Input buffers of finished asynchronous decodes, reused so a large image's blocks are not
    /// zero-filled and first touched on the GPU thread at every reload.
    std::vector<std::vector<u8>> async_decode_inputs;
    /// When the upload scratch last served a large image, for ReleaseIdleScratch.
    std::chrono::steady_clock::time_point scratch_large_use{};
    /// Chunk buffers of streamed decodes, shared by all of them so each reload reuses memory
    /// already touched (the TextureDecoder thread takes, the GPU thread gives back).
    std::mutex decode_chunk_mutex;
    std::vector<std::vector<u8>> decode_chunk_pool;
    /// The unswizzled blocks of the volume being decoded (TextureDecoder thread only).
    std::vector<u8> async_unswizzle_scratch;
    /// Hash of the guest bytes each streamed image was last decoded from: a refresh with the same
    /// bytes uploads nothing (GPU thread only).
    std::vector<std::pair<ImageId, u64>> async_decode_hashes;
    /// Streamed decodes finished, found unchanged, cancelled, and refreshes put off (diagnostics).
    std::array<u32, 4> async_decode_stats{};
    /// After everything its tasks use, so it stops before they are destroyed.
    Common::ThreadWorker texture_decode_worker{1, "TextureDecoder", {},
                                               Common::ThreadPlacement::Efficiency};

    std::deque<PendingUnswizzle> unswizzle_queue;
    u8 current_unswizzle_frame;

    // Join caching
    boost::container::small_vector<ImageId, 4> join_overlap_ids;
    ::Common::unordered_set<ImageId> join_overlaps_found;
    boost::container::small_vector<ImageId, 4> join_left_aliased_ids;
    boost::container::small_vector<ImageId, 4> join_right_aliased_ids;
    ::Common::unordered_set<ImageId> join_ignore_textures;
    boost::container::small_vector<ImageId, 4> join_bad_overlap_ids;
    boost::container::small_vector<ImageId, 4> join_superseded_ids;
    struct JoinCopy {
        bool is_alias;
        ImageId id;
    };
    boost::container::small_vector<JoinCopy, 4> join_copies_to_do;
    ::Common::unordered_map<ImageId, size_t> join_alias_indices;
};

} // namespace VideoCommon
