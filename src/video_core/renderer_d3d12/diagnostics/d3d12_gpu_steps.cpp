// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <utility>

#include "common/logging.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_gpu_steps.h"

namespace D3D12 {
namespace {
std::atomic<u32> frames_wanted{};
std::atomic<u32> least_ms{};
} // Anonymous namespace

void SetGpuSteps(u32 frames, u32 ms) {
    frames_wanted.store(frames, std::memory_order_relaxed);
    least_ms.store(ms, std::memory_order_relaxed);
}

bool GpuStepTimer::Create() {
    if (heap) {
        return true;
    }
    ID3D12Device* const device = scheduler.GetDevice().Get();
    const D3D12_QUERY_HEAP_DESC heap_desc{
        .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MOST_STEPS + 1, .NodeMask = 0};
    const D3D12_HEAP_PROPERTIES memory{.Type = D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC desc{.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Alignment = 0,
        .Width = (MOST_STEPS + 1) * sizeof(u64), .Height = 1, .DepthOrArraySize = 1,
        .MipLevels = 1, .Format = DXGI_FORMAT_UNKNOWN, .SampleDesc = {.Count = 1, .Quality = 0},
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_NONE};
    void* mapped = nullptr;
    if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&readback))) ||
        FAILED(readback->Map(0, nullptr, &mapped))) {
        heap.Reset();
        readback.Reset();
        return false;
    }
    data = static_cast<const u64*>(mapped);
    return true;
}

void GpuStepTimer::Work(GpuSteps::Kind kind, ID3D12Resource* target) {
    if (state != State::Recording || full) {
        return;
    }
    if (kind == GpuSteps::Kind::Draw && compute_shader != 0) {
        kind = GpuSteps::Kind::Compute; // an indirect one: the same call as an indirect draw
    }
    GpuSteps::Step step{.kind = kind};
    if (kind == GpuSteps::Kind::Draw) {
        step.pass = pass;
        step.shader = shader;
    } else if (kind == GpuSteps::Kind::Compute) {
        step.shader = std::exchange(compute_shader, 0);
    } else if (target != nullptr) {
        const D3D12_RESOURCE_DESC desc = target->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            step.pass.width = static_cast<u32>(desc.Width);
            step.pass.height = desc.Height;
            step.pass.num_colors = 1;
            step.pass.colors[0] = static_cast<u32>(desc.Format);
        }
    }
    if (!steps.empty() && steps.back().Continues(step)) {
        ++steps.back().work;
        return;
    }
    if (steps.size() == MOST_STEPS) {
        full = true;
        return;
    }
    scheduler.CommandList()->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                      static_cast<UINT>(steps.size()));
    steps.push_back(step);
}

void GpuStepTimer::Barriers(UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    if (state != State::Recording) {
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        const D3D12_RESOURCE_BARRIER& barrier = barriers[i];
        const bool transition = barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        ID3D12Resource* const resource = transition ? barrier.Transition.pResource
                                         : barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV
                                             ? barrier.UAV.pResource
                                             : nullptr;
        const bool buffer = resource != nullptr &&
                            resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        const auto shader_writes = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ++barrier_kinds[!buffer        ? OfImage
                        : !transition ? ShaderWrites
                        : barrier.Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_DEST ? ToCopy
                        : barrier.Transition.StateBefore == D3D12_RESOURCE_STATE_COPY_DEST ? FromCopy
                        : barrier.Transition.StateAfter == shader_writes ||
                                barrier.Transition.StateBefore == shader_writes ? ShaderWrites
                                                                                : OtherBuffer];
    }
}

void GpuStepTimer::ListEnds() {
    Work(GpuSteps::Kind::Between, nullptr);
}

void GpuStepTimer::Tick() {
    constexpr u32 FRAMES_MEASURED = 30; ///< what a frame costs is the mean of so many
    constexpr u32 FRAMES_APART = 900;
    switch (state) {
    case State::Off:
        return;
    case State::Idle: {
        const u32 wanted = frames_wanted.load(std::memory_order_relaxed);
        if (wanted == 0 || taken >= wanted) {
            return;
        }
        ++frames_since;
        if (++frames_measured < FRAMES_MEASURED) {
            return;
        }
        const u64 busy = scheduler.GpuBusyUs();
        const u64 mean = (busy - busy_before) / frames_measured;
        busy_before = busy;
        frames_measured = 0;
        if (frames_since < FRAMES_APART ||
            mean < u64{least_ms.load(std::memory_order_relaxed)} * 1000) {
            return;
        }
        if (scheduler.TimestampUs() == 0.0 || !Create()) {
            LOG_WARNING(Render, "D3D12 GPU steps: no timestamps; frames are not timed");
            state = State::Off;
            return;
        }
        steps.clear();
        barrier_kinds = {};
        full = false;
        pass = {};
        shader = compute_shader = 0;
        state = State::Recording;
        scheduler.CommandList()->ObserveSteps(this);
        return;
    }
    case State::Recording: {
        CommandStream* const stream = scheduler.CommandList();
        stream->ObserveSteps(nullptr);
        frames_since = 0;
        ++taken;
        if (steps.empty() || full) {
            LOG_INFO(Render, "D3D12 GPU steps: a frame with {}; left out",
                     full ? "too many steps" : "none");
            state = State::Idle;
            return;
        }
        const UINT count = static_cast<UINT>(steps.size()) + 1;
        stream->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, count - 1);
        stream->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, count, readback.Get(), 0);
        tick = scheduler.CurrentTick();
        state = State::Waiting;
        return;
    }
    case State::Waiting:
        if (scheduler.IsFree(tick)) {
            Report();
            state = State::Idle;
        }
        return;
    }
}

void GpuStepTimer::Report() {
    std::vector<double> times(steps.size() + 1);
    for (size_t i = 0; i < times.size(); ++i) {
        times[i] = static_cast<double>(data[i] - data[0]) * scheduler.TimestampUs();
    }
    for (const std::string& line : GpuSteps::Describe(steps, times)) {
        LOG_INFO(Render, "D3D12 GPU steps, frame {}: {}", taken, line);
    }
    LOG_INFO(Render, "D3D12 GPU steps, frame {}: barriers of buffers: {} to copy into, {} back from it, "
             "{} of shader writes, {} others; of images: {}", taken, barrier_kinds[ToCopy],
             barrier_kinds[FromCopy], barrier_kinds[ShaderWrites], barrier_kinds[OtherBuffer],
             barrier_kinds[OfImage]);
}

} // namespace D3D12
