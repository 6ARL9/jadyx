// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <unordered_map>

#include "common/common_types.h"
#include "video_core/frame_pipeline.h"

namespace D3D12 {

/// What a draw does while its pipeline is still being built on a worker ("async_pipelines=").
enum class AsyncPipelines : u8 {
    Off,      ///< Every draw waits for its pipeline: nothing is lost.
    Balanced, ///< Draws are skipped, except full-screen passes and the first draws to a target.
    Full,     ///< Draws are skipped; only those under the small-draw threshold wait.
};

void SetAsyncPipelines(AsyncPipelines mode);
[[nodiscard]] AsyncPipelines GetAsyncPipelines() noexcept;

/// "pso_budget=0|1|check" (VideoCore::FramePipeline::Mode), in Balanced mode only: draws with a
/// pending pipeline wait for it until the GPU thread has waited PSO_WAIT_BUDGET_US for pipelines
/// since the last composite, cutting the wait that spends it; past that, Balanced's rules apply.
/// Off always waits and Full never does, so each mode keeps the meaning the user chose. Check:
/// the mode alone decides, and draws the budget would decide otherwise are counted.
void SetPsoBudget(VideoCore::FramePipeline::Mode mode);
[[nodiscard]] VideoCore::FramePipeline::Mode GetPsoBudget() noexcept;
constexpr u64 PSO_WAIT_BUDGET_US = 6000;

/// "pso_loading=0|1|check" (VideoCore::FramePipeline::Mode): on a loading screen
/// (LoadingDetector) the background prewarm builds back to back, and the pipelines the game drew
/// in earlier sessions whose PSOs were released while idle are built again. Check: loading screens
/// are detected and logged with what would be rebuilt, and nothing changes.
void SetPsoLoading(VideoCore::FramePipeline::Mode mode);
[[nodiscard]] VideoCore::FramePipeline::Mode GetPsoLoading() noexcept;

/// "pso_budget_slack=" (default on): the frame's budget is at most half of the time the GPU thread
/// had nothing to do in the last frame. A driver build takes 60-400 ms, so most budgets end with
/// the pipeline still pending and the draw left out all the same: harmless where the GPU thread
/// waits for the game anyway, but in the scenes that keep it busy those 6 ms, frame after frame
/// while something new builds, are a missed vsync each.
void SetPsoBudgetSlack(bool enabled);
[[nodiscard]] bool GetPsoBudgetSlack() noexcept;

/// GPU thread: pipeline waits since the last composite, against PSO_WAIT_BUDGET_US.
void AddPendingWait(u64 us) noexcept;
/// A new frame: idle_us is what the GPU thread waited for the game in the last one.
void ResetPendingWaitBudget(u64 idle_us) noexcept;
[[nodiscard]] bool PendingWaitBudgetLeft() noexcept;
[[nodiscard]] u64 PendingWaitBudgetRemaining() noexcept;

/// Draws of this many vertices or fewer wait for their pipeline in any mode; 0 turns it off
/// ("wait_small_draws=").
void SetWaitSmallDraws(u32 vertices);
[[nodiscard]] u32 GetWaitSmallDraws() noexcept;

/// Pipeline build workers ("pso_workers=", 1-8); 0 keeps the default. Read when the pipeline
/// cache is made.
void SetPipelineWorkers(u32 count);
[[nodiscard]] u32 GetPipelineWorkers() noexcept;

/// Workers that build the disk cache's pipelines on the loading screen ("pso_boot_workers=",
/// 1-12); 0 keeps the default of one per logical CPU. Read when the disk cache is loaded.
void SetPipelineBootWorkers(u32 count);
[[nodiscard]] u32 GetPipelineBootWorkers() noexcept;

/// OS priority of pipeline builds, as a level: 0 below normal, 1 normal, 2 above normal,
/// 3 highest, 4 time critical. The base is what every build runs at least at ("pso_priority=",
/// default 0, the workers' own). The boost is what a build some thread waits for gets
/// ("pso_boost=", default 0, off): the builders share a logical processor with present, vsync
/// and audio, next to a guest core, so a raised build takes time from the game.
void SetPipelineBuildPriority(u32 base, u32 boost);
[[nodiscard]] u32 GetPipelineBuildBase() noexcept;
[[nodiscard]] u32 GetPipelineBuildBoost() noexcept;

/// A thread that blocks on a pipeline lends its own logical processors to the thread building
/// it until the build ends ("pso_lend=", default on): the waiter sleeps, so they are free.
void SetPipelineBuildLend(bool lend);
[[nodiscard]] bool GetPipelineBuildLend() noexcept;

/// A draw that has to wait for its pipeline is recorded at once and the command recorder waits
/// before it binds the PSO, as dispatches do ("pso_defer=", default on). The GPU thread goes on, so
/// the pipelines of the draws after it build side by side instead of one after another.
void SetPipelineDefer(bool defer);
[[nodiscard]] bool GetPipelineDefer() noexcept;

/// A draw whose pipeline is still being built.
struct PendingDraw {
    u32 vertices;
    u32 instances;
    bool indexed;
    /// Some color or depth target of the draw was never drawn to: its first content.
    bool new_target;
    /// The render area is at most SMALL_TARGET_SIZE a side: a sky table, a face of a reflection
    /// cube, a blur step.
    bool small_target{};
    /// Vertex attributes the pipeline reads. A pass works out its corners from the vertex index, or
    /// reads a position and a coordinate; a mesh or a particle brings normals, colours, sizes.
    u32 attributes{};
};
constexpr u32 SMALL_TARGET_SIZE = 256;
/// With more attributes than these, three or four vertices are an object of the scene and not a
/// pass over the target.
constexpr u32 PASS_MAX_ATTRIBUTES = 3;

/// "wait_indexed_passes=" (default on): Balanced also waits for passes drawn with an index
/// buffer, one triangle over the target or a quad over a small one. Zelda: Breath of the Wild
/// draws every pass that way (lighting, sky, the cubes its water reflects), some of them once
/// per change of weather: skipped, their target kept what the memory held until the next one.
void SetWaitIndexedPasses(bool wait);
[[nodiscard]] bool GetWaitIndexedPasses() noexcept;

/// Targets the game renders to over and over whose images the texture cache makes again each time,
/// as they share guest memory with others (Breath of the Wild keeps the 64x64 depth of its
/// reflection cube's faces where the main depth buffer goes). Each new image looked like a target
/// never drawn, and the first object drawn to it froze the game while its pipeline built: 70
/// waits, 100-560 ms each, most of the shader stalls of a 53 minute session. Such a target is
/// drawn again next frame, so its first draw may be left out like any other. GPU thread only.
class RecurrentTargets {
public:
    /// Images first drawn at the same place, in different frames, before it counts as recurrent.
    static constexpr u32 TIMES = 8;
    /// Frames without one that start the count over.
    static constexpr u64 WINDOW = 900;
    static constexpr size_t MAX_TARGETS = 2048;

    void TickFrame() noexcept { ++frame; }

    /// An image at this place (address, format and size) got its first draw.
    void NoteFirstDraw(u64 place) {
        if (targets.size() >= MAX_TARGETS && !targets.contains(place)) {
            std::erase_if(targets, [this](const auto& entry) {
                return frame - entry.second.last_frame > WINDOW;
            });
            if (targets.size() >= MAX_TARGETS) {
                return;
            }
        }
        Entry& entry = targets[place];
        if (entry.times != 0 && frame - entry.last_frame > WINDOW) {
            entry.times = 0;
        }
        if (entry.times == 0 || entry.last_frame != frame) {
            ++entry.times;
        }
        entry.last_frame = frame;
    }

    [[nodiscard]] bool Contains(u64 place) const {
        const auto it = targets.find(place);
        return it != targets.end() && it->second.times >= TIMES &&
               frame - it->second.last_frame <= WINDOW;
    }

    [[nodiscard]] static constexpr u64 Place(u64 address, u32 format, u32 width,
                                             u32 height) noexcept {
        u64 key = address * 0x9E3779B97F4A7C15ULL;
        key ^= (u64{format} << 40) ^ (u64{width} << 20) ^ height;
        return key * 0xD6E8FEB86659FD93ULL;
    }

private:
    struct Entry {
        u64 last_frame{};
        u32 times{};
    };
    std::unordered_map<u64, Entry> targets;
    u64 frame{};
};

/// "wait_recurrent_targets=1": the first draw to a recurrent target's new image waits for its
/// pipeline as any other new target's does. Default off.
void SetWaitRecurrentTargets(bool wait);
[[nodiscard]] bool GetWaitRecurrentTargets() noexcept;

enum class PendingDrawAction : u8 {
    Skip,
    WaitSmall,
    WaitFullScreen,
    WaitNewTarget,
    WaitBudget, ///< pso_budget: the frame's wait budget is not spent yet (or the mode is Off)
};

[[nodiscard]] PendingDrawAction DecidePendingDraw(AsyncPipelines mode, u32 wait_small_draws,
                                                  const PendingDraw& draw) noexcept;

/// Balanced with pso_budget on: wait while budget is left, then Balanced's rules.
[[nodiscard]] PendingDrawAction DecideBudgetedDraw(u32 wait_small_draws, const PendingDraw& draw,
                                                   bool budget_left) noexcept;

/// GPU thread: counts what draws with pending pipelines did, for the periodic stats line.
void CountPendingDraw(PendingDrawAction action) noexcept;
/// GPU thread: a draw was recorded ahead of its pipeline (pso_defer).
void CountDeferredDraw() noexcept;
/// pso_budget=check: a draw the budget would have skipped (would_skip) or waited for.
void CountBudgetDifference(bool would_skip) noexcept;

struct PendingDrawStats {
    u64 skipped;
    u64 waited_small;
    u64 waited_full_screen;
    u64 waited_new_target;
    u64 waited_budget;
    u64 budget_would_skip;
    u64 budget_would_wait;
    u64 deferred;
};
[[nodiscard]] PendingDrawStats GetPendingDrawStats() noexcept;

} // namespace D3D12
