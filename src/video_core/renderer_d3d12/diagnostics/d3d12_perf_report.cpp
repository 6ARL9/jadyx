// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <intrin.h>
#include <windows.h>
#include <psapi.h>

#include "common/host_stalls.h"
#include "common/storage_trace.h"
#include "common/logging.h"
#include "common/permafrost.h"
#include "common/thread_cpu_time.h"
#include "core/arm/cpu_profile.h"
#include "common/windows/cpu_pin.h"
#include "common/windows/timed_wait_profile.h"
#include "dynarmic/interface/jit_profile.h"
#include "video_core/cpu_write_queue.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_d3d12/d3d12_draw_metrics.h"
#include "video_core/renderer_d3d12/renderer_d3d12.h"

// Frame pacing statistics and the periodic performance reports in the log.

namespace D3D12 {

void RendererD3D12::RecordPacing(double wait_ms, double present_ms) {
    device.LogDebugMessages();
    constexpr u32 PACING_WINDOW = PacingStats::WINDOW;
    constexpr double HITCH_MS = 1000.0 / 60.0 * 1.5;
    const auto now = std::chrono::steady_clock::now();
    if (pacing.last_composite != std::chrono::steady_clock::time_point{}) {
        const double interval =
            std::chrono::duration<double, std::milli>(now - pacing.last_composite).count();
        pacing.intervals_ms[pacing.frames++] = interval;
        ++performance_overlay.frames;
        performance_overlay.last_frame_ms = interval;
        performance_overlay.max_frame_ms = std::max(performance_overlay.max_frame_ms, interval);
        pacing.total_ms += interval;
        pacing.max_interval_ms = std::max(pacing.max_interval_ms, interval);
        pacing.hitches += interval > HITCH_MS ? 1 : 0;
        pacing.max_wait_ms = std::max(pacing.max_wait_ms, wait_ms);
        pacing.max_present_ms = std::max(pacing.max_present_ms, present_ms);
        ReportPerf(interval);
        rasterizer.BottleneckHunt().FrameEnd(interval);
        rasterizer.DiagnosticsFrameEnd(interval);
    } else {
        perf_frame = VideoCore::Perf::Read();
        perf_window = perf_frame;
    }
    pacing.last_composite = now;
    if (pacing.frames == PACING_WINDOW) {
        // Nearest-rank percentiles over presented intervals. Sort once per window, with no
        // allocation or extra clocks per frame. p99 exposes hitches hidden by the mean.
        auto sorted = pacing.intervals_ms;
        std::sort(sorted.begin(), sorted.end());
        const auto percentile = [&](u32 percent) {
            return sorted[(PACING_WINDOW * percent + 99) / 100 - 1];
        };
        LOG_INFO(Render,
                 "D3D12 pacing: {} frames, avg {:.2f} ms, max {:.2f} ms, {} hitches; max wait "
                 "{:.2f} ms, max record+present {:.2f} ms",
                 pacing.frames, pacing.total_ms / pacing.frames, pacing.max_interval_ms,
                 pacing.hitches, pacing.max_wait_ms, pacing.max_present_ms);
        LOG_INFO(Render, "D3D12 frame times: {:.2f} FPS, p50 {:.2f} ms, p95 {:.2f} ms, "
                         "p99 {:.2f} ms ({} presented intervals)",
                 1000.0 * pacing.frames / pacing.total_ms, percentile(50), percentile(95),
                 percentile(99), pacing.frames);
        ReportPerfWindow(pacing.frames, pacing.total_ms);
        ReportHitchWindow(pacing.frames);
        pacing = PacingStats{.last_composite = now};
    }
}

namespace {

using VideoCore::Perf::Counter;

/// The change of every counter between two snapshots.
VideoCore::Perf::Snapshot Delta(const VideoCore::Perf::Snapshot& now,
                                const VideoCore::Perf::Snapshot& before) {
    VideoCore::Perf::Snapshot delta{};
    for (size_t i = 0; i < delta.size(); ++i) {
        delta[i] = now[i] - before[i];
    }
    return delta;
}

double Ms(const VideoCore::Perf::Snapshot& delta, Counter counter) {
    return static_cast<double>(VideoCore::Perf::Get(delta, counter)) / 1000.0;
}

/// Counters published on scope exit, potentially crossing presentation boundaries. Nested
/// scopes can overlap (e.g. resource creation inside a frontend/flush). The subtraction is
/// only a residual estimate, not an exclusive breakdown of the presented interval.
std::string DescribePerf(const VideoCore::Perf::Snapshot& d, double interval_ms) {
    const double idle = Ms(d, Counter::GpuThreadIdleUs);
    const double fence = Ms(d, Counter::FenceWaitUs);
    const double pipelines = Ms(d, Counter::PipelineStallUs);
    const double flushes = Ms(d, Counter::GpuThreadFlushUs);
    const double creates = Ms(d, Counter::ResourceCreateUs);
    const double decodes = Ms(d, Counter::TextureDecodeUs);
    const double work =
        std::max(0.0, interval_ms - idle - fence - pipelines - flushes - creates - decodes);
    const auto get = [&d](Counter counter) { return VideoCore::Perf::Get(d, counter); };
    return fmt::format(
        "GPU thread: idle {:.1f} ms, fence waits {} ({:.1f} ms), pipeline stalls {} ({:.1f} ms), "
        "guest flushes {} ({:.1f} ms), new resources {} ({:.1f} ms; cached buffers {}, {} placed; "
        "images {}), CPU texture decode {:.1f} ms, "
        "residual estimate {:.1f} ms (scopes may overlap) | GPU busy {:.1f} ms, {} submits | {} draws, {} dispatches | "
        "uploads {} ({:.2f} MiB, {} GPU-decoded; ASTC timed {}, {:.1f} ms GPU, {} bands in {} "
        "batches), downloads {} ({:.2f} MiB) | staging: {} "
        "dedicated ({:.2f} MiB), {} ring waits | texture replays {} ({} mismatched)",
        idle, get(Counter::FenceWaits), fence, get(Counter::PipelineStalls), pipelines,
        get(Counter::GpuThreadFlushes), flushes, get(Counter::ResourcesCreated), creates,
        get(Counter::BufferCacheCreates), get(Counter::BufferCachePlaced),
        get(Counter::ImagesCreated), decodes, work,
        Ms(d, Counter::GpuBusyUs), get(Counter::Submits), get(Counter::Draws),
        get(Counter::Dispatches), get(Counter::TextureUploads),
        static_cast<double>(get(Counter::TextureUploadBytes)) / (1024.0 * 1024.0),
        get(Counter::TextureGpuDecodes), get(Counter::AstcGpuSections),
        Ms(d, Counter::AstcGpuSectionUs), get(Counter::AstcBatchBands),
        get(Counter::AstcBatches), get(Counter::TextureDownloads),
        static_cast<double>(get(Counter::TextureDownloadBytes)) / (1024.0 * 1024.0),
        get(Counter::StagingDedicated),
        static_cast<double>(get(Counter::StagingDedicatedBytes)) / (1024.0 * 1024.0),
        get(Counter::StagingStreamWaits), get(Counter::TextureReplays),
        get(Counter::TextureReplayMismatches));
}

/// Where the GPU thread's draws spend their time (per draw, in microseconds), what is left outside
/// draws, clears and dispatches (Maxwell methods, macros, DMA, presenting), and how long the guest
/// waited for the GPU to signal its fences.
std::string DescribeDrawCosts(const VideoCore::Perf::Snapshot& d, double interval_ms) {
    if (!VideoCore::Perf::DetailedGpuProfileEnabled()) {
        return "detailed per-draw profiling off (boot.cfg gpu_profile=1 enables it)";
    }
    const auto get = [&d](Counter counter) { return VideoCore::Perf::Get(d, counter); };
    const u64 draws = std::max<u64>(1, get(Counter::Draws));
    const auto per_draw = [&](Counter counter) {
        return static_cast<double>(get(counter)) / 1000.0 / static_cast<double>(draws);
    };
    const auto ns_ms = [&](Counter counter) { return static_cast<double>(get(counter)) / 1e6; };
    const double draw_ms = ns_ms(Counter::DrawNs);
    const double clear_ms = ns_ms(Counter::ClearNs);
    const double dispatch_ms = ns_ms(Counter::DispatchNs);
    const double submit_ms = ns_ms(Counter::SubmitListNs);
    const double view_total_ms = ns_ms(Counter::TextureCacheViewCreateNs);
    const double view_setup_ms = ns_ms(Counter::TextureCacheViewSetupNs);
    const double view_reinterpret_ms = ns_ms(Counter::TextureCacheViewReinterpretNs);
    const double view_srv_ms = ns_ms(Counter::TextureCacheViewSrvNs);
    const double view_attachment_ms = ns_ms(Counter::TextureCacheViewAttachmentNs);
    const double view_slot_insert_ms = ns_ms(Counter::TextureCacheViewSlotInsertNs);
    const double view_slot_grow_ms = ns_ms(Counter::TextureCacheViewSlotGrowNs);
    const double view_slot_clock_ms = ns_ms(Counter::TextureCacheViewSlotClockNs);
    const double view_slot_free_ms = ns_ms(Counter::TextureCacheViewSlotFreeNs);
    const double view_slot_construct_ms = ns_ms(Counter::TextureCacheViewSlotConstructNs);
    const double view_slot_bit_ms = ns_ms(Counter::TextureCacheViewSlotBitNs);
    const double view_index_ms = ns_ms(Counter::TextureCacheViewIndexNs);
    const double view_base_ms = ns_ms(Counter::TextureCacheViewBaseNs);
    const double view_compatibility_ms = ns_ms(Counter::TextureCacheViewCompatibilityNs);
    const double view_placement_ms = std::max(
        0.0, view_slot_insert_ms + view_slot_grow_ms - view_base_ms - view_setup_ms -
                 view_reinterpret_ms - view_srv_ms - view_attachment_ms);
    const double submit_overhead = std::max(0.0, submit_ms - draw_ms - clear_ms - dispatch_ms);
    const double outside = std::max(0.0, interval_ms - Ms(d, Counter::GpuThreadIdleUs) -
                                             Ms(d, Counter::FenceWaitUs) -
                                             Ms(d, Counter::GpuThreadFlushUs) - draw_ms -
                                             clear_ms - dispatch_ms);
    return fmt::format(
        "draws {:.1f} ms ({:.1f} us each: textures {:.1f}, buffers {:.1f}, descriptors {:.1f}, "
        "targets {:.1f} [update {:.1f}, feedback {:.1f}, framebuffer {:.1f}, transitions {:.1f}], "
        "samplers {:.1f}, record {:.1f}), clears {:.1f} ms, dispatches {:.1f} ms, "
        "outside them {:.1f} ms | pipeline fast path {} hits / {} misses, {} key reuses ({} "
        "mismatched) | CBV {} ({:.1f} ms: "
        "{} streamed ({} reused), {} persistent, {} null; {} root, {} root clamped), view copies {} "
        "({:.1f} ms), tables {} reused of {}, stage views {} reused / {} resolved, "
        "attachments kept {} | guest waited for "
        "the GPU {} times ({:.1f} ms in all), syncpoints signalled {} at once and after the GPU "
        "{} (buffer downloads {}, image downloads {}, query flushes {}, operations {}, earlier "
        "fences {}) | commands: {} submit lists {:.1f} ms ({:.1f} ms "
        "outside draw/clear/dispatch), {} ticks {:.1f} ms, {} invalidations {:.1f} ms | uploads: "
        "{} maps {:.1f} ms, {} repacks {:.1f} ms, {} copies {:.1f} ms | texture cache: "
        "{} finds {:.1f} ms, {} inserts {:.1f} ms (overlap {:.1f}, image {:.1f}, ASTC scan {:.1f}, refresh "
        "{:.1f}, register {:.1f}), {} views {:.1f} ms [setup {:.1f}, reinterpret {:.1f}, "
        "base {:.1f} (compat {:.1f}), SRV {:.1f}, attachments {:.1f}, slot {:.1f}, "
        "grow {} / {:.1f}, placement {:.1f} [clock {:.1f}, free {:.1f}, construct {:.1f}, bit "
        "{:.1f}], index {:.1f}], "
        "staging {:.1f}, unswizzle {:.1f}, "
        "backend {:.1f} ms | DMA: "
        "puller {} / {:.1f} ms, macros {} / {:.1f} ms, Maxwell {} / {:.1f} ms, compute {} / "
        "{:.1f} ms, copies {} / {:.1f} ms, other {} / {:.1f} ms, header flushes {} done, {} "
        "skipped | Maxwell dirty: {} changed, "
        "{} identical skipped | index rewrites: {} new, {} reused, {} rechecked, {:.1f} ms | "
        "CB_DATA blocks: {} ({} words) | blit uploads skipped: {} ({} KiB, {} put back) | "
        "semaphore writes: {} superseded, {} fences held back for order",
        draw_ms, per_draw(Counter::DrawNs), per_draw(Counter::DrawTexturesNs),
        per_draw(Counter::DrawBuffersNs), per_draw(Counter::DrawDescriptorsNs),
        per_draw(Counter::DrawTargetsNs), per_draw(Counter::DrawUpdateTargetsNs),
        per_draw(Counter::DrawFeedbackNs), per_draw(Counter::DrawFramebufferNs),
        per_draw(Counter::DrawImageTransitionsNs), per_draw(Counter::DrawSamplersNs),
        per_draw(Counter::DrawRecordNs), clear_ms, dispatch_ms, outside,
        get(Counter::PipelineFastHits), get(Counter::PipelineFastMisses),
        get(Counter::PipelineKeyReuses), get(Counter::PipelineKeyMismatches),
        get(Counter::CbvCreates), ns_ms(Counter::CbvCreateNs), get(Counter::CbvStreamed),
        get(Counter::CbvReused), get(Counter::CbvPersistent), get(Counter::CbvNull),
        get(Counter::CbvRoot),
        get(Counter::CbvRootClamped), get(Counter::ViewCopies),
        ns_ms(Counter::ViewCopyNs), get(Counter::DescriptorTableReuses),
        get(Counter::DescriptorTables),
        get(Counter::StageViewReuses), get(Counter::StageViewMisses),
        get(Counter::RenderTargetEarlyOuts),
        get(Counter::GuestGpuWaits), Ms(d, Counter::GuestGpuWaitUs),
        get(Counter::SyncpointsEarly),
        get(Counter::SyncpointsAfterBufferDownloads) + get(Counter::SyncpointsAfterTextureDownloads) +
            get(Counter::SyncpointsAfterQueryFlushes) + get(Counter::SyncpointsAfterOperations) +
            get(Counter::SyncpointsAfterQueuedFences),
        get(Counter::SyncpointsAfterBufferDownloads), get(Counter::SyncpointsAfterTextureDownloads),
        get(Counter::SyncpointsAfterQueryFlushes), get(Counter::SyncpointsAfterOperations),
        get(Counter::SyncpointsAfterQueuedFences), get(Counter::SubmitLists),
        submit_ms, submit_overhead, get(Counter::GpuTicks), ns_ms(Counter::GpuTickNs),
        get(Counter::CacheInvalidations), ns_ms(Counter::CacheInvalidationNs),
        get(Counter::TextureUploadMaps), ns_ms(Counter::TextureUploadMapNs),
        get(Counter::TextureUploadRepacks), ns_ms(Counter::TextureUploadRepackNs),
        get(Counter::TextureUploadCopies), ns_ms(Counter::TextureUploadRecordNs),
        get(Counter::TextureCacheFinds), ns_ms(Counter::TextureCacheFindNs),
        get(Counter::TextureCacheInserts), ns_ms(Counter::TextureCacheInsertNs),
        ns_ms(Counter::TextureCacheOverlapNs), ns_ms(Counter::TextureCacheImageCreateNs),
        ns_ms(Counter::TextureCacheAstcScanNs),
        ns_ms(Counter::TextureCacheRefreshNs), ns_ms(Counter::TextureCacheRegisterNs),
        get(Counter::TextureCacheViewsCreated), view_total_ms, view_setup_ms, view_reinterpret_ms,
        view_base_ms, view_compatibility_ms, view_srv_ms, view_attachment_ms, view_slot_insert_ms,
        get(Counter::TextureCacheViewSlotGrows), view_slot_grow_ms, view_placement_ms,
        view_slot_clock_ms, view_slot_free_ms, view_slot_construct_ms, view_slot_bit_ms,
        view_index_ms,
        ns_ms(Counter::TextureCacheStagingNs), ns_ms(Counter::TextureCacheUnswizzleNs),
        ns_ms(Counter::TextureCacheBackendUploadNs),
        get(Counter::DmaPullerCalls), ns_ms(Counter::DmaPullerNs), get(Counter::DmaMacroCalls),
        ns_ms(Counter::DmaMacroNs), get(Counter::DmaMaxwellCalls), ns_ms(Counter::DmaMaxwellNs),
        get(Counter::DmaComputeCalls), ns_ms(Counter::DmaComputeNs), get(Counter::DmaCopyCalls),
        ns_ms(Counter::DmaCopyNs), get(Counter::DmaOtherCalls), ns_ms(Counter::DmaOtherNs),
        get(Counter::DmaHeaderFlushes), get(Counter::DmaHeaderFlushesSkipped),
        get(Counter::MaxwellDirtyChanged), get(Counter::MaxwellDirtyUnchanged),
        get(Counter::IndexRewrites), get(Counter::IndexRewriteReuses),
        get(Counter::IndexRewriteRechecks), ns_ms(Counter::IndexRewriteNs),
        get(Counter::ConstBufferRuns), get(Counter::ConstBufferRunWords),
        get(Counter::BlitUploadsSkipped), get(Counter::BlitUploadBytesSkipped) / 1024,
        get(Counter::BlitDiscardsRestored), get(Counter::SemaphoreWritesSuperseded),
        get(Counter::SemaphoreWritesHeldBack));
}

/// gpu_profile_every: what a draw costs, from the frames whose phases were timed.
std::string DescribeSampledDraws(const VideoCore::Perf::Snapshot& d) {
    const auto get = [&d](Counter counter) { return VideoCore::Perf::Get(d, counter); };
    const double draws = static_cast<double>(std::max<u64>(1, get(Counter::SampledDraws)));
    const double frames = static_cast<double>(std::max<u64>(1, get(Counter::SampledFrames)));
    const auto per_draw = [&](Counter counter) {
        return static_cast<double>(get(counter)) / 1000.0 / draws;
    };
    const auto per_frame = [&](Counter counter) {
        return static_cast<double>(get(counter)) / 1e6 / frames;
    };
    return fmt::format(
        "{} frames timed, {:.0f} draws and {:.1f} ms each, idle {:.1f} ms | a draw {:.2f} us: "
        "textures {:.2f}, buffers {:.2f}, descriptors {:.2f}, targets {:.2f} [update {:.2f}, "
        "feedback {:.2f}, framebuffer {:.2f}, transitions {:.2f}], samplers {:.2f}, record {:.2f} "
        "| a frame: draws {:.1f} ms, clears {:.1f}, dispatches {:.1f}, command lists {:.1f} with "
        "them, ticks {:.1f}",
        get(Counter::SampledFrames), draws / frames,
        static_cast<double>(get(Counter::SampledFrameUs)) / 1000.0 / frames,
        static_cast<double>(get(Counter::SampledIdleUs)) / 1000.0 / frames,
        per_draw(Counter::DrawNs), per_draw(Counter::DrawTexturesNs),
        per_draw(Counter::DrawBuffersNs), per_draw(Counter::DrawDescriptorsNs),
        per_draw(Counter::DrawTargetsNs), per_draw(Counter::DrawUpdateTargetsNs),
        per_draw(Counter::DrawFeedbackNs), per_draw(Counter::DrawFramebufferNs),
        per_draw(Counter::DrawImageTransitionsNs), per_draw(Counter::DrawSamplersNs),
        per_draw(Counter::DrawRecordNs), per_frame(Counter::DrawNs), per_frame(Counter::ClearNs),
        per_frame(Counter::DispatchNs), per_frame(Counter::SubmitListNs),
        per_frame(Counter::GpuTickNs));
}

std::string DescribeGuestWaitSites() {
    const auto sites = VideoCore::Perf::TakeGuestWaitSites();
    std::array<size_t, VideoCore::Perf::NUM_GUEST_SYNCPOINTS> order{};
    std::iota(order.begin(), order.end(), 0);
    std::ranges::sort(order, [&sites](size_t left, size_t right) {
        return sites[left].total_us > sites[right].total_us;
    });
    std::string result;
    size_t emitted{};
    for (const size_t id : order) {
        if (sites[id].count == 0 || emitted == 6) {
            break;
        }
        if (!result.empty()) {
            result += "; ";
        }
        result += fmt::format("id {}: {} waits, {:.1f} ms total, {:.1f} ms max", id,
                              sites[id].count, static_cast<double>(sites[id].total_us) / 1000.0,
                              static_cast<double>(sites[id].max_us) / 1000.0);
        ++emitted;
    }
    return result.empty() ? "none" : result;
}

/// Why the emulated cores left the JIT, with the supervisor calls that did it most.
std::string DescribeGuestExits(const VideoCore::Perf::Snapshot& d) {
    const auto get = [&d](Counter counter) { return VideoCore::Perf::Get(d, counter); };
    const auto svcs = VideoCore::Perf::TakeGuestSvcExits();
    std::array<size_t, VideoCore::Perf::NUM_GUEST_SVCS> order{};
    std::iota(order.begin(), order.end(), 0);
    std::ranges::sort(order, [&svcs](size_t left, size_t right) { return svcs[left] > svcs[right]; });
    std::string top;
    for (size_t index = 0; index < 5 && svcs[order[index]] != 0; ++index) {
        top += fmt::format("{}0x{:x} x{}", top.empty() ? "" : ", ", order[index], svcs[order[index]]);
    }
    return fmt::format("guest JIT runs ended {} times: {} supervisor calls ({}), {} interrupts, "
                       "{} code cache invalidations, {} data aborts",
                       get(Counter::GuestRunExits), get(Counter::GuestExitsSvc),
                       top.empty() ? "none" : top, get(Counter::GuestExitsInterrupt),
                       get(Counter::GuestExitsCacheInvalidation),
                       get(Counter::GuestExitsDataAbort));
}

std::string DescribeMacroProfiles() {
    auto profiles = VideoCore::Perf::TakeMacroProfiles();
    std::ranges::sort(profiles, [](const auto& left, const auto& right) {
        return left.total_ns - std::min(left.total_ns, left.nested_ns) >
               right.total_ns - std::min(right.total_ns, right.nested_ns);
    });
    std::string result;
    for (size_t index = 0; index < std::min<size_t>(profiles.size(), 6); ++index) {
        const auto& profile = profiles[index];
        const double exclusive_ms =
            static_cast<double>(profile.total_ns - std::min(profile.total_ns, profile.nested_ns)) /
            1e6;
        if (!result.empty()) {
            result += "; ";
        }
        result += fmt::format("m=0x{:x} h={:016x}: {} calls, {:.1f} ms exclusive, {:.1f} ms "
                              "nested, {:.2f} ms max",
                              profile.method, profile.hash, profile.count, exclusive_ms,
                              static_cast<double>(profile.nested_ns) / 1e6,
                              static_cast<double>(profile.max_ns) / 1e6);
    }
    return result.empty() ? "none" : result;
}

/// The frame chain over a window: frames the game queued, vsyncs (and those lost to a late one),
/// the VSyncThread waiting for the GPU thread, how long composites took to run after being
/// requested, and the game waiting for a free framebuffer.
std::string DescribeFrameChain(const VideoCore::Perf::Snapshot& d) {
    const auto get = [&d](Counter counter) { return VideoCore::Perf::Get(d, counter); };
    const auto average_ms = [&](Counter us, Counter count) {
        return get(count) != 0 ? Ms(d, us) / static_cast<double>(get(count)) : 0.0;
    };
    return fmt::format(
        "game queued {} frames | vsyncs {} ({} lost), {} with a new frame; waited for the GPU "
        "thread {:.1f} ms | composites {} ({:.1f} ms after the request on average, {} over a "
        "frame) | game waited for a free framebuffer {} times ({:.1f} ms) | forced {} swap "
        "intervals to one | emulated cores idle {:.1f} ms in all, woken {} times while "
        "spinning and {} after blocking | present frame waits: free {:.1f} ms, render {:.1f} ms, "
        "copy {:.1f} ms, {} over 1 ms; {} queued frames reused ({} would be) | vsync waits for "
        "the GPU thread cut at 2 ms {} times, {} full waits | game changed its swap interval {} "
        "times ({} frames of 3 paced at 2) | CPU writes queued without the cache locks {} ({} would be, {} mismatches, {} "
        "with the queue full), {} applied, {} GPU-modified meanwhile, {} taken at once with the "
        "locks free, {} pages opened to plain stores ({} closed again) | JIT load table: {} pages "
        "left after GPU writes, {} slow loads would be inline ({} mismatches), {} flushes of "
        "unmarked memory | display: {} presents, {} over 25 ms apart ({:.1f} ms past a vblank); "
        "DXGI showed {} images in {} vblanks | screen: {} black frames sampled, {} composites "
        "held, {} other images picked, {} GPU-drawn images replaced by guest memory, {} downloads "
        "of images the CPU reads ({:.1f} MiB, written back in {:.1f} ms; {} tiny reads waited)",
        get(Counter::GuestFramesQueued), get(Counter::Vsyncs), get(Counter::VsyncsLost),
        get(Counter::VsyncFrames), Ms(d, Counter::VsyncComposeWaitUs), get(Counter::Composites),
        average_ms(Counter::CompositeLatencyUs, Counter::Composites), get(Counter::CompositesLate),
        get(Counter::GuestDequeueWaits), Ms(d, Counter::GuestDequeueWaitUs),
        get(Counter::GuestSwapIntervalOverrides),
        Ms(d, Counter::GuestCoreIdleUs), get(Counter::GuestCoreWakesSpun),
        get(Counter::GuestCoreWakesBlocked), Ms(d, Counter::PresentFreeWaitUs),
        Ms(d, Counter::PresentRenderWaitUs), Ms(d, Counter::PresentCopyWaitUs),
        get(Counter::PresentWaitsLong), get(Counter::PresentsReplaced),
        get(Counter::PresentsWouldReplace), get(Counter::VsyncComposeWaitsCut),
        get(Counter::VsyncComposeWaitsFull), get(Counter::GuestSwapIntervalChanges), get(Counter::GuestSwapIntervalsHeld),
        get(Counter::CpuWritesDeferred), get(Counter::CpuWritesWouldDefer),
        get(Counter::CpuWriteDeferMismatches), get(Counter::CpuWriteQueueFull),
        get(Counter::CpuWritesDrained), get(Counter::CpuWritesLateGpu),
        get(Counter::CpuWritesTaken), get(Counter::CpuPagesOpened), get(Counter::CpuPagesClosed),
        get(Counter::JitReadPagesCleared), get(Counter::JitReadsWouldInline),
        get(Counter::JitReadMismatches), get(Counter::GpuFlushUnmarked),
        get(Counter::DisplayPresents), get(Counter::DisplayLatePresents),
        Ms(d, Counter::DisplayLateUs), get(Counter::DisplayShown), get(Counter::DisplayVblanks),
        get(Counter::BlackFrames), get(Counter::PresentHolds), get(Counter::PresentRepicks),
        get(Counter::GpuContentsReplaced), get(Counter::ReadImagesKept),
        static_cast<double>(get(Counter::ReadImagesKeptBytes)) / (1024.0 * 1024.0),
        static_cast<double>(get(Counter::ReadImagesKeptUs)) / 1000.0,
        get(Counter::TinyReadsWaited)) +
        " | " + DescribeGuestExits(d);
}

/// The largest share of a slow frame, in words.
const char* LikelyCause(const VideoCore::Perf::Snapshot& d, double interval_ms) {
    const std::array<std::pair<double, const char*>, 7> shares{{
        {Ms(d, Counter::GpuThreadIdleUs), "guest CPU (the GPU thread waited for work)"},
        {Ms(d, Counter::FenceWaitUs), "GPU (the GPU thread waited for the GPU)"},
        {Ms(d, Counter::PipelineStallUs), "pipeline builds"},
        {Ms(d, Counter::GpuThreadFlushUs), "guest reading back GPU memory"},
        {Ms(d, Counter::ResourceCreateUs), "creating resources"},
        {Ms(d, Counter::TextureDecodeUs), "decoding textures on the CPU"},
        {0.0, "recording draws / texture and buffer caches"},
    }};
    double accounted = 0.0;
    for (const auto& share : shares) {
        accounted += share.first;
    }
    const double other = std::max(0.0, interval_ms - accounted);
    const auto* best = &shares.back();
    double best_ms = other;
    for (const auto& share : shares) {
        if (share.first > best_ms) {
            best_ms = share.first;
            best = &share;
        }
    }
    return best->second;
}

/// Indexed by RendererD3D12::HitchCause.
constexpr std::array<const char*, 14> HITCH_CAUSE_NAMES{
    "pipeline builds",
    "JIT compilation (new guest code)",
    "game file reads",
    "cache garbage collection",
    "creating GPU resources",
    "decoding textures on the CPU",
    "guest reading back GPU memory",
    "GPU work (the GPU thread waited for the GPU)",
    "game CPU work (the GPU thread waited for the game)",
    "memory page faults",
    "GPU thread recording and caches",
    "game waiting for swapped memory",
    "game waiting for the GPU or a free framebuffer",
    "game inside one long system call or service request",
};

const char* HitchCauseName(size_t cause) {
    return cause < HITCH_CAUSE_NAMES.size() ? HITCH_CAUSE_NAMES[cause] : "unknown";
}

} // Anonymous namespace

RendererD3D12::HitchProbe::HostTotals RendererD3D12::ReadHostTotals() const {
    using Dynarmic::JitProfile::Phase;
    using Common::HostStalls::Counter;
    const auto compile = Dynarmic::JitProfile::Read(Phase::Compile);
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    const bool have_memory = K32GetProcessMemoryInfo(
        GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
    const Common::Permafrost::Stats swap = Common::Permafrost::GetStats();
    std::array<u64, 4> core_idle_us{};
    std::array<u64, 4> core_cycles{};
    const u64 idle_now_us = Common::HostStalls::NowUs();
    for (size_t core = 0; core < core_idle_us.size(); ++core) {
        core_idle_us[core] = Common::HostStalls::IdleUs(core, idle_now_us);
        core_cycles[core] = Common::ThreadCycles(
            Common::HostStalls::core_threads[core].load(std::memory_order_relaxed));
    }
    return {
        .jit_compiles = compile.calls,
        .jit_compile_ns = compile.ns,
        .jit_invalidations = Dynarmic::JitProfile::Read(Phase::Invalidate).calls,
        .file_reads = Common::HostStalls::Read(Counter::FileReads),
        .file_read_bytes = Common::HostStalls::Read(Counter::FileReadBytes),
        .file_read_us = Common::HostStalls::Read(Counter::FileReadUs),
        .page_faults = have_memory ? memory.PageFaultCount : hitch.host.page_faults,
        .working_set = have_memory ? memory.WorkingSetSize : hitch.host.working_set,
        .private_bytes = have_memory ? memory.PrivateUsage : hitch.host.private_bytes,
        .time_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count()),
        .tsc = __rdtsc(),
        .core_idle_us = core_idle_us,
        .core_cycles = core_cycles,
        .gpu_thread_cycles = Common::ThreadCycles(GetCurrentThread()),
        .swap_stall_us = swap.fault_stall_us,
        .swap_ins = swap.swap_ins,
        .swap_read_bytes = swap.read_bytes,
        .swap_fill_pauses = swap.fill_pauses,
        .swap_fill_pause_us = swap.fill_pause_us,
        .guest_commits = Common::HostStalls::Read(Counter::GuestCommits),
        .guest_commit_bytes = Common::HostStalls::Read(Counter::GuestCommitBytes),
        .guest_call_us = Common::HostStalls::Read(Counter::GuestCallUs),
        .guest_requests = Common::HostStalls::Read(Counter::GuestRequests),
        .guest_request_us = Common::HostStalls::Read(Counter::GuestRequestUs),
        .fs_requests = Common::HostStalls::Read(Counter::FsRequests),
        .fs_queue_us = Common::HostStalls::Read(Counter::FsQueueUs),
        .fs_handle_us = Common::HostStalls::Read(Counter::FsHandleUs),
        .fs_reads = Common::HostStalls::Read(Counter::FsReads),
        .fs_read_bytes = Common::HostStalls::Read(Counter::FsReadBytes),
        .fs_pace_us = Common::HostStalls::Read(Counter::FsPaceUs),
        .fs_decrypt_us = Common::HostStalls::Read(Counter::FsDecryptUs),
        .trim_released = Common::HostStalls::Read(Counter::TrimReleasedBytes),
        .trim_busy_us = Common::HostStalls::Read(Counter::TrimBusyUs),
    };
}

RendererD3D12::HitchProbe::HostTotals RendererD3D12::HostDelta(const HitchProbe::HostTotals& now,
                                                               const HitchProbe::HostTotals& before) {
    std::array<u64, 4> core_idle_us{};
    std::array<u64, 4> core_cycles{};
    for (size_t core = 0; core < core_idle_us.size(); ++core) {
        core_idle_us[core] = now.core_idle_us[core] > before.core_idle_us[core]
                                 ? now.core_idle_us[core] - before.core_idle_us[core]
                                 : 0;
        // A new game's core threads start from zero.
        core_cycles[core] = now.core_cycles[core] >= before.core_cycles[core]
                                ? now.core_cycles[core] - before.core_cycles[core]
                                : 0;
    }
    return {
        .jit_compiles = now.jit_compiles - before.jit_compiles,
        .jit_compile_ns = now.jit_compile_ns - before.jit_compile_ns,
        .jit_invalidations = now.jit_invalidations - before.jit_invalidations,
        .file_reads = now.file_reads - before.file_reads,
        .file_read_bytes = now.file_read_bytes - before.file_read_bytes,
        .file_read_us = now.file_read_us - before.file_read_us,
        .page_faults = now.page_faults - before.page_faults,
        .working_set = now.working_set,
        .private_bytes = now.private_bytes,
        .working_set_change =
            static_cast<s64>(now.working_set) - static_cast<s64>(before.working_set),
        .private_change =
            static_cast<s64>(now.private_bytes) - static_cast<s64>(before.private_bytes),
        .time_ns = now.time_ns - before.time_ns,
        .tsc = now.tsc - before.tsc,
        .core_idle_us = core_idle_us,
        .core_cycles = core_cycles,
        .gpu_thread_cycles = now.gpu_thread_cycles >= before.gpu_thread_cycles
                                 ? now.gpu_thread_cycles - before.gpu_thread_cycles
                                 : 0,
        .swap_stall_us = now.swap_stall_us - before.swap_stall_us,
        .swap_ins = now.swap_ins - before.swap_ins,
        .swap_read_bytes = now.swap_read_bytes - before.swap_read_bytes,
        .swap_fill_pauses = now.swap_fill_pauses - before.swap_fill_pauses,
        .swap_fill_pause_us = now.swap_fill_pause_us - before.swap_fill_pause_us,
        .guest_commits = now.guest_commits - before.guest_commits,
        .guest_commit_bytes = now.guest_commit_bytes - before.guest_commit_bytes,
        .guest_call_us = now.guest_call_us - before.guest_call_us,
        .guest_requests = now.guest_requests - before.guest_requests,
        .guest_request_us = now.guest_request_us - before.guest_request_us,
        .fs_requests = now.fs_requests - before.fs_requests,
        .fs_queue_us = now.fs_queue_us - before.fs_queue_us,
        .fs_handle_us = now.fs_handle_us - before.fs_handle_us,
        .fs_reads = now.fs_reads - before.fs_reads,
        .fs_read_bytes = now.fs_read_bytes - before.fs_read_bytes,
        .fs_pace_us = now.fs_pace_us - before.fs_pace_us,
        .fs_decrypt_us = now.fs_decrypt_us - before.fs_decrypt_us,
        .trim_released = now.trim_released - before.trim_released,
        .trim_busy_us = now.trim_busy_us - before.trim_busy_us,
    };
}

void RendererD3D12::ReportPerf(double interval_ms) {
    using HostTotals = HitchProbe::HostTotals;
    const VideoCore::Perf::Snapshot now = VideoCore::Perf::Read();
    const VideoCore::Perf::Snapshot delta = Delta(now, perf_frame);
    perf_frame = now;
    const HostTotals host = ReadHostTotals();
    const HostTotals host_delta = HostDelta(host, hitch.host);
    hitch.host = host;
    const DrawMetrics::FrameDraws frame_draws = DrawMetrics::TakeFrameDraws();
    // Host trim's total at each present of the last few seconds.
    constexpr u64 TRIM_LOOKBACK_NS = 2'000'000'000;
    auto& history = hitch.trim_history;
    while (!history.empty() && host.time_ns - history.front().first > 2 * TRIM_LOOKBACK_NS) {
        history.erase(history.begin());
    }
    history.emplace_back(host.time_ns, host.trim_released);
    const u64 longest_fs_queue_us =
        Common::HostStalls::longest_fs_queue_us.exchange(0, std::memory_order_relaxed);
    // Every frame, so a hitch names only its own submissions.
    const double longest_submit_ms = static_cast<double>(scheduler.TakeLongestSubmitUs()) / 1000.0;
    const double longest_section_ms =
        static_cast<double>(scheduler.TakeLongestSectionUs()) / 1000.0;
    const u64 longest_call =
        Common::HostStalls::longest_guest_call.exchange(0, std::memory_order_relaxed);
    const u64 longest_request =
        Common::HostStalls::longest_guest_request.exchange(0, std::memory_order_relaxed);

    // A second without a present is a pause (menus, loading screens), not a hitch.
    constexpr double PAUSE_MS = 1000.0;
    if (interval_ms >= PAUSE_MS) {
        return;
    }
    if (hitch.normal_ms == 0.0) {
        hitch.normal_ms = std::clamp(interval_ms, 1000.0 / 60.0, 100.0);
    }
    const double normal = hitch.normal_ms;
    // Clamped so a single hitch barely moves the average, while a lower frame rate that lasts
    // still becomes the new normal within a few dozen frames.
    hitch.normal_ms += (std::min(interval_ms, 2.0 * normal) - normal) / 16.0;

    std::array<double, NUM_TIMED_HITCH_CAUSES> ms{};
    const auto set = [&ms](HitchCause cause, double value) {
        ms[static_cast<size_t>(cause)] = value;
    };
    set(HitchCause::Pipelines, Ms(delta, Counter::PipelineStallUs));
    set(HitchCause::JitCompile, static_cast<double>(host_delta.jit_compile_ns) / 1e6);
    set(HitchCause::FileReads, static_cast<double>(host_delta.file_read_us) / 1000.0);
    set(HitchCause::CacheGc, Ms(delta, Counter::CacheGcUs));
    set(HitchCause::NewResources, Ms(delta, Counter::ResourceCreateUs));
    set(HitchCause::TextureDecode, Ms(delta, Counter::TextureDecodeUs));
    set(HitchCause::GuestReadback, Ms(delta, Counter::GpuThreadFlushUs));
    set(HitchCause::Gpu, Ms(delta, Counter::FenceWaitUs));
    set(HitchCause::GameCpu, Ms(delta, Counter::GpuThreadIdleUs));

    // The game's own waits, summed over its threads.
    const double swap_ms = static_cast<double>(host_delta.swap_stall_us) / 1000.0;
    const double gpu_wait_ms = Ms(delta, Counter::GuestGpuWaitUs);
    const double dequeue_wait_ms = Ms(delta, Counter::GuestDequeueWaitUs);
    const double guest_wait_ms = gpu_wait_ms + dequeue_wait_ms;
    const double longest_call_ms = static_cast<double>(longest_call >> 8) / 1000.0;
    const double longest_request_ms = static_cast<double>(longest_request >> 8) / 1000.0;

    // A dropped frame at 60 FPS (33 ms against 17) or at 30 FPS (50 ms against 33) counts.
    const double excess = interval_ms - normal;
    if (interval_ms < normal * 1.5 || excess < 12.0) {
        hitch.usual_swap_ms += (swap_ms - hitch.usual_swap_ms) / 16.0;
        hitch.usual_guest_wait_ms += (guest_wait_ms - hitch.usual_guest_wait_ms) / 16.0;
        for (size_t i = 0; i < ms.size(); ++i) {
            hitch.usual_ms[i] += (ms[i] - hitch.usual_ms[i]) / 16.0;
        }
        return;
    }

    // The cause is what grew the most over its usual share, if it covers a quarter of the extra
    // time. JIT and file reads also show as the GPU thread idling, so those are checked first.
    HitchCause cause = HitchCause::Count;
    double best = excess * 0.25;
    for (size_t i = 0; i < static_cast<size_t>(HitchCause::GameCpu); ++i) {
        const double grown = ms[i] - hitch.usual_ms[i];
        if (grown >= best) {
            best = grown;
            cause = static_cast<HitchCause>(i);
        }
    }
    if (cause == HitchCause::Count) {
        const size_t idle = static_cast<size_t>(HitchCause::GameCpu);
        // 16 MiB of pages touched for the first time (or brought back) in one frame.
        if (host_delta.page_faults >= 4096) {
            cause = HitchCause::PageFaults;
        } else if (ms[idle] - hitch.usual_ms[idle] >= excess * 0.5) {
            cause = HitchCause::GameCpu;
        } else {
            cause = HitchCause::Render;
        }
    }
    if (cause == HitchCause::GameCpu) {
        // The GPU thread waited for the game: say what held the game, if something did.
        if (swap_ms - hitch.usual_swap_ms >= excess * 0.25) {
            cause = HitchCause::GameSwap;
        } else if (guest_wait_ms - hitch.usual_guest_wait_ms >= excess * 0.5) {
            cause = HitchCause::GameGpuWait;
        } else if (std::max(longest_call_ms, longest_request_ms) >= std::max(excess * 0.5, 8.0)) {
            cause = HitchCause::GameService;
        }
    }

    const auto time = std::chrono::steady_clock::now();
    ++hitch.window_hitches;
    ++hitch.window_causes[static_cast<size_t>(cause)];
    if (interval_ms > hitch.window_worst_ms) {
        hitch.window_worst_ms = interval_ms;
        hitch.window_worst = cause;
    }
    hitch.last_ms = interval_ms;
    hitch.last_cause = cause;
    hitch.last_time = time;

    // At most a few lines per second, so a slow stretch does not flood the log; the pacing window
    // summary still counts every hitch.
    if (time - hitch.log_second >= std::chrono::seconds{1}) {
        hitch.log_second = time;
        hitch.logged_this_second = 0;
    }
    if (++hitch.logged_this_second > 4) {
        ++hitch.window_unlogged;
        return;
    }
    const auto get = [&delta](Counter counter) { return VideoCore::Perf::Get(delta, counter); };
    const auto at = [&ms](HitchCause c) { return ms[static_cast<size_t>(c)]; };
    LOG_INFO(Render,
             "Hitch: {:.0f} ms frame, normally {:.0f} ms; likely {} | JIT {:.1f} ms ({} blocks, "
             "{} code invalidations), file reads {:.1f} ms ({}, {:.2f} MiB), cache GC {:.1f} ms "
             "({}, {} faults), page faults {} (working set {:+.1f} MiB, commit {:+.1f} MiB; buffer "
             "uploads {} faults) | GPU thread: idle {:.1f} ms, fence waits {:.1f} ms, "
             "pipeline stalls {:.1f} ms ({}), guest readbacks {:.1f} ms ({}), new resources "
             "{:.1f} ms ({}, {} faults), CPU texture decode {:.1f} ms | game queued {} frames, GPU busy {:.1f} ms | new: "
             "cached buffers {} ({:.1f} ms, {} placed, {} buffer heaps made), images {} "
             "({:.1f} ms; texture heaps made here {} ({:.1f} ms, {} faults), placed {:.1f} ms "
             "({} faults), committed {} ({:.1f} ms))",
             interval_ms, normal, HitchCauseName(static_cast<size_t>(cause)),
             at(HitchCause::JitCompile), host_delta.jit_compiles, host_delta.jit_invalidations,
             at(HitchCause::FileReads), host_delta.file_reads,
             static_cast<double>(host_delta.file_read_bytes) / (1024.0 * 1024.0),
             at(HitchCause::CacheGc), get(Counter::CacheGcRuns), get(Counter::CacheGcFaults),
             host_delta.page_faults,
             static_cast<double>(host_delta.working_set_change) / (1024.0 * 1024.0),
             static_cast<double>(host_delta.private_change) / (1024.0 * 1024.0),
             get(Counter::BufferUploadFaults),
             at(HitchCause::GameCpu), at(HitchCause::Gpu), at(HitchCause::Pipelines),
             get(Counter::PipelineStalls), at(HitchCause::GuestReadback),
             get(Counter::GpuThreadFlushes), at(HitchCause::NewResources),
             get(Counter::ResourcesCreated), get(Counter::ResourceCreateFaults),
             at(HitchCause::TextureDecode),
             get(Counter::GuestFramesQueued), Ms(delta, Counter::GpuBusyUs),
             get(Counter::BufferCacheCreates), Ms(delta, Counter::BufferCacheCreateUs),
             get(Counter::BufferCachePlaced), get(Counter::BufferHeapsGrown),
             get(Counter::ImagesCreated), Ms(delta, Counter::ImageCreateUs),
             get(Counter::TextureHeapsMade), Ms(delta, Counter::TextureHeapMakeUs),
             get(Counter::TextureHeapMakeFaults), Ms(delta, Counter::TexturePlacedUs),
             get(Counter::TexturePlacedFaults), get(Counter::TexturesCommitted),
             Ms(delta, Counter::TextureCommittedUs));
    // What the game's side did in the frame. Per core: CPU time its host thread really ran,
    // time with no guest thread to run, and the rest (held in the host: locks, page faults,
    // waits inside the emulator, or the thread not getting a processor).
    {
        const double wall_ms = static_cast<double>(host_delta.time_ns) / 1e6;
        const double cycles_per_ms =
            wall_ms > 0.0 ? static_cast<double>(host_delta.tsc) / wall_ms : 0.0;
        std::string cores;
        for (size_t core = 0; core < host_delta.core_idle_us.size(); ++core) {
            const double idle = static_cast<double>(host_delta.core_idle_us[core]) / 1000.0;
            const double ran = cycles_per_ms > 0.0
                                   ? static_cast<double>(host_delta.core_cycles[core]) /
                                         cycles_per_ms
                                   : 0.0;
            cores += fmt::format("{}core {} ran {:.1f} idle {:.1f} held {:.1f}",
                                 core == 0 ? "" : ", ", core, ran, idle,
                                 std::max(wall_ms - ran - idle, 0.0));
        }
        LOG_INFO(Render,
                 "Hitch game: over {:.1f} ms, {} | swap waits {:.1f} ms ({} reads, {:.2f} MiB), "
                 "threads paused {} times ({:.1f} ms), guest memory first touched {} times "
                 "({:.1f} MiB) | "
                 "waited for the GPU {:.1f} ms ({}), for a free framebuffer {:.1f} ms ({}), for "
                 "the cache locks {:.1f} ms ({}, {} writes queued instead, {} taken at once; reads "
                 "{:.1f} ms ({}), "
                 "invalidations and unmaps {:.1f} ms ({})) | "
                 "longest system call {:#x} {:.1f} ms (all calls {:.1f} ms), longest service "
                 "request {:#x} {:.1f} ms ({} requests, {:.1f} ms)",
                 wall_ms, cores, swap_ms, host_delta.swap_ins,
                 static_cast<double>(host_delta.swap_read_bytes) / (1024.0 * 1024.0),
                 host_delta.swap_fill_pauses,
                 static_cast<double>(host_delta.swap_fill_pause_us) / 1000.0,
                 host_delta.guest_commits,
                 static_cast<double>(host_delta.guest_commit_bytes) / (1024.0 * 1024.0),
                 gpu_wait_ms, get(Counter::GuestGpuWaits), dequeue_wait_ms,
                 get(Counter::GuestDequeueWaits),
                 static_cast<double>(get(Counter::GuestCacheLockWaitUs)) / 1000.0,
                 get(Counter::GuestCacheLockWaits), get(Counter::CpuWritesDeferred),
                 get(Counter::CpuWritesTaken),
                 static_cast<double>(get(Counter::GuestReadLockWaitUs)) / 1000.0,
                 get(Counter::GuestReadLockWaits),
                 static_cast<double>(get(Counter::GuestUnmapLockWaitUs)) / 1000.0,
                 get(Counter::GuestUnmapLockWaits),
                 longest_call & 0xff, longest_call_ms,
                 static_cast<double>(host_delta.guest_call_us) / 1000.0,
                 longest_request & 0xff, longest_request_ms, host_delta.guest_requests,
                 static_cast<double>(host_delta.guest_request_us) / 1000.0);
        // Whether the GPU thread ran or stood still, and where its slowest draw spent its time.
        const auto ticks_ms = [cycles_per_ms](u64 ticks) {
            return cycles_per_ms > 0.0 ? static_cast<double>(ticks) / cycles_per_ms : 0.0;
        };
        using Step = DrawMetrics::FrameDraws;
        u64 rest = frame_draws.slowest;
        for (const u64 step : frame_draws.steps) {
            rest -= std::min(rest, step);
        }
        LOG_INFO(Render,
                 "Hitch GPU thread: ran {:.1f} of {:.1f} ms | in draws {:.1f} ms, the slowest "
                 "{:.1f} ms (pipeline {:.1f}, cache locks {:.1f}, bindings {:.1f}, record {:.1f}, "
                 "after it {:.1f}; VS {:016x} PS {:016x})",
                 ticks_ms(host_delta.gpu_thread_cycles), wall_ms, ticks_ms(frame_draws.total),
                 ticks_ms(frame_draws.slowest), ticks_ms(frame_draws.steps[Step::Pipeline]),
                 ticks_ms(frame_draws.steps[Step::Locks]),
                 ticks_ms(frame_draws.steps[Step::Configure]),
                 ticks_ms(frame_draws.steps[Step::Record]), ticks_ms(rest), frame_draws.vs,
                 frame_draws.ps);
    }
    // The file service's side of the frame's reads, and what host trim gave back before it.
    {
        const auto to_ms = [](u64 us) { return static_cast<double>(us) / 1000.0; };
        u64 trim_before = host.trim_released;
        for (const auto& [time_ns, released] : hitch.trim_history) {
            if (host.time_ns - time_ns <= TRIM_LOOKBACK_NS) {
                trim_before = released;
                break;
            }
        }
        LOG_INFO(Render,
                 "Hitch storage: file service {} requests, waited for its thread {:.1f} ms "
                 "(longest {:.1f} ms), handled {:.1f} ms | reads {} ({:.2f} MiB): paced {:.1f} ms, "
                 "decrypted {:.1f} ms, disk {:.1f} ms | host trim gave back {:.1f} MiB in the frame "
                 "({:.1f} ms busy), {:.1f} MiB in the 2 s before it",
                 host_delta.fs_requests, to_ms(host_delta.fs_queue_us), to_ms(longest_fs_queue_us),
                 to_ms(host_delta.fs_handle_us), host_delta.fs_reads,
                 static_cast<double>(host_delta.fs_read_bytes) / (1024.0 * 1024.0),
                 to_ms(host_delta.fs_pace_us), to_ms(host_delta.fs_decrypt_us),
                 to_ms(host_delta.file_read_us),
                 static_cast<double>(host_delta.trim_released) / (1024.0 * 1024.0),
                 to_ms(host_delta.trim_busy_us),
                 static_cast<double>(host.trim_released - trim_before) / (1024.0 * 1024.0));
    }
    // What the GPU ran in the frame, to tell heavy work from a submission held up by paging
    // (one long submission with ordinary counts, local memory at its budget).
    const DXGI_QUERY_VIDEO_MEMORY_INFO memory = device.QueryVideoMemory();
    constexpr double MIB = 1024.0 * 1024.0;
    LOG_INFO(Render,
             "Hitch GPU work: longest submission {:.1f} ms of {} | {} draws, {} dispatches | "
             "uploads {} ({:.2f} MiB, {} GPU-decoded), downloads {} ({:.2f} MiB) | local memory "
             "{:.0f}/{:.0f} MiB | uploads into CPU-writable memory {} ({:.2f} MiB) | volume "
             "copies timed {} ({:.1f} ms GPU, longest {:.1f} ms), ASTC decodes timed {} ({:.1f} "
             "ms GPU, finished in the frame)",
             longest_submit_ms, get(Counter::Submits), get(Counter::Draws),
             get(Counter::Dispatches), get(Counter::TextureUploads),
             static_cast<double>(get(Counter::TextureUploadBytes)) / MIB,
             get(Counter::TextureGpuDecodes), get(Counter::TextureDownloads),
             static_cast<double>(get(Counter::TextureDownloadBytes)) / MIB,
             static_cast<double>(memory.CurrentUsage) / MIB,
             static_cast<double>(memory.Budget) / MIB, get(Counter::CpuWritableUploads),
             static_cast<double>(get(Counter::CpuWritableUploadBytes)) / MIB,
             get(Counter::GpuSections), Ms(delta, Counter::GpuSectionUs), longest_section_ms,
             get(Counter::AstcGpuSections), Ms(delta, Counter::AstcGpuSectionUs));
    if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
        LOG_INFO(Render, "Hitch detail: {}", DescribeDrawCosts(delta, interval_ms));
    }
    if (VideoCore::Perf::FaultPartsEnabled()) {
        const auto stage_ms = [&](Counter counter) { return static_cast<double>(get(counter)) / 1e6; };
        LOG_INFO(Render,
                 "Hitch texture uploads: {} ({:.1f} MiB) | read {:.1f} ms / {} faults, unswizzle "
                 "{:.1f} ms / {}, guest blocks kept {:.1f} ms / {}, convert {:.1f} ms / {}, "
                 "staging {:.1f} ms / {}, backend {:.1f} ms / {} | staging dedicated {} ({:.1f} "
                 "MiB)",
                 get(Counter::TextureUploads),
                 static_cast<double>(get(Counter::TextureUploadBytes)) / MIB,
                 stage_ms(Counter::TextureUploadReadNs), get(Counter::TextureUploadReadFaults),
                 stage_ms(Counter::TextureUploadUnswizzleOnlyNs),
                 get(Counter::TextureUploadUnswizzleFaults), stage_ms(Counter::TextureUploadPreserveNs),
                 get(Counter::TextureUploadPreserveFaults),
                 static_cast<double>(get(Counter::TextureDecodeUs)) / 1e3,
                 get(Counter::TextureUploadConvertFaults), stage_ms(Counter::TextureCacheStagingNs),
                 get(Counter::TextureUploadStagingFaults), stage_ms(Counter::TextureCacheBackendUploadNs),
                 get(Counter::TextureUploadBackendFaults), get(Counter::StagingDedicated),
                 static_cast<double>(get(Counter::StagingDedicatedBytes)) / MIB);
    }
}

void RendererD3D12::ReportHitchWindow(u32 frames) {
    if (hitch.window_hitches != 0) {
        std::string causes;
        for (size_t i = 0; i < hitch.window_causes.size(); ++i) {
            if (hitch.window_causes[i] == 0) {
                continue;
            }
            causes += fmt::format("{}{} {}", causes.empty() ? "" : ", ", HitchCauseName(i),
                                  hitch.window_causes[i]);
        }
        LOG_INFO(Render,
                 "Hitches over {} frames: {} ({}); worst {:.0f} ms, {}; {} past the log limit",
                 frames, hitch.window_hitches, causes, hitch.window_worst_ms,
                 HitchCauseName(static_cast<size_t>(hitch.window_worst)), hitch.window_unlogged);
    }
    hitch.window_causes = {};
    hitch.window_hitches = 0;
    hitch.window_unlogged = 0;
    hitch.window_worst_ms = 0.0;
}

void RendererD3D12::ReportPerfWindow(u32 frames, double total_ms) {
    const VideoCore::Perf::Snapshot now = VideoCore::Perf::Read();
    const VideoCore::Perf::Snapshot delta = Delta(now, perf_window);
    perf_window = now;
    LOG_INFO(Render, "D3D12 perf over {} frames ({:.0f} ms), mostly {} | {}", frames, total_ms,
             LikelyCause(delta, total_ms), DescribePerf(delta, total_ms));
    LOG_INFO(Render, "D3D12 GPU thread: {}", DescribeDrawCosts(delta, total_ms));
    if (VideoCore::Perf::Get(delta, Counter::SampledFrames) != 0) {
        LOG_INFO(Render, "D3D12 GPU thread, sampled: {}", DescribeSampledDraws(delta));
    }
    {
        const HitchProbe::HostTotals totals = ReadHostTotals();
        const HitchProbe::HostTotals d = HostDelta(totals, hitch.window_host);
        hitch.window_host = totals;
        const auto to_ms = [](u64 us) { return static_cast<double>(us) / 1000.0; };
        LOG_INFO(Render,
                 "Game storage over the window: file service {} requests, waited for its thread "
                 "{:.1f} ms, handled {:.1f} ms | reads {} ({:.2f} MiB): paced {:.1f} ms, decrypted "
                 "{:.1f} ms, disk {:.1f} ms ({} disk reads) | guest service requests {} ({:.1f} ms) "
                 "| host trim gave back {:.1f} MiB ({:.1f} ms busy) | guest swap: {} reads back "
                 "({:.1f} MiB), threads paused {} times ({:.1f} ms), faults waited {:.1f} ms | "
                 "guest memory first touched {} times ({:.1f} MiB) | guest cores waited for the "
                 "cache locks {:.1f} ms ({} times), {} writes queued instead ({} with the queue "
                 "full); in reads {:.1f} ms ({} times), in invalidations and unmaps {:.1f} ms "
                 "({} times), {} of these waits over without blocking; the GPU thread let a "
                 "waiting core in first {} times ({:.1f} ms) | "
                 "the fence thread landed {:.1f} MiB of GPU buffer writes holding the cache locks "
                 "{:.1f} ms, letting them go {} times | buffer downloads queued {:.1f} MiB, "
                 "{:.1f} MiB of GPU writes left on the GPU (pages the CPU never read), {} buffers "
                 "the collector kept for a later download, {:.2f} MiB of pages with GPU writes "
                 "read by the CPU for the first time",
                 d.fs_requests, to_ms(d.fs_queue_us), to_ms(d.fs_handle_us), d.fs_reads,
                 static_cast<double>(d.fs_read_bytes) / (1024.0 * 1024.0), to_ms(d.fs_pace_us),
                 to_ms(d.fs_decrypt_us), to_ms(d.file_read_us), d.file_reads, d.guest_requests,
                 to_ms(d.guest_request_us), static_cast<double>(d.trim_released) / (1024.0 * 1024.0),
                 to_ms(d.trim_busy_us), d.swap_ins,
                 static_cast<double>(d.swap_read_bytes) / (1024.0 * 1024.0), d.swap_fill_pauses,
                 to_ms(d.swap_fill_pause_us), to_ms(d.swap_stall_us), d.guest_commits,
                 static_cast<double>(d.guest_commit_bytes) / (1024.0 * 1024.0),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::GuestCacheLockWaitUs)) /
                     1000.0,
                 VideoCore::Perf::Get(delta, Counter::GuestCacheLockWaits),
                 VideoCore::Perf::Get(delta, Counter::CpuWritesDeferred),
                 VideoCore::Perf::Get(delta, Counter::CpuWriteQueueFull),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::GuestReadLockWaitUs)) /
                     1000.0,
                 VideoCore::Perf::Get(delta, Counter::GuestReadLockWaits),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::GuestUnmapLockWaitUs)) /
                     1000.0,
                 VideoCore::Perf::Get(delta, Counter::GuestUnmapLockWaits),
                 VideoCore::Perf::Get(delta, Counter::GuestLockSpinWins),
                 VideoCore::Perf::Get(delta, Counter::GpuLetGuestsIn),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::GpuLetGuestsInUs)) /
                     1000.0,
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::BufferLandedBytes)) /
                     (1024.0 * 1024.0),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::BufferLandUs)) / 1000.0,
                 VideoCore::Perf::Get(delta, Counter::BufferLandSlices),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::BufferDownloadBytes)) /
                     (1024.0 * 1024.0),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::BufferDownloadSkippedBytes)) /
                     (1024.0 * 1024.0),
                 VideoCore::Perf::Get(delta, Counter::BufferGcDeferred),
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::BufferFirstReadBytes)) /
                     (1024.0 * 1024.0));
        // Where the process's page faults came from (the parts only with gpu_profile=1). Each
        // part counts every thread's faults while that work ran, so the parts can overlap.
        const auto get = [&delta](Counter counter) { return VideoCore::Perf::Get(delta, counter); };
        const u64 texture_faults =
            get(Counter::TextureUploadReadFaults) + get(Counter::TextureUploadUnswizzleFaults) +
            get(Counter::TextureUploadPreserveFaults) + get(Counter::TextureUploadConvertFaults) +
            get(Counter::TextureUploadStagingFaults) + get(Counter::TextureUploadBackendFaults);
        const auto mib = [](auto bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
        LOG_INFO(Render,
                 "Page faults over the window: {} | while creating resources {}, cache GC {}, "
                 "texture uploads {}, buffer uploads {} | working set {:.0f} MiB ({:+.1f}), "
                 "private commit {:.0f} MiB ({:+.1f}) | cache GC {:.2f} ms a frame",
                 d.page_faults, get(Counter::ResourceCreateFaults), get(Counter::CacheGcFaults),
                 texture_faults, get(Counter::BufferUploadFaults), mib(d.working_set),
                 mib(d.working_set_change), mib(d.private_bytes), mib(d.private_change),
                 static_cast<double>(get(Counter::CacheGcUs)) / 1000.0 /
                     (frames != 0 ? frames : 1));
        Common::StorageTrace::Flush();
    }
    if (const std::string threads = Common::Windows::NamedThreadCpuReport(16); !threads.empty()) {
        LOG_INFO(Render, "Thread CPU over the window (busiest first, name ms@CPU sets): {}",
                 threads);
    }
    if (const u64 checks = VideoCore::Perf::Get(delta, Counter::PipelineKeyChecks); checks != 0) {
        LOG_INFO(Render, "D3D12 pipeline key check: {} reusable draws verified, {} mismatched",
                 checks, VideoCore::Perf::Get(delta, Counter::PipelineKeyMismatches));
    }
    {
        const auto get = [&delta](Counter counter) { return VideoCore::Perf::Get(delta, counter); };
        const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
        LOG_INFO(Render,
                 "D3D12 transfer buffers: {} reused, {} created ({} with a fitting buffer still "
                 "in use by the GPU, {} with none of a fitting size; {:.2f} MiB), {} released over "
                 "the pool budget ({:.2f} MiB); {:.2f} MiB pooled now; {}",
                 get(Counter::TransferPoolHits),
                 get(Counter::TransferPoolMissBusy) + get(Counter::TransferPoolMissNoFit),
                 get(Counter::TransferPoolMissBusy), get(Counter::TransferPoolMissNoFit),
                 mib(get(Counter::TransferPoolMissBytes)), get(Counter::TransferPoolOverflows),
                 mib(get(Counter::TransferPoolOverflowBytes)), mib(transfer_buffers.PooledBytes()),
                 transfer_buffers.HeapReport());
        if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
            LOG_INFO(Render, "D3D12 transfer buffer users: {}", transfer_buffers.TakeUserReport());
        }
        if (const u64 sampled = get(Counter::TessDrawsSampled); sampled != 0) {
            const auto us = [&](Counter counter) {
                return static_cast<double>(get(counter)) / (1000.0 * static_cast<double>(sampled));
            };
            LOG_INFO(Render,
                     "D3D12 tessellation GPU per draw: capture {:.2f} us, control {:.2f} us, "
                     "barriers {:.2f} us, tessellator {:.2f} us, readback {:.2f} us, draw {:.2f} us "
                     "({} sampled draws)",
                     us(Counter::TessCaptureGpuNs), us(Counter::TessControlGpuNs),
                     us(Counter::TessBarriersGpuNs), us(Counter::TessTessellateGpuNs), us(Counter::TessReadbackGpuNs),
                     us(Counter::TessDrawGpuNs), sampled);
        }
    }
    if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
        std::array<u64, 64> bins{};
        u64 samples{};
        for (size_t i = 0; i < bins.size(); ++i) {
            bins[i] = DrawMetrics::draw_bins[i].load(std::memory_order_relaxed);
            samples += bins[i];
        }
        const auto percentile_us = [&](u64 percentile) {
            const u64 rank = (samples * percentile + 99) / 100;
            u64 count{};
            for (size_t i = 0; i < bins.size(); ++i) {
                count += bins[i];
                if (count >= rank) return static_cast<double>(i == 63 ? ~u64{0} : (u64{1} << i) - 1) / 1000.0;
            }
            return 0.0;
        };
        const auto recorder = scheduler.RecorderStatistics();
        const u64 binding_samples = DrawMetrics::stage_binding_samples.load();
        LOG_INFO(Render, "D3D12 binding session: sampler requests {}, draw-local reused {}; "
                 "streamed UBO bytes {}, sizes <=64/128/256/512/>512: {}/{}/{}/{}/{}; "
                 "stage bind nested elapsed mean {:.3f} us / {} samples (1 draw in 64)",
                 DrawMetrics::sampler_resolve_requests.load(), DrawMetrics::sampler_resolve_reused.load(),
                 DrawMetrics::uniform_upload_bytes.load(),
                 DrawMetrics::uniform_upload_sizes[0].load(), DrawMetrics::uniform_upload_sizes[1].load(),
                 DrawMetrics::uniform_upload_sizes[2].load(), DrawMetrics::uniform_upload_sizes[3].load(),
                 DrawMetrics::uniform_upload_sizes[4].load(),
                 binding_samples ? DrawMetrics::stage_binding_sample_ns.load() / (1000.0 * binding_samples) : 0.0,
                 binding_samples);
        LOG_INFO(Render, "D3D12 recorder session (elapsed, async only): {} chunks, {} bytes, "
                 "handoff {:.3f} ms, execute {:.3f} ms, drain {:.3f} ms, max pending {}",
                 recorder.chunks, recorder.bytes, recorder.handoff_ns / 1e6,
                 recorder.execute_ns / 1e6, recorder.drain_ns / 1e6, recorder.max_pending);
        LOG_INFO(Render, "D3D12 cache lock session (acquisition elapsed): {} samples, {:.3f} ms, "
                 ">=200us {}, max {:.3f} us",
                 DrawMetrics::cache_lock_samples.load(), DrawMetrics::cache_lock_ns.load() / 1e6,
                 DrawMetrics::cache_lock_long.load(), DrawMetrics::cache_lock_max_ns.load() / 1e3);
        LOG_INFO(Render,
            "D3D12 draw preparation session (inclusive elapsed, attempted calls): {} samples, "
            "p50 <= {:.3f} us, p95 <= {:.3f} us, p99 <= {:.3f} us, max {:.3f} us",
            samples, percentile_us(50), percentile_us(95), percentile_us(99),
            DrawMetrics::max_draw_ns.load(std::memory_order_relaxed) / 1000.0);

    }
    if (Common::Windows::TimedWaitProfile::enabled.load(std::memory_order_relaxed)) {
        const auto t = Common::Windows::TimedWaitProfile::Read();
        LOG_INFO(Render, "HostTiming wait session (elapsed, not CPU busy): {} waits, requested {:.3f} ms, "
                 "elapsed {:.3f} ms, spin {:.3f} ms, {} sleeps/{:.3f} ms, {} fallback waits, "
                 "max margin {:.3f} us, max lateness {:.3f} us, durations <=100us/250us/1ms/>1ms {}/{}/{}/{}",
                 t.waits, t.requested_ns / 1e6, t.elapsed_ns / 1e6, t.spin_ns / 1e6,
                 t.sleeps, t.sleep_ns / 1e6, t.fallbacks, t.margin_max_ns / 1e3,
                 t.late_max_ns / 1e3, t.durations[0], t.durations[1], t.durations[2], t.durations[3]);
    }
    LOG_INFO(Render, "D3D12 frame chain: {}", DescribeFrameChain(delta));
    if (VideoCommon::CpuWriteQueue::Testing()) {
        using VideoCommon::CpuWriteQueue::TestPhase;
        const TestPhase phase = VideoCommon::CpuWriteQueue::CurrentTestPhase();
        LOG_INFO(Render,
                 "D3D12 CPU write test: phase {}, {:.2f} FPS over {:.0f} ms | draining {:.1f} ms in "
                 "{} drains | {} writes queued, {} applied, {} touching ranges, {} page runs, {} "
                 "with the queue full",
                 phase == TestPhase::Current  ? "current"
                 : phase == TestPhase::Merged ? "merged"
                                              : "off",
                 1000.0 * frames / total_ms, total_ms,
                 static_cast<double>(VideoCore::Perf::Get(delta, Counter::CpuWriteDrainNs)) / 1e6,
                 VideoCore::Perf::Get(delta, Counter::CpuWriteDrains),
                 VideoCore::Perf::Get(delta, Counter::CpuWritesDeferred),
                 VideoCore::Perf::Get(delta, Counter::CpuWritesDrained),
                 VideoCore::Perf::Get(delta, Counter::CpuWriteRanges),
                 VideoCore::Perf::Get(delta, Counter::CpuWritePageRuns),
                 VideoCore::Perf::Get(delta, Counter::CpuWriteQueueFull));
        VideoCommon::CpuWriteQueue::NextTestPhase();
    }
    LOG_INFO(Render,
             "D3D12 indirect macros: {} from GPU arguments, {} from CPU arguments ({} GPU-written, "
             "{} with no instances)",
             VideoCore::Perf::Get(delta, Counter::IndirectMacroGpu),
             VideoCore::Perf::Get(delta, Counter::IndirectMacroCpu),
             VideoCore::Perf::Get(delta, Counter::IndirectMacroCpuWritten),
             VideoCore::Perf::Get(delta, Counter::IndirectMacroCpuZero));
    if (const u64 gpu_draws = VideoCore::Perf::Get(delta, Counter::IndirectDraws); gpu_draws != 0) {
        LOG_INFO(Render,
                 "D3D12 indirect draws: {} ({} with their count on the GPU): {} from the guest's "
                 "memory, {} through the short record, the rest rebuilt; {} with shaders that read "
                 "the draw's numbers",
                 gpu_draws, VideoCore::Perf::Get(delta, Counter::IndirectDrawsCounted),
                 VideoCore::Perf::Get(delta, Counter::IndirectDrawsGuest),
                 VideoCore::Perf::Get(delta, Counter::IndirectDrawsShort),
                 VideoCore::Perf::Get(delta, Counter::IndirectDrawsNumbers));
    }
    {
        const u64 results = VideoCore::Perf::Get(delta, Counter::OcclusionResults);
        const u64 latency_us = VideoCore::Perf::Get(delta, Counter::OcclusionResultLatencyUs);
        LOG_INFO(Render,
                 "D3D12 occlusion results: {} written to the guest, {} with no samples; "
                 "{:.2f} ms on average from the report to the write; {} tests always visible",
                 results, VideoCore::Perf::Get(delta, Counter::OcclusionResultsZero),
                 results != 0 ? static_cast<double>(latency_us) / 1000.0 / results : 0.0,
                 VideoCore::Perf::Get(delta, Counter::OcclusionTestsHeld));
    }
    LOG_INFO(Render,
             "D3D12 pipeline preparation: frontend {:.1f} ms, dependent waits {} / {:.1f} ms; "
             "host PSO requests {}, hits {}, shared in-flight {}, capacity bypasses {}, "
             "driver creates {} / {:.1f} ms (accumulated worker wall time, overlaps waits/frames)",
             Ms(delta, Counter::PipelineFrontendUs),
             VideoCore::Perf::Get(delta, Counter::PipelineStalls),
             Ms(delta, Counter::PipelineWaitUs), VideoCore::Perf::Get(delta, Counter::PsoRequests),
             VideoCore::Perf::Get(delta, Counter::PsoHits),
             VideoCore::Perf::Get(delta, Counter::PsoShared),
             VideoCore::Perf::Get(delta, Counter::PsoBypasses),
             VideoCore::Perf::Get(delta, Counter::PsoCreates), Ms(delta, Counter::PsoCreateUs));
    LOG_INFO(Render, "D3D12 depth feedback: {} GPU copies in total",
             texture_cache_runtime.DepthFeedbackCopies());
    {
        const auto& feedback = texture_cache_runtime.ColorFeedback();
        LOG_INFO(Render,
                 "D3D12 colour feedback, in total: {} copies ({} MiB) for draws that sample their "
                 "own target, {} draws' textures served by a copy already made, {} read in place "
                 "past the frame's budget",
                 feedback.copies, feedback.bytes >> 20, feedback.reuses, feedback.over_budget);
    }
    {
        const auto get = [&](Counter counter) { return VideoCore::Perf::Get(delta, counter); };
        const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
        const u64 query_waits = get(Counter::QueryBlockingWaits);
        LOG_INFO(Render,
                 "D3D12 corrections: {} draws, {} tessellated, {} generated geometry, {} stencil "
                 "face splits; copies: {} logic op ({:.2f} MiB whole), {} of them level-only, {} "
                 "snapshots reused; {} depth feedback; {} query "
                 "waits / {:.2f} ms ({:.3f} ms per wait)",
                 get(Counter::Draws), get(Counter::TessDraws), get(Counter::GeneratedGeometryDraws),
                 get(Counter::StencilFaceSplits), get(Counter::LogicOpCopies),
                 mib(get(Counter::LogicOpCopyBytes)), get(Counter::SnapshotLevelCopies),
                 get(Counter::SnapshotReuses), get(Counter::DepthFeedbackCopies), query_waits,
                 Ms(delta, Counter::QueryBlockingWaitUs),
                 query_waits != 0 ? Ms(delta, Counter::QueryBlockingWaitUs) / query_waits : 0.0);
    }
    {
        const auto get = [&](Counter counter) { return VideoCore::Perf::Get(delta, counter); };
        const auto kib = [&](Counter counter) { return get(counter) / 1024; };
        LOG_INFO(Render,
                 "D3D12 buffers brought up to date for draws: constants {} times ({} copies, {} KiB), "
                 "storage {} ({}, {} KiB), others {} ({}, {} KiB), written by the commands {} | constants not streamed: {} too "
                 "large, {} hardly changing, {} with bytes of the GPU, {} with others in their page; "
                 "{} streamed next to such bytes",
                 get(Counter::UniformUploads), get(Counter::UniformUploadCopies),
                 kib(Counter::UniformUploadBytes), get(Counter::StorageUploads),
                 get(Counter::StorageUploadCopies), kib(Counter::StorageUploadBytes),
                 get(Counter::OtherUploads), get(Counter::OtherUploadCopies),
                 kib(Counter::OtherUploadBytes), get(Counter::InlineUploads),
                 get(Counter::UniformsLarge),
                 get(Counter::UniformsCached), get(Counter::UniformsGpuBytes),
                 get(Counter::UniformsGpuPage), get(Counter::UniformsExact));
    }
    if (const u64 decodes = VideoCore::Perf::Get(delta, Counter::VideoDecodes),
        vic = VideoCore::Perf::Get(delta, Counter::VicFrames),
        vic_empty = VideoCore::Perf::Get(delta, Counter::VicNoFrame);
        decodes != 0 || vic != 0 || vic_empty != 0) {
        const double decode_ms = Ms(delta, Counter::VideoDecodeUs);
        const double vic_ms = Ms(delta, Counter::VicUs);
        LOG_INFO(Render,
                 "D3D12 video over the window: NVDEC decoded {} frames ({:.1f} ms, {:.2f} ms each, "
                 "{} over 16 ms) | VIC composed {} frames ({:.1f} ms, {:.2f} ms each), {} runs "
                 "with no new decoded frame",
                 decodes, decode_ms, decodes != 0 ? decode_ms / decodes : 0.0,
                 VideoCore::Perf::Get(delta, Counter::VideoDecodesSlow), vic, vic_ms,
                 vic != 0 ? vic_ms / vic : 0.0, vic_empty);
    }
    LOG_INFO(Render, "D3D12 guest JIT: {} full code cache clears in total",
             Dynarmic::JitProfile::full_cache_clears.load(std::memory_order_relaxed));
    if (Core::CpuProfile::Enabled()) {
        const auto jit = Dynarmic::JitProfile::Take();
        const auto measurement = [&](Dynarmic::JitProfile::Phase phase) -> const auto& {
            return jit[static_cast<size_t>(phase)];
        };
        using Phase = Dynarmic::JitProfile::Phase;
        LOG_INFO(Render, "D3D12 guest JIT compilation: {} blocks, {:.1f} ms total; "
                         "translate {:.1f} ms, optimize {:.1f} ms, emit {:.1f} ms; "
                         "{} page protection calls, {:.1f} ms; {} invalidations, {:.1f} ms "
                         "(elapsed across cores; phases/protection overlap)",
                 measurement(Phase::Compile).calls, measurement(Phase::Compile).ns / 1.0e6,
                 measurement(Phase::Translate).ns / 1.0e6,
                 measurement(Phase::Optimize).ns / 1.0e6,
                 measurement(Phase::Emit).ns / 1.0e6,
                 measurement(Phase::Protect).calls, measurement(Phase::Protect).ns / 1.0e6,
                 measurement(Phase::Invalidate).calls, measurement(Phase::Invalidate).ns / 1.0e6);
        {
            using Dynarmic::JitProfile::code_part_names;
            const auto bytes = Dynarmic::JitProfile::TakeCodeBytes();
            const u64 blocks = std::max<u64>(1, measurement(Phase::Compile).calls);
            std::string parts;
            u64 total = 0;
            for (size_t i = 0; i < code_part_names.size(); ++i) {
                total += bytes[i];
                parts += fmt::format("{}{} {:.0f}", parts.empty() ? "" : ", ", code_part_names[i],
                                     double(bytes[i]) / double(blocks));
            }
            const u64 accesses = bytes[code_part_names.size()];
            LOG_INFO(Render, "D3D12 guest JIT code size: {:.0f} bytes per block ({}), {:.1f} guest "
                             "instructions and {:.2f} memory accesses per block, {:.0f} bytes per "
                             "memory access ({:.1f} MiB in all)",
                     double(total) / double(blocks), parts,
                     double(bytes[code_part_names.size() + 1]) / double(blocks),
                     double(accesses) / double(blocks),
                     double(bytes[size_t(Dynarmic::JitProfile::CodePart::Memory)]) /
                         double(std::max<u64>(1, accesses)),
                     double(total) / double(1 << 20));
        }
        for (size_t i = static_cast<size_t>(Phase::WriteOpen); i < jit.size(); ++i) {
            LOG_INFO(Render, "D3D12 JIT emission {}: {} calls, {:.3f} ms (nested elapsed)",
                     Dynarmic::JitProfile::names[i], jit[i].calls, jit[i].ns / 1.0e6);
        }
        using Core::CpuProfile::Counter;
        for (size_t core = 0; core < Core::CpuProfile::cores.size(); ++core) {
            const auto cpu = Core::CpuProfile::Take(core);
            LOG_INFO(Render, "D3D12 guest CPU core {}: {} JIT runs, {:.1f} ms elapsed in Run "
                             "(includes translation/callbacks/preemption), {} code words, "
                             "{} slow reads ({} vectors), {} slow writes, {} clock reads",
                     core, Get(cpu, Counter::Runs), Get(cpu, Counter::RunNs) / 1.0e6,
                     Get(cpu, Counter::CodeWords), Get(cpu, Counter::Reads),
                     Get(cpu, Counter::Reads128),
                     Get(cpu, Counter::Writes), Get(cpu, Counter::ClockReads));
            const u64 samples = Get(cpu, Counter::ReadSamples);
            LOG_INFO(Render, "D3D12 guest CPU core {} callbacks: {} read samples, {:.0f} ns "
                             "mean sampled read; {} flush-area misses, {:.1f} ms "
                             "(cache locks and possible GPU downloads included)",
                     core, samples, samples ? static_cast<double>(Get(cpu, Counter::ReadSampleNs)) /
                                                 samples : 0.0,
                     Get(cpu, Counter::FlushChecks), Get(cpu, Counter::FlushCheckNs) / 1.0e6);
        }
    }
    LOG_INFO(Render, "D3D12 guest GPU wait sites: {}", DescribeGuestWaitSites());
    LOG_INFO(Render, "D3D12 macro profiles: {}", DescribeMacroProfiles());
    // Who submits and waits (S/W, count, jadyx.exe RVAs from the innermost caller out); only
    // recorded with the detailed GPU profile.
    if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
        LOG_INFO(Render, "D3D12 sync sites: {}", scheduler.TakeSyncSites(6));
    }
    const DXGI_QUERY_VIDEO_MEMORY_INFO video = device.QueryVideoMemory();
    const CacheMemorySnapshot snapshot = device.QueryCacheMemoryPressure();
    // Highest GPU usage seen at these reports, so a session's peak survives in the log.
    static u64 peak_gpu = 0;
    peak_gpu = std::max<u64>(peak_gpu, video.CurrentUsage);
    LOG_INFO(Render,
             "D3D12 memory: GPU {} MiB (peak {} MiB), DXGI budget {} MiB, cache budget {} MiB, "
             "caches see {} MiB used, app {} of {} MiB ({} MiB free)",
             video.CurrentUsage >> 20, peak_gpu >> 20, video.Budget >> 20,
             device.CacheMemoryBudget() >> 20,
             device.CacheMemoryUsage(snapshot) >> 20, snapshot.app_used >> 20,
             snapshot.app_limit >> 20, snapshot.AppFree() >> 20);
}

} // namespace D3D12
