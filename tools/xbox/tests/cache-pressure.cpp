// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The checks must run in any configuration: an NDEBUG build would otherwise pass vacuously.
#undef NDEBUG
#include <cassert>
#include <limits>
#include <iostream>
#include "video_core/renderer_d3d12/d3d12_cache_policy.h"
using namespace D3D12;
constexpr u64 MiB = 1024*1024;
int main() {
    CachePressureController c;
    auto sample = [](u64 free) { return CacheMemorySnapshot{5120*MiB-free,5120*MiB,530*MiB,3447*MiB}; };
    // A large CPU/JIT allocation is not GPU usage: 800 MiB actual headroom is normal.
    assert(c.Update(sample(800*MiB)) == CachePressure::Normal);
    assert(c.Update(sample(768*MiB)) == CachePressure::Pressure);
    assert(c.Update(sample(850*MiB)) == CachePressure::Pressure);
    assert(c.Update(sample(896*MiB)) == CachePressure::Normal);
    assert(c.Update(sample(384*MiB)) == CachePressure::Critical);
    assert(c.Update(sample(480*MiB)) == CachePressure::Critical);
    assert(c.Update(sample(512*MiB)) == CachePressure::Pressure);
    assert(c.Update(sample(192*MiB)) == CachePressure::Emergency);
    assert(c.Update(sample(240*MiB)) == CachePressure::Emergency);
    assert(c.Update(sample(256*MiB)) == CachePressure::Critical);
    auto exhausted = sample(0); exhausted.app_used += MiB;
    assert(exhausted.AppFree() == 0);
    assert(c.Update(exhausted) == CachePressure::Emergency);
    assert(c.Update({}) == CachePressure::Emergency); // failed queries do not relax pressure
    CachePressureController gpu;
    assert(gpu.Update({0,0,970*MiB,1000*MiB}) == CachePressure::Emergency);
    assert(gpu.Update({0,0,950*MiB,1000*MiB}) == CachePressure::Emergency);
    assert(gpu.Update({0,0,920*MiB,1000*MiB}) == CachePressure::Critical);
    assert(gpu.Update({0,0,850*MiB,1000*MiB}) == CachePressure::Pressure);
    assert(gpu.Update({0,0,750*MiB,1000*MiB}) == CachePressure::Normal);
    // OS budget shrink must trigger even when the app has ample CPU RAM.
    assert(gpu.Update({1000*MiB,5120*MiB,530*MiB,540*MiB}) == CachePressure::Emergency);
    CachePressureController large;
    const auto maximum = std::numeric_limits<u64>::max();
    assert(large.Update({0,0,maximum,maximum}) == CachePressure::Emergency);
    auto critical = c.Policy(CachePressure::Critical,true);
    auto emergency = c.Policy(CachePressure::Emergency,true);
    assert(critical.min_age == 60 && critical.max_downloads == 1 && critical.time_budget_us == 1000);
    assert(emergency.min_age == 10 && emergency.max_downloads == 1 && emergency.time_budget_us == 1000);
    const auto recovery = c.Policy(CachePressure::Emergency, true, true);
    assert(recovery.max_downloads == 40 && recovery.time_budget_us == 0);
    assert(!c.RequiresImmediateRecovery(sample(64*MiB)));
    assert(c.RequiresImmediateRecovery(sample(64*MiB-1)));
    assert(!c.RequiresImmediateRecovery({0, 0, 999*MiB, 1000*MiB}));
    assert(c.RequiresImmediateRecovery({0, 0, 1000*MiB, 1000*MiB}));
    assert(!c.RequiresImmediateRecovery({}));
    assert(!c.Policy(CachePressure::Critical,false).aggressive);
    assert(c.Policy(CachePressure::Normal,false).min_age >= critical.min_age);
    // A coordinator yield evicts clean idle textures sooner, never downloads a render target.
    const auto yield = CachePressureController::YieldPolicy();
    assert(yield.high_priority && !yield.aggressive && yield.max_downloads == 0);
    assert(yield.min_age < c.Policy(CachePressure::Pressure,false).min_age);
    assert(yield.iterations > c.Policy(CachePressure::Pressure,false).iterations);
    // Texture cap: the heaps may hold the app headroom above the line, never less than the floor.
    constexpr u64 floor = 768*MiB, line = 2192*MiB;
    const auto room = [](u64 used) { return CacheMemorySnapshot{used*MiB,5120*MiB,0,0}; };
    assert(TextureCapForHeadroom(floor, line, 500*MiB, room(2000)) == 1428*MiB); // light game
    assert(TextureCapForHeadroom(floor, line, 1428*MiB, room(2928)) == 1428*MiB); // grown into it
    assert(TextureCapForHeadroom(floor, line, 300*MiB, room(4000)) == floor); // heavy game
    assert(TextureCapForHeadroom(floor, line, 900*MiB, room(5120)) == floor); // exhausted
    assert(TextureCapForHeadroom(floor, line, 900*MiB, room(5200)) == floor); // over the limit
    assert(TextureCapForHeadroom(floor, line, 900*MiB, {}) == floor); // unknown limit
    assert(TextureCapForHeadroom(floor, 0, 0, room(0)) == floor); // growth off
    assert(TextureCapForHeadroom(0, line, 0, room(0)) == 0); // cap off
    // The GPU budget bounds it too, at the Normal exit: a quarter of the budget left.
    assert(TextureCapForHeadroom(floor, line, 1000*MiB, {0,5120*MiB,1000*MiB,4000*MiB}) ==
           3000*MiB);
    assert(TextureCapForHeadroom(floor, line, 1000*MiB, {0,5120*MiB,3500*MiB,4000*MiB}) == floor);
    {
        // texture_pressure_mib=480: a game that plays with 500-700 MiB free is not under pressure.
        constexpr u64 M = 1024 * 1024;
        const auto at = [](u64 free) {
            return D3D12::CacheMemorySnapshot{(5120 - free) * M, 5120 * M, 0, 0};
        };
        D3D12::SetTexturePressureMib(480);
        D3D12::CachePressureController lowered;
        assert(lowered.Update(at(520)) == D3D12::CachePressure::Normal);
        assert(lowered.Update(at(480)) == D3D12::CachePressure::Pressure);
        assert(lowered.Update(at(600)) == D3D12::CachePressure::Pressure); // until 608
        assert(lowered.Update(at(608)) == D3D12::CachePressure::Normal);
        assert(lowered.Update(at(384)) == D3D12::CachePressure::Critical);
        assert(lowered.Update(at(192)) == D3D12::CachePressure::Emergency);
        D3D12::SetTexturePressureMib(0); // clamped above Critical
        assert(D3D12::texture_pressure_mib == 448);
        D3D12::SetTexturePressureMib(768);
        D3D12::CachePressureController standard;
        assert(standard.Update(at(768)) == D3D12::CachePressure::Pressure);
        assert(standard.Update(at(895)) == D3D12::CachePressure::Pressure);
        assert(standard.Update(at(896)) == D3D12::CachePressure::Normal);
    }
    {
        // texture_age_by_time=1: a slow game keeps an unused texture as long as one at 30 fps.
        const auto idle = CachePressureController::Policy(CachePressure::Pressure, false);
        const auto same = [](const auto& a, const auto& b) {
            return a.high_priority == b.high_priority && a.aggressive == b.aggressive &&
                   a.min_age == b.min_age && a.iterations == b.iterations &&
                   a.time_budget_us == b.time_budget_us && a.max_downloads == b.max_downloads;
        };
        assert(same(PolicyForFrameTime(idle, 0), idle));      // not measured yet
        assert(same(PolicyForFrameTime(idle, 16'667), idle)); // 60 fps
        assert(same(PolicyForFrameTime(idle, 33'334), idle)); // 30 fps
        const auto slow = PolicyForFrameTime(idle, 133'336); // 7.5 fps: 4 s are 30 frames
        assert(slow.min_age == 30 && slow.iterations == 32 && slow.time_budget_us == 4000);
        assert(slow.high_priority && !slow.aggressive && slow.max_downloads == 0);
        const auto crawl = PolicyForFrameTime(idle, 5'000'000); // the ages stop at 4 fps
        assert(crawl.min_age == 15 && crawl.iterations == 64);
        const auto urgent =
            PolicyForFrameTime(c.Policy(CachePressure::Emergency, true), 266'672);
        assert(urgent.min_age == 8 && urgent.max_downloads == 1); // never what the GPU still reads
        // No budget means no limit, at any speed.
        assert(PolicyForFrameTime(c.Policy(CachePressure::Emergency, true, true), 266'672)
                   .time_budget_us == 0);
        // One long frame does not shorten the ages by much; a slow stretch does.
        FrameTimeAverage time;
        for (int i = 0; i < 60; ++i) time.Frame(33'333);
        time.Frame(2'000'000);
        assert(time.Microseconds() < 65'000);
        for (int i = 0; i < 60; ++i) time.Frame(33'333);
        assert(time.Microseconds() < 34'500);
        for (int i = 0; i < 80; ++i) time.Frame(140'000);
        assert(time.Microseconds() > 135'000);
    }
    // By need: 30 s with nothing missing, half for each 64 MiB, and never sooner than the policy.
    static_assert(UnusedTimeForNeed(0) == 30'000'000 && UnusedTimeForNeed(32*MiB) == 22'500'000);
    static_assert(UnusedTimeForNeed(64*MiB) == 15'000'000 && UnusedTimeForNeed(128*MiB) == 7'500'000);
    for (u64 missing = 0; missing < 700; ++missing) {
        assert(UnusedTimeForNeed((missing + 1)*MiB) <= UnusedTimeForNeed(missing*MiB));
        assert(UnusedTimeForNeed((missing + 1)*MiB) * 100 >= UnusedTimeForNeed(missing*MiB) * 97);
    }
    {
        const auto critical = CachePressureController::Policy(CachePressure::Critical, true);
        const auto calm = PolicyForNeed(critical, 600*MiB, 576*MiB, 50'000);
        assert(calm.min_age == 600 && calm.iterations == critical.iterations);
        assert(PolicyForNeed(critical, 480*MiB, 576*MiB, 50'000).min_age == 225);
        assert(PolicyForNeed(critical, 100*MiB, 576*MiB, 33'334).min_age == critical.min_age);
        assert(PolicyForNeed(critical, 0, 576*MiB, 0).min_age == critical.min_age);
    }
    std::cout << "PASS: independent domains, app/GPU budget exhaustion, hysteresis, query failure, overflow, emergency recovery policy, headroom texture cap and ages by time\n";
}
