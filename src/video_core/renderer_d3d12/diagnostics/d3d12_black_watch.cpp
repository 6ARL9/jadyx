// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/perf_counters.h"
#include "video_core/picture_draws.h"
#include "video_core/renderer_d3d12/d3d12_command_stream.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_black_watch.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/formatter.h"

namespace D3D12 {

namespace {

/// Frames before the run whose replaced GPU images are listed with it.
constexpr u64 REPLACED_LOOKBACK = 30;
/// Runs logged in full; the summary keeps counting after.
constexpr u64 MAX_LOGGED_RUNS = 400;
constexpr std::chrono::seconds SUMMARY_INTERVAL{60};
constexpr std::chrono::seconds LONG_RUN{10};
/// A frame before the run at least this bright (mean luma) makes the run a cut, not a fade.
constexpr u32 CUT_LUMA = 24;

u32 Luma(const u8* pixel) {
    return (54U * pixel[0] + 183U * pixel[1] + 19U * pixel[2]) >> 8;
}

std::string DescribeImage(const VideoCommon::FramebufferLookup& lookup) {
    if (!lookup.found) {
        return "no GPU image at the address (guest memory shown)";
    }
    const auto format = static_cast<VideoCore::Surface::PixelFormat>(lookup.format);
    std::string drawn;
    if (!lookup.GpuDrawn()) {
        drawn = "never drawn by the GPU";
    } else if (lookup.modified_frame >= lookup.frame) {
        drawn = "drawn by the GPU this frame";
    } else {
        drawn = fmt::format("last drawn by the GPU {} frames before",
                            lookup.frame - lookup.modified_frame);
    }
    return fmt::format("{} {}x{} at {:#x}: {}, made {} frames before, {} image{} at the "
                       "address{}{}",
                       format, lookup.width, lookup.height, lookup.gpu_addr, drawn,
                       lookup.frame - std::min(lookup.frame, lookup.created_frame),
                       lookup.candidates, lookup.candidates == 1 ? "" : "s",
                       lookup.repicked ? ", present_pick chose it" : "",
                       (lookup.flags & 4U) != 0 ? ", CPU-modified" : "");
}

} // Anonymous namespace

BlackWatch::BlackWatch(ID3D12Device* device) {
    try {
        readback = CreateCommittedBuffer(device, SLOT_BYTES * NUM_SLOTS, D3D12_HEAP_TYPE_READBACK,
                                         D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE,
                                         "black watch readback");
        LOG_INFO(Render,
                 "D3D12: black watch on: {} rows of {} pixels sampled in every composited frame, "
                 "black when at most {} are brighter than luma {}",
                 SAMPLES, SAMPLE_PIXELS, BRIGHT_ALLOWED, DARK_LUMA);
    } catch (const std::exception& e) {
        LOG_WARNING(Render, "D3D12: black watch off: {}", e.what());
    }
    last_summary = Clock::now();
}

namespace {
std::string DescribePicture(const BlackWatch::FrameNote& note) {
    using VideoCommon::PresentDiag::PictureDraw;
    const VideoCommon::PresentDiag::PictureFrame* const picture =
        VideoCommon::PresentDiag::picture_draws.At(note.vsync);
    if (!picture) {
        return "not kept";
    }
    std::string text = fmt::format(
        "{} draws in the frame ({} left out), on the picture {} draws ({} left out) and {} clears, "
        "the last ones:",
        picture->frame_draws, picture->frame_left_out, picture->draws, picture->left_out,
        picture->clears);
    for (u32 index = 0; index < picture->kept; ++index) {
        const PictureDraw& draw = picture->last[index];
        if (draw.kind == PictureDraw::Kind::Clear) {
            text += fmt::format(" [clear {:.2f},{:.2f},{:.2f},{:.2f}]", draw.clear_color[0],
                                draw.clear_color[1], draw.clear_color[2], draw.clear_color[3]);
            continue;
        }
        text += fmt::format(" [{}{}x{}{} VS {:016x} PS {:016x}]",
                            draw.kind == PictureDraw::Kind::LeftOut ? "left out " : "", draw.vertices,
                            draw.instances, draw.blend ? " blend" : "", draw.vertex_shader,
                            draw.pixel_shader);
    }
    return text;
}
} // Anonymous namespace

void BlackWatch::Record(CommandStream* cmd, u64 tick, ID3D12Resource* frame, u32 width,
                        u32 height, const FrameNote& note) {
    if (!readback || width < GRID_X * SAMPLE_PIXELS || height < GRID_Y * 4) {
        return;
    }
    const DXGI_FORMAT format = frame->GetDesc().Format;
    if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return;
    }
    const u32 index = static_cast<u32>(next_serial % NUM_SLOTS);
    Slot& slot = slots[index];
    if (slot.pending) {
        // The GPU is NUM_SLOTS frames behind: this frame goes unsampled.
        return;
    }
    const u64 base = u64{index} * SLOT_BYTES;
    const D3D12_TEXTURE_COPY_LOCATION src{
        .pResource = frame,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = 0,
    };
    for (u32 gy = 0; gy < GRID_Y; ++gy) {
        // 10% to 90% of the height, 6% to 94% of the width: off the edges a letterbox leaves.
        const u32 y = static_cast<u32>(height * (0.10 + 0.80 * (gy + 0.5) / GRID_Y));
        for (u32 gx = 0; gx < GRID_X; ++gx) {
            const u32 center = static_cast<u32>(width * (0.06 + 0.88 * (gx + 0.5) / GRID_X));
            const u32 x = std::min(center - std::min(center, SAMPLE_PIXELS / 2),
                                   width - SAMPLE_PIXELS);
            const u32 sample = gy * GRID_X + gx;
            const D3D12_TEXTURE_COPY_LOCATION dst{
                .pResource = readback.Get(),
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                .PlacedFootprint =
                    {
                        .Offset = base + sample * SAMPLE_STRIDE,
                        .Footprint = {.Format = format,
                                      .Width = SAMPLE_PIXELS,
                                      .Height = 1,
                                      .Depth = 1,
                                      .RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT},
                    },
            };
            const D3D12_BOX box{.left = x, .top = y, .front = 0,
                                .right = x + SAMPLE_PIXELS, .bottom = y + 1, .back = 1};
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
    }
    slot = Slot{
        .tick = tick,
        .serial = next_serial++,
        .time = Clock::now(),
        .note = note,
        .holds_before = std::exchange(holds_pending, 0U),
        .pending = true,
    };
}

void BlackWatch::Poll(Scheduler& scheduler) {
    if (!readback) {
        return;
    }
    while (true) {
        const u32 index = static_cast<u32>(next_to_read % NUM_SLOTS);
        Slot& slot = slots[index];
        if (!slot.pending || slot.serial != next_to_read || !scheduler.IsFree(slot.tick)) {
            break;
        }
        const u64 base = u64{index} * SLOT_BYTES;
        const D3D12_RANGE read_range{base, base + SLOT_BYTES};
        u8* mapped = nullptr;
        if (SUCCEEDED(readback->Map(0, &read_range, reinterpret_cast<void**>(&mapped)))) {
            Process(slot, mapped + base);
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
        }
        slot.pending = false;
        ++next_to_read;
    }
    if (Clock::now() - last_summary >= SUMMARY_INTERVAL) {
        LogSummary();
    }
}

void BlackWatch::Process(const Slot& slot, const u8* data) {
    u32 bright = 0;
    u32 luma_sum = 0;
    u32 dark = 0;
    for (u32 sample = 0; sample < SAMPLES; ++sample) {
        const u8* const row = data + sample * SAMPLE_STRIDE;
        u32 sum = 0;
        for (u32 pixel = 0; pixel < SAMPLE_PIXELS; ++pixel) {
            sum += Luma(row + pixel * 4);
        }
        const u32 mean = sum / SAMPLE_PIXELS;
        luma_sum += mean;
        bright += mean > DARK_LUMA ? 1 : 0;
        dark += mean < 16 ? 1 : 0;
    }
    if (bright > BRIGHT_ALLOWED) {
        const u32 frame_luma = luma_sum / SAMPLES;
        const size_t bucket = frame_luma < 16 ? 0 : frame_luma < 32 ? 1 : frame_luma < 64 ? 2
                              : frame_luma < 128 ? 3 : 4;
        ++luma_buckets[bucket];
        lit_luma_sum += frame_luma;
        ++lit_frames;
        dark_samples += dark;
        lit_samples += SAMPLES;
    }
    const Result result{
        .time = slot.time,
        .note = slot.note,
        .mean_luma = luma_sum / SAMPLES,
        .bright = bright,
        .black = bright <= BRIGHT_ALLOWED,
    };
    ++sampled;
    if (result.note.lookup.frame != 0) {
        last_cache_frame = result.note.lookup.frame;
    }
    if (!result.black) {
        if (in_run) {
            run_holds += slot.holds_before;
            EndRun(result);
        }
        if (history_count == HISTORY) {
            std::move(history.begin() + 1, history.end(), history.begin());
            --history_count;
        }
        history[history_count++] = result;
        return;
    }
    ++black_frames;
    VideoCore::Perf::Add(VideoCore::Perf::Counter::BlackFrames, 1);
    if (!in_run) {
        in_run = true;
        run_first = result;
        run_before = history;
        run_before_count = history_count;
        run_frames = 0;
        run_holds = 0;
        run_gpu_drawn = 0;
        run_not_drawn = 0;
        run_cpu_path = 0;
        run_logged_long = false;
        run_drawn_before = history_count != 0 ? DescribePicture(history[history_count - 1].note)
                                              : std::string{"none"};
        run_drawn_black = DescribePicture(result.note);
        if (run_first.note.lookup.frame == 0) {
            run_first.note.lookup.frame = last_cache_frame;
        }
    }
    ++run_frames;
    run_holds += slot.holds_before;
    run_last = result;
    const VideoCommon::FramebufferLookup& lookup = result.note.lookup;
    if (result.note.cpu_path || !lookup.found) {
        ++run_cpu_path;
    } else if (!lookup.GpuDrawn()) {
        ++run_not_drawn;
    } else if (lookup.modified_frame >= lookup.frame) {
        ++run_gpu_drawn;
    }
    if (!run_logged_long && result.time - run_first.time >= LONG_RUN && logged_runs < MAX_LOGGED_RUNS) {
        run_logged_long = true;
        LOG_INFO(Render,
                 "D3D12 black screen: still black after {} frames ({:.1f} s) | image {} | the GPU "
                 "drew it in {} of them, never drew it in {}, guest memory in {}, held {}",
                 run_frames,
                 std::chrono::duration<double>(result.time - run_first.time).count(),
                 DescribeImage(lookup), run_gpu_drawn, run_not_drawn, run_cpu_path, run_holds);
    }
}

void BlackWatch::EndRun(const Result& after) {
    in_run = false;
    ++runs;
    const double ms =
        std::chrono::duration<double, std::milli>(after.time - run_first.time).count();
    longest_ms = std::max(longest_ms, ms);
    if (logged_runs >= MAX_LOGGED_RUNS) {
        return;
    }
    ++logged_runs;
    std::string before;
    for (u32 i = 0; i < run_before_count; ++i) {
        before += fmt::format("{}{}", i == 0 ? "" : " ", run_before[i].mean_luma);
    }
    const char* kind = "from the start";
    if (run_before_count != 0) {
        kind = run_before[run_before_count - 1].mean_luma >= CUT_LUMA ? "cut" : "fade";
    }
    const u64 since = run_first.note.lookup.frame -
                      std::min(run_first.note.lookup.frame, REPLACED_LOOKBACK);
    std::string replaced;
    u32 listed = 0;
    const u64 replaced_count = VideoCommon::PresentDiag::replaced_log.Since(
        since, [&](const VideoCommon::PresentDiag::ReplacedImage& image) {
            if (listed++ < 4) {
                replaced += fmt::format(
                    "{}{} {}x{} at {:#x} (frame {:+})", replaced.empty() ? "" : "; ",
                    static_cast<VideoCore::Surface::PixelFormat>(image.format), image.width,
                    image.height, image.gpu_addr,
                    static_cast<s64>(image.frame) - static_cast<s64>(run_first.note.lookup.frame));
            }
        });
    const double ago = std::chrono::duration<double>(Clock::now() - run_first.time).count();
    LOG_INFO(Render,
             "D3D12 black screen: {} frames over {:.0f} ms, began {:.1f} s ago at vsync {}, the "
             "game at swap interval {}; {}: luma before [{}], black from {} (bright samples {}), "
             "after {} | image when it began: {} | in the run the GPU drew the image in {} "
             "frames, never drew it in {}, guest memory in {}, present held {} | GPU-drawn "
             "images replaced by guest memory from {} frames before: {}{}{}",
             run_frames, ms, ago, run_first.note.vsync, run_first.note.swap_interval, kind, before,
             run_first.mean_luma, run_first.bright, after.mean_luma,
             DescribeImage(run_first.note.lookup), run_gpu_drawn, run_not_drawn, run_cpu_path,
             run_holds, REPLACED_LOOKBACK, replaced_count, replaced.empty() ? "" : " (",
             replaced.empty() ? "" : replaced + ")");
    // The same list with one more draw that covers the picture is a fade of the game's; a list cut
    // short, or with draws left out, is ours.
    LOG_INFO(Render,
             "D3D12 black screen: what the game drew | last picture before: {} | first black one: {} "
             "| first after: {}",
             run_drawn_before, run_drawn_black, DescribePicture(after.note));
    if (after.note.lookup.found != run_first.note.lookup.found ||
        after.note.lookup.gpu_addr != run_first.note.lookup.gpu_addr ||
        after.note.lookup.format != run_first.note.lookup.format ||
        after.note.lookup.created_frame != run_first.note.lookup.created_frame) {
        LOG_INFO(Render, "D3D12 black screen: image after it: {}", DescribeImage(after.note.lookup));
    }
}

void BlackWatch::LogSummary() {
    last_summary = Clock::now();
    using VideoCore::Perf::Counter;
    LOG_INFO(Render,
             "D3D12 black watch: {} frames sampled, {} black in {} runs (longest {:.0f} ms){}; "
             "present holds {}, repicks {}, GPU-drawn images replaced by guest memory {}",
             sampled, black_frames, runs, longest_ms, in_run ? ", one under way" : "", holds_total,
             VideoCore::Perf::ReadCounter(Counter::PresentRepicks),
             VideoCore::Perf::ReadCounter(Counter::GpuContentsReplaced));
    if (lit_frames != 0) {
        const auto percent = [this](u64 count) {
            return 100.0 * static_cast<double>(count) / static_cast<double>(lit_frames);
        };
        LOG_INFO(Render,
                 "D3D12 brightness over the last minute: {} frames not black, mean luma {:.1f} of "
                 "255; frames by mean luma: under 16 {:.0f}%, 16-31 {:.0f}%, 32-63 {:.0f}%, "
                 "64-127 {:.0f}%, 128+ {:.0f}%; {:.0f}% of the samples under 16",
                 lit_frames, static_cast<double>(lit_luma_sum) / static_cast<double>(lit_frames),
                 percent(luma_buckets[0]), percent(luma_buckets[1]), percent(luma_buckets[2]),
                 percent(luma_buckets[3]), percent(luma_buckets[4]),
                 100.0 * static_cast<double>(dark_samples) / static_cast<double>(lit_samples));
    }
    luma_buckets = {};
    lit_luma_sum = 0;
    lit_frames = 0;
    dark_samples = 0;
    lit_samples = 0;
}

} // namespace D3D12
