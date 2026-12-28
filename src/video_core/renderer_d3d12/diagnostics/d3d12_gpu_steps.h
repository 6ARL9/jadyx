// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <vector>

#include "video_core/renderer_d3d12/d3d12_command_stream.h"
#include "video_core/renderer_d3d12/diagnostics/gpu_step_table.h"

namespace D3D12 {

class Scheduler;

/// Diagnostics, boot.cfg "gpu_steps=<frames>,<ms>": up to that many single frames of a session,
/// taken well apart and only while a frame costs the GPU `ms` or more, are timed step by step
/// (gpu_step_table.h) and go to the log. Nothing is written into any other frame.
void SetGpuSteps(u32 frames, u32 ms);

/// Lives with the scheduler, on the recording thread.
class GpuStepTimer final : public StepObserver {
public:
    explicit GpuStepTimer(Scheduler& scheduler_) : scheduler{scheduler_} {}

    /// Once a frame of the game, between its commands and the next one's.
    void Tick();
    /// Right before a list closes.
    void ListEnds();
    [[nodiscard]] bool IsRecording() const noexcept {
        return state == State::Recording;
    }
    /// Where the next draws go.
    void SetPass(const GpuSteps::Pass& next_pass, u64 pixel_shader) {
        pass = next_pass;
        shader = pixel_shader;
    }
    /// The shader of the next dispatch; one with none set is the renderer's own.
    void SetComputeShader(u64 hash) {
        compute_shader = hash;
    }

    void Work(GpuSteps::Kind kind, ID3D12Resource* target) override;
    void Barriers(UINT count, const D3D12_RESOURCE_BARRIER* barriers) override;
    void TargetsSet() override {
        pass = {};
        shader = 0;
    }

private:
    [[nodiscard]] bool Create();
    void Report();

    static constexpr u32 MOST_STEPS = 8191;
    enum class State : u8 { Idle, Recording, Waiting, Off };

    Scheduler& scheduler;
    State state{State::Idle};
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    const u64* data{};
    std::vector<GpuSteps::Step> steps;
    /// Of the frame's barriers: a buffer to be copied into, back from it, of its writes by shaders,
    /// others of buffers, and those of images.
    enum BarrierKind : u32 { ToCopy, FromCopy, ShaderWrites, OtherBuffer, OfImage, BARRIER_KINDS };
    std::array<u32, BARRIER_KINDS> barrier_kinds{};
    GpuSteps::Pass pass{};
    u64 shader{};
    u64 compute_shader{};
    bool full{};
    u64 tick{};
    u32 taken{};
    u32 frames_since{};
    u32 frames_measured{};
    u64 busy_before{};
};

} // namespace D3D12
