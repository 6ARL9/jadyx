// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_d3d12/d3d12_async_pipelines.h"

#include <algorithm>
#include <atomic>

namespace D3D12 {

namespace {
std::atomic<AsyncPipelines> async_pipelines{AsyncPipelines::Off};
std::atomic<u32> wait_small_draws{0};
std::atomic_bool wait_indexed_passes{true};
std::atomic_bool wait_recurrent_targets{false};
std::atomic<u32> pipeline_workers{0};
std::atomic<u32> pipeline_boot_workers{0};
std::atomic<u32> build_base_priority{0};
std::atomic<u32> build_boost_priority{0};
std::atomic_bool build_lend{true};
std::atomic_bool pipeline_defer{true};
std::atomic<VideoCore::FramePipeline::Mode> pso_budget{VideoCore::FramePipeline::Mode::Off};
std::atomic<VideoCore::FramePipeline::Mode> pso_loading{VideoCore::FramePipeline::Mode::Off};
std::atomic_bool pso_budget_slack{true};
u64 pending_wait_us{}; // GPU thread
u64 pending_wait_limit_us{PSO_WAIT_BUDGET_US}; // GPU thread
// Read by the stats line on the same GPU thread that counts.
PendingDrawStats pending_draw_stats{};

// A full-screen pass: a triangle or a quad strip, drawn once.
constexpr u32 FULL_SCREEN_MAX_VERTICES = 4;
} // namespace

void SetAsyncPipelines(AsyncPipelines mode) {
    async_pipelines.store(mode, std::memory_order_relaxed);
}

AsyncPipelines GetAsyncPipelines() noexcept {
    return async_pipelines.load(std::memory_order_relaxed);
}

void SetPsoBudget(VideoCore::FramePipeline::Mode mode) {
    pso_budget.store(mode, std::memory_order_relaxed);
}

VideoCore::FramePipeline::Mode GetPsoBudget() noexcept {
    return pso_budget.load(std::memory_order_relaxed);
}

void SetPsoLoading(VideoCore::FramePipeline::Mode mode) {
    pso_loading.store(mode, std::memory_order_relaxed);
}

VideoCore::FramePipeline::Mode GetPsoLoading() noexcept {
    return pso_loading.load(std::memory_order_relaxed);
}

void AddPendingWait(u64 us) noexcept {
    pending_wait_us += us;
}

void SetPsoBudgetSlack(bool enabled) {
    pso_budget_slack.store(enabled, std::memory_order_relaxed);
}

bool GetPsoBudgetSlack() noexcept {
    return pso_budget_slack.load(std::memory_order_relaxed);
}

void ResetPendingWaitBudget(u64 idle_us) noexcept {
    // Under a millisecond the wait costs more than it can give.
    constexpr u64 LEAST_US = 1000;
    const u64 slack = idle_us / 2;
    pending_wait_us = 0;
    pending_wait_limit_us = !GetPsoBudgetSlack() ? PSO_WAIT_BUDGET_US
                            : slack < LEAST_US   ? 0
                                                 : std::min(slack, PSO_WAIT_BUDGET_US);
}

bool PendingWaitBudgetLeft() noexcept {
    return pending_wait_us < pending_wait_limit_us;
}

u64 PendingWaitBudgetRemaining() noexcept {
    return pending_wait_us < pending_wait_limit_us ? pending_wait_limit_us - pending_wait_us : 0;
}

void SetWaitSmallDraws(u32 vertices) {
    wait_small_draws.store(vertices, std::memory_order_relaxed);
}

u32 GetWaitSmallDraws() noexcept {
    return wait_small_draws.load(std::memory_order_relaxed);
}

void SetWaitIndexedPasses(bool wait) {
    wait_indexed_passes.store(wait, std::memory_order_relaxed);
}

bool GetWaitIndexedPasses() noexcept {
    return wait_indexed_passes.load(std::memory_order_relaxed);
}

void SetWaitRecurrentTargets(bool wait) {
    wait_recurrent_targets.store(wait, std::memory_order_relaxed);
}

bool GetWaitRecurrentTargets() noexcept {
    return wait_recurrent_targets.load(std::memory_order_relaxed);
}

void SetPipelineWorkers(u32 count) {
    pipeline_workers.store(count, std::memory_order_relaxed);
}

u32 GetPipelineWorkers() noexcept {
    return pipeline_workers.load(std::memory_order_relaxed);
}

void SetPipelineBootWorkers(u32 count) {
    pipeline_boot_workers.store(count, std::memory_order_relaxed);
}

u32 GetPipelineBootWorkers() noexcept {
    return pipeline_boot_workers.load(std::memory_order_relaxed);
}

void SetPipelineBuildPriority(u32 base, u32 boost) {
    build_base_priority.store(std::min<u32>(base, 4), std::memory_order_relaxed);
    build_boost_priority.store(std::min<u32>(boost, 4), std::memory_order_relaxed);
}

u32 GetPipelineBuildBase() noexcept {
    return build_base_priority.load(std::memory_order_relaxed);
}

u32 GetPipelineBuildBoost() noexcept {
    return build_boost_priority.load(std::memory_order_relaxed);
}

void SetPipelineBuildLend(bool lend) {
    build_lend.store(lend, std::memory_order_relaxed);
}

bool GetPipelineBuildLend() noexcept {
    return build_lend.load(std::memory_order_relaxed);
}

void SetPipelineDefer(bool defer) {
    pipeline_defer.store(defer, std::memory_order_relaxed);
}

bool GetPipelineDefer() noexcept {
    return pipeline_defer.load(std::memory_order_relaxed);
}

PendingDrawAction DecidePendingDraw(AsyncPipelines mode, u32 small_draws,
                                    const PendingDraw& draw) noexcept {
    if (small_draws != 0 && draw.vertices <= small_draws) {
        return PendingDrawAction::WaitSmall;
    }
    if (mode == AsyncPipelines::Balanced) {
        // Passes over the whole target (post-processing, resolves, copies) run once a frame and
        // what they leave out stays wrong until the next frame; a target's first draws are what
        // later passes sample.
        // Told from a mesh by its attributes: in a 100 minute session of Breath of the Wild, decals
        // of one triangle and particles of one quad took 172 of the 201 waits logged for passes.
        const bool pass = draw.attributes <= PASS_MAX_ATTRIBUTES || draw.small_target;
        if (!draw.indexed && draw.instances == 1 && draw.vertices <= FULL_SCREEN_MAX_VERTICES &&
            pass) {
            return PendingDrawAction::WaitFullScreen;
        }
        if (draw.indexed && draw.instances == 1 && GetWaitIndexedPasses() && pass &&
            (draw.vertices == 3 || (draw.small_target && draw.vertices <= 6))) {
            return PendingDrawAction::WaitFullScreen;
        }
        if (draw.new_target) {
            return PendingDrawAction::WaitNewTarget;
        }
    }
    return PendingDrawAction::Skip;
}

PendingDrawAction DecideBudgetedDraw(u32 small_draws, const PendingDraw& draw,
                                     bool budget_left) noexcept {
    if (budget_left) {
        return PendingDrawAction::WaitBudget;
    }
    return DecidePendingDraw(AsyncPipelines::Balanced, small_draws, draw);
}

void CountBudgetDifference(bool would_skip) noexcept {
    if (would_skip) {
        ++pending_draw_stats.budget_would_skip;
    } else {
        ++pending_draw_stats.budget_would_wait;
    }
}

void CountDeferredDraw() noexcept {
    ++pending_draw_stats.deferred;
}

void CountPendingDraw(PendingDrawAction action) noexcept {
    switch (action) {
    case PendingDrawAction::Skip:
        ++pending_draw_stats.skipped;
        break;
    case PendingDrawAction::WaitSmall:
        ++pending_draw_stats.waited_small;
        break;
    case PendingDrawAction::WaitFullScreen:
        ++pending_draw_stats.waited_full_screen;
        break;
    case PendingDrawAction::WaitNewTarget:
        ++pending_draw_stats.waited_new_target;
        break;
    case PendingDrawAction::WaitBudget:
        ++pending_draw_stats.waited_budget;
        break;
    }
}

PendingDrawStats GetPendingDrawStats() noexcept {
    return pending_draw_stats;
}

} // namespace D3D12
