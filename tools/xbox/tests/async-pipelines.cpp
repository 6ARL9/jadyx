// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Async pipelines gate: which draws with a pipeline still building wait for it, per mode and
// small-draw threshold, and the counts the stats line reports.
#include "video_core/renderer_d3d12/d3d12_async_pipelines.h"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
using namespace D3D12;
namespace {
void Expect(AsyncPipelines mode, u32 small_draws, PendingDraw draw, PendingDrawAction expected,
            const char* what) {
    const PendingDrawAction got = DecidePendingDraw(mode, small_draws, draw);
    if (got != expected) {
        throw std::runtime_error(std::string{what} + ": got " +
                                 std::to_string(static_cast<int>(got)) + ", expected " +
                                 std::to_string(static_cast<int>(expected)));
    }
}
} // namespace
int main() try {
    using enum PendingDrawAction;
    constexpr PendingDraw mesh{.vertices = 3000, .instances = 1, .indexed = true, .new_target = false};
    constexpr PendingDraw mesh_new{.vertices = 3000, .instances = 1, .indexed = true, .new_target = true};
    constexpr PendingDraw triangle{.vertices = 3, .instances = 1, .indexed = false, .new_target = false};
    constexpr PendingDraw quad{.vertices = 4, .instances = 1, .indexed = false, .new_target = false};
    constexpr PendingDraw quads{.vertices = 4, .instances = 50, .indexed = false, .new_target = false};
    constexpr PendingDraw indexed_quad{.vertices = 6, .instances = 1, .indexed = true, .new_target = false};
    constexpr PendingDraw sprite{.vertices = 6, .instances = 1, .indexed = false, .new_target = false};
    // Indirect draws: their counts live in a GPU buffer.
    constexpr PendingDraw indirect{.vertices = UINT32_MAX, .instances = UINT32_MAX, .indexed = false, .new_target = false};
    constexpr PendingDraw indirect_new{.vertices = UINT32_MAX, .instances = UINT32_MAX, .indexed = true, .new_target = true};

    // Off never reaches the decision in the renderer, but skips like Full without a threshold.
    Expect(AsyncPipelines::Balanced, 0, mesh, Skip, "balanced mesh");
    Expect(AsyncPipelines::Balanced, 0, mesh_new, WaitNewTarget, "balanced first draw to target");
    Expect(AsyncPipelines::Balanced, 0, triangle, WaitFullScreen, "balanced full-screen triangle");
    Expect(AsyncPipelines::Balanced, 0, quad, WaitFullScreen, "balanced full-screen quad");
    Expect(AsyncPipelines::Balanced, 0, quads, Skip, "balanced instanced quads");
    Expect(AsyncPipelines::Balanced, 0, indexed_quad, Skip, "balanced indexed quad");
    Expect(AsyncPipelines::Balanced, 0, sprite, Skip, "balanced 6-vertex list");
    Expect(AsyncPipelines::Full, 0, mesh_new, Skip, "full first draw to target");
    Expect(AsyncPipelines::Full, 0, triangle, Skip, "full full-screen triangle");
    Expect(AsyncPipelines::Full, 6, sprite, WaitSmall, "full under threshold");
    Expect(AsyncPipelines::Full, 6, indexed_quad, WaitSmall, "full indexed at threshold");
    Expect(AsyncPipelines::Full, 6, mesh, Skip, "full over threshold");
    Expect(AsyncPipelines::Balanced, 6, triangle, WaitSmall, "threshold before full-screen");
    Expect(AsyncPipelines::Balanced, 2999, mesh_new, WaitNewTarget, "over threshold, new target");
    Expect(AsyncPipelines::Balanced, 3000, mesh, WaitSmall, "threshold inclusive");
    Expect(AsyncPipelines::Full, 3000, indirect, Skip, "full indirect over any threshold");
    Expect(AsyncPipelines::Balanced, 4, indirect, Skip, "balanced indirect is not full-screen");
    Expect(AsyncPipelines::Balanced, 0, indirect_new, WaitNewTarget, "balanced indirect, new target");

    // Passes drawn with an index buffer (Breath of the Wild draws all of its own that way).
    constexpr PendingDraw indexed_triangle{.vertices = 3, .instances = 1, .indexed = true, .new_target = false};
    constexpr PendingDraw cube_face{.vertices = 6, .instances = 1, .indexed = true, .new_target = false, .small_target = true};
    constexpr PendingDraw cube_object{.vertices = 900, .instances = 1, .indexed = true, .new_target = false, .small_target = true};
    constexpr PendingDraw grass{.vertices = 3, .instances = 2115, .indexed = true, .new_target = false};
    Expect(AsyncPipelines::Balanced, 0, indexed_triangle, WaitFullScreen, "balanced indexed pass");
    Expect(AsyncPipelines::Balanced, 0, cube_face, WaitFullScreen, "balanced quad over a small target");
    Expect(AsyncPipelines::Balanced, 0, cube_object, Skip, "balanced object on a small target");
    Expect(AsyncPipelines::Balanced, 0, grass, Skip, "balanced instanced triangles");
    Expect(AsyncPipelines::Full, 0, indexed_triangle, Skip, "full indexed pass");
    // Objects of three or four vertices: a far decal, a particle.
    constexpr PendingDraw far_decal{.vertices = 3, .instances = 1, .indexed = true, .new_target = false, .attributes = 5};
    constexpr PendingDraw particle{.vertices = 4, .instances = 1, .indexed = false, .new_target = false, .attributes = 4};
    constexpr PendingDraw textured_pass{.vertices = 4, .instances = 1, .indexed = false, .new_target = false, .attributes = 2};
    constexpr PendingDraw icon{.vertices = 4, .instances = 1, .indexed = false, .new_target = false, .small_target = true, .attributes = 5};
    constexpr PendingDraw first_particle{.vertices = 4, .instances = 1, .indexed = false, .new_target = true, .attributes = 5};
    Expect(AsyncPipelines::Balanced, 0, far_decal, Skip, "balanced decal of one triangle");
    Expect(AsyncPipelines::Balanced, 0, particle, Skip, "balanced particle");
    Expect(AsyncPipelines::Balanced, 0, textured_pass, WaitFullScreen, "balanced pass with coordinates");
    Expect(AsyncPipelines::Balanced, 0, icon, WaitFullScreen, "balanced quad on a small target");
    Expect(AsyncPipelines::Balanced, 0, first_particle, WaitNewTarget, "balanced first particle on a target");
    SetWaitIndexedPasses(false);
    Expect(AsyncPipelines::Balanced, 0, indexed_triangle, Skip, "indexed passes off");
    Expect(AsyncPipelines::Balanced, 0, triangle, WaitFullScreen, "indexed passes off, plain triangle");
    SetWaitIndexedPasses(true);

    // Recurrent targets: remade every frame, against one drawn once.
    {
        RecurrentTargets targets;
        const auto expect = [](bool got, bool want, const char* what) {
            if (got != want) throw std::runtime_error(std::string{"recurrent targets: "} + what);
        };
        const auto cube_depth = RecurrentTargets::Place(0x52e290000, 7, 64, 64);
        const auto main_depth = RecurrentTargets::Place(0x52e290000, 7, 1600, 900);
        const auto icon = RecurrentTargets::Place(0x59e780000, 3, 512, 512);
        targets.NoteFirstDraw(icon);
        for (std::uint32_t i = 0; i < RecurrentTargets::TIMES; ++i) {
            expect(targets.Contains(cube_depth), false, "too early");
            targets.NoteFirstDraw(cube_depth);
            targets.NoteFirstDraw(cube_depth); // two faces in one frame count once
            targets.TickFrame();
        }
        expect(targets.Contains(cube_depth), true, "remade every frame");
        expect(targets.Contains(main_depth), false, "another size at the same address");
        expect(targets.Contains(icon), false, "drawn once");
        for (std::uint64_t i = 0; i <= RecurrentTargets::WINDOW; ++i) targets.TickFrame();
        expect(targets.Contains(cube_depth), false, "forgotten");
        targets.NoteFirstDraw(cube_depth);
        expect(targets.Contains(cube_depth), false, "counts from one again");
        for (std::uint64_t i = 0; i < RecurrentTargets::MAX_TARGETS * 2; ++i) targets.NoteFirstDraw(i + 1);
    }

    // The frame's wait budget: half of what the GPU thread idled in the last one, up to 6 ms.
    {
        const auto expect = [](std::uint64_t idle_us, std::uint64_t left, const char* what) {
            ResetPendingWaitBudget(idle_us);
            if (PendingWaitBudgetRemaining() != left || PendingWaitBudgetLeft() != (left != 0))
                throw std::runtime_error(std::string{"wait budget: "} + what);
        };
        expect(0, 0, "a frame that kept the GPU thread busy");
        expect(1900, 0, "hardly any idle time");
        expect(5000, 2500, "some idle time");
        expect(20000, PSO_WAIT_BUDGET_US, "a light scene");
        AddPendingWait(4000);
        if (PendingWaitBudgetRemaining() != 2000) throw std::runtime_error("wait budget: spent");
        AddPendingWait(4000);
        if (PendingWaitBudgetLeft()) throw std::runtime_error("wait budget: overspent");
        if (DecideBudgetedDraw(0, mesh, PendingWaitBudgetLeft()) != Skip)
            throw std::runtime_error("wait budget: a mesh past it is left out");
        if (DecideBudgetedDraw(0, triangle, PendingWaitBudgetLeft()) != WaitFullScreen)
            throw std::runtime_error("wait budget: a pass past it still waits");
        SetPsoBudgetSlack(false);
        expect(0, PSO_WAIT_BUDGET_US, "slack off, the same in every frame");
        SetPsoBudgetSlack(true);
    }

    // Settings round trip.
    if (GetAsyncPipelines() != AsyncPipelines::Off || GetWaitSmallDraws() != 0)
        throw std::runtime_error("defaults are not off");
    SetAsyncPipelines(AsyncPipelines::Balanced);
    SetWaitSmallDraws(12);
    if (GetAsyncPipelines() != AsyncPipelines::Balanced || GetWaitSmallDraws() != 12)
        throw std::runtime_error("settings not kept");
    if (GetPipelineWorkers() != 0) throw std::runtime_error("pipeline workers not default");
    SetPipelineWorkers(6);
    if (GetPipelineWorkers() != 6) throw std::runtime_error("pipeline workers not kept");

    // Stats.
    for (int i = 0; i < 5; ++i) CountPendingDraw(Skip);
    CountPendingDraw(WaitSmall);
    CountPendingDraw(WaitFullScreen);
    CountPendingDraw(WaitFullScreen);
    CountPendingDraw(WaitNewTarget);
    const PendingDrawStats stats = GetPendingDrawStats();
    if (stats.skipped != 5 || stats.waited_small != 1 || stats.waited_full_screen != 2 ||
        stats.waited_new_target != 1)
        throw std::runtime_error("stats miscounted");
    std::cout << "PASS async pipelines: 30 decisions (balanced, full, small-draw threshold, indexed "
                 "passes), recurrent targets, "
                 "settings and stats\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
