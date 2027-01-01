// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <string>

#include "common/common_types.h"
#include "video_core/present_diag.h"
#include "video_core/renderer_d3d12/d3d12_device.h"

namespace D3D12 {

class CommandStream;
class Scheduler;

/// boot.cfg "black_watch=1": short rows on a grid of every composited frame are copied to readback
/// memory with the frame and read once the GPU has passed it, a few frames later. A run of black
/// frames is logged when it ends: how long it lasted, what the frames before and after it showed
/// (a fade darkens over several frames, a fault goes black from one frame to the next), the image
/// the texture cache presented and the GPU-drawn images that guest memory replaced around it.
/// The frames the present hold skipped are counted with the run they fall in.
class BlackWatch {
public:
    struct FrameNote {
        VideoCommon::FramebufferLookup lookup{};
        u64 vsync{};
        s32 swap_interval{};
        bool cpu_path{}; ///< presented from guest memory, no GPU image found
    };

    explicit BlackWatch(ID3D12Device* device);

    /// Records the sample copies of frame (in COPY_SOURCE, RGBA8, width x height) into cmd. tick
    /// is the scheduler tick of the list cmd records.
    void Record(CommandStream* cmd, u64 tick, ID3D12Resource* frame, u32 width, u32 height,
                const FrameNote& note);
    /// A composite the present hold skipped.
    void NoteHold() noexcept {
        ++holds_total;
        ++holds_pending;
    }
    /// Reads the frames the GPU is done with and logs the runs that ended. GPU thread.
    void Poll(Scheduler& scheduler);

private:
    static constexpr u32 GRID_X = 8;
    static constexpr u32 GRID_Y = 5;
    static constexpr u32 SAMPLES = GRID_X * GRID_Y;
    static constexpr u32 SAMPLE_PIXELS = 16;
    /// D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT: each sample's placed footprint starts there.
    static constexpr u64 SAMPLE_STRIDE = 512;
    static constexpr u64 SLOT_BYTES = SAMPLES * SAMPLE_STRIDE;
    static constexpr u32 NUM_SLOTS = 8;
    /// A sample (16 pixels) is dark at a mean luma (0-255) up to this.
    static constexpr u32 DARK_LUMA = 12;
    /// Samples allowed above it in a black frame: an overlay panel, a subtitle, a loading icon.
    static constexpr u32 BRIGHT_ALLOWED = 2;
    static constexpr u32 HISTORY = 6;

    using Clock = std::chrono::steady_clock;

    struct Slot {
        u64 tick{};
        u64 serial{};
        Clock::time_point time{};
        FrameNote note{};
        u32 holds_before{}; ///< present holds since the previous sampled frame
        bool pending{};
    };

    struct Result {
        Clock::time_point time{};
        FrameNote note{};
        u32 mean_luma{};
        u32 bright{};
        bool black{};
    };

    void Process(const Slot& slot, const u8* data);
    void EndRun(const Result& after);
    void LogSummary();

    ComPtr<ID3D12Resource> readback;
    std::array<Slot, NUM_SLOTS> slots{};
    u64 next_serial{};
    u64 next_to_read{};
    u32 holds_pending{};
    u64 holds_total{};

    std::array<Result, HISTORY> history{};
    u32 history_count{};

    bool in_run{};
    Result run_first{};
    Result run_last{};
    std::array<Result, HISTORY> run_before{};
    u32 run_before_count{};
    u32 run_frames{};
    u32 run_holds{};
    u32 run_gpu_drawn{};   ///< black frames whose image the GPU drew that frame
    u32 run_not_drawn{};   ///< black frames whose image the GPU never drew
    u32 run_cpu_path{};
    bool run_logged_long{};
    /// What the game drew for the last picture before the run, and for its first black one.
    std::string run_drawn_before;
    std::string run_drawn_black;

    u64 sampled{};
    u64 black_frames{};
    /// How bright the frames that were not black were since the last summary: frames by mean luma
    /// (display values 0-255) under 16, 32, 64, 128 and from 128; their mean; the samples under 16.
    std::array<u64, 5> luma_buckets{};
    u64 lit_luma_sum{};
    u64 lit_frames{};
    u64 dark_samples{};
    u64 lit_samples{};
    u64 runs{};
    double longest_ms{};
    u64 last_cache_frame{};
    u64 logged_runs{};
    Clock::time_point last_summary{};
};

} // namespace D3D12
