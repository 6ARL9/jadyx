// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The checks must run in any configuration: an NDEBUG build would otherwise pass vacuously.
#undef NDEBUG
#include <cassert>
#include <iostream>
#include <vector>
#include "common/lru_cache.h"
#include "video_core/renderer_d3d12/d3d12_cache_policy.h"
#include "video_core/texture_cache/gc_walk.h"
using VideoCommon::GcVisit;
using VideoCommon::GcWalk;
namespace {
constexpr u64 MiB = 1024 * 1024;
struct Traits {
    using ObjectType = size_t;
    using TickType = u64;
};
using Lru = Common::LeastRecentlyUsedCache<Traits>;
struct Image {
    size_t lru{};
    bool stays{}; ///< a render target: never evicted here
    bool alive{true};
};
struct Cache {
    Lru lru;
    std::vector<Image> images;
    void Add(u64 tick, bool stays) {
        images.push_back({.stays = stays});
        images.back().lru = lru.Insert(images.size() - 1, tick);
    }
    void Evict(size_t id) {
        assert(images[id].alive && !images[id].stays);
        images[id].alive = false;
        lru.Free(images[id].lru);
    }
    [[nodiscard]] size_t Left() const {
        size_t left = 0;
        for (const Image& image : images) left += image.alive && !image.stays;
        return left;
    }
};
void Spin(std::chrono::nanoseconds time) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < time) {}
}
} // namespace
int main() {
    {
        // The list goes on from a tick, oldest first, and ends at the newest one asked for.
        Lru lru;
        for (u64 tick = 1; tick <= 10; ++tick) lru.Insert(static_cast<size_t>(tick), tick);
        std::vector<size_t> seen;
        lru.ForEachItemFrom(4, 7, [&](size_t id, u64 tick) {
            assert(id == tick);
            seen.push_back(id);
            return false;
        });
        assert((seen == std::vector<size_t>{4, 5, 6, 7}));
        lru.ForEachItemFrom(11, 20, [&](size_t, u64) { assert(false); return true; });
    }
    {
        // Few evictions a frame with four render targets in front: all the others go in the end.
        Cache cache;
        for (int i = 0; i < 4; ++i) cache.Add(1, true);
        for (u64 i = 0; i < 1000; ++i) cache.Add(2 + i, false);
        GcWalk walk;
        int frames = 0;
        for (; cache.Left() != 0; ++frames) {
            assert(frames < 260);
            int iterations = 4;
            walk.Run(cache.lru, 5000, 0, 15, [&](size_t id) {
                if (iterations == 0) return GcVisit::Stop;
                if (cache.images[id].stays) return GcVisit::Kept;
                --iterations;
                cache.Evict(id);
                return GcVisit::Evicted;
            });
        }
        assert(frames >= 250);
    }
    for (const bool same_tick : {false, true}) {
        // 6000 images that stay, each slow to look at, in front of 300 that may go: the time of a
        // frame ends among the first, and a walk from the oldest each time would never pass them.
        Cache cache;
        for (u64 i = 0; i < 6000; ++i) cache.Add(same_tick ? 1 : 1 + i, true);
        for (u64 i = 0; i < 300; ++i) cache.Add(same_tick ? 1 : 7000 + i, false);
        GcWalk walk;
        int frames = 0;
        for (; cache.Left() != 0; ++frames) {
            assert(frames < 400);
            size_t looked = 0;
            const auto start = std::chrono::steady_clock::now();
            walk.Run(cache.lru, 10000, 300, 15, [&](size_t id) {
                ++looked;
                Spin(std::chrono::nanoseconds{300});
                if (cache.images[id].stays) return GcVisit::Kept;
                cache.Evict(id);
                return GcVisit::Evicted;
            });
            (void)start;
            assert(looked != 0 && looked < 6000);
        }
        assert(frames > 2);
    }
    {
        // Images used again meanwhile move to the end, and no walk looks at what is too new.
        Cache cache;
        for (u64 i = 0; i < 100; ++i) cache.Add(1 + i, true);
        GcWalk walk;
        std::vector<size_t> seen;
        const auto look = [&](size_t limit) {
            return [&seen, limit, count = size_t{}](size_t id) mutable {
                if (count++ == limit) return GcVisit::Stop;
                seen.push_back(id);
                return GcVisit::Kept;
            };
        };
        walk.Run(cache.lru, 1000, 0, 15, look(10)); // 0 to 9; goes on at 10
        cache.lru.Touch(cache.images[10].lru, 2000);
        cache.lru.Touch(cache.images[11].lru, 2000);
        walk.Run(cache.lru, 1000, 0, 15, look(3)); // 12 to 14
        assert(seen.size() == 13 && seen[9] == 9 && seen[10] == 12 && seen[12] == 14);
        seen.clear();
        walk.Run(cache.lru, 1000, 0, 15, look(1000)); // the rest, 15 to 99, not 10 and 11
        assert(seen.size() == 85 && seen.front() == 15 && seen.back() == 99);
        seen.clear();
        walk.Run(cache.lru, 1000, 0, 15, look(1)); // and from the oldest again
        assert(seen.size() == 1 && seen[0] == 0);
    }
    {
        // A round that evicts nothing is followed by a rest; one with a few evictions by a shorter
        // one; one with many by none. Without a time limit there is no rest at all.
        Cache cache;
        for (u64 i = 0; i < 1000; ++i) cache.Add(1 + i, true);
        const auto frames_until_next = [&cache](u64 budget, int evictions) {
            GcWalk walk;
            const auto round = [&](int evict) {
                size_t looked = 0;
                walk.Run(cache.lru, 5000, budget, 15, [&](size_t) {
                    ++looked;
                    return evict-- > 0 ? GcVisit::Evicted : GcVisit::Kept;
                });
                return looked;
            };
            assert(round(evictions) == 1000);
            int frames = 0;
            while (round(0) == 0) ++frames;
            return frames;
        };
        assert(frames_until_next(1'000'000, 0) == 15);
        assert(frames_until_next(1'000'000, 5) == 5);
        assert(frames_until_next(1'000'000, 100) == 0);
        assert(frames_until_next(0, 0) == 0);
    }
    {
        using namespace D3D12;
        const auto at = [](u64 free) {
            return CacheMemorySnapshot{(5120 - free) * MiB, 5120 * MiB, 0, 0};
        };
        // texture_idle_s=240: 4 minutes at any speed, one frame in 8, nothing with memory to spare.
        const auto idle = IdleTexturePolicy(240, 33'333, at(700), 8);
        assert(!idle.high_priority && !idle.aggressive && idle.max_downloads == 0);
        assert(idle.min_age == 7200 && idle.iterations == 4 && !idle.count_kept);
        assert(IdleTexturePolicy(240, 16'667, at(700), 8).min_age == 14399);
        assert(IdleTexturePolicy(240, 0, at(700), 8).min_age == 7199);
        assert(IdleTexturePolicy(240, 5'000'000, at(700), 8).min_age == 960);
        assert(IdleTexturePolicy(240, 33'333, at(700), 9).iterations == 0);
        assert(IdleTexturePolicy(240, 33'333, at(1300), 8).iterations == 0);
        assert(IdleTexturePolicy(240, 33'333, {}, 8).iterations == 4); // unknown: as if short
        // system_trim_free_mib=320: Critical and Emergency before the system empties the app.
        SetSystemTrimFreeMib(320);
        SetTexturePressureMib(576);
        CachePressureController c;
        assert(c.Update(at(577)) == CachePressure::Normal);
        assert(c.Update(at(576)) == CachePressure::Pressure);
        assert(c.Update(at(448)) == CachePressure::Critical);
        assert(c.Update(at(575)) == CachePressure::Critical);
        assert(c.Update(at(320)) == CachePressure::Emergency);
        assert(c.Update(at(383)) == CachePressure::Emergency);
        assert(c.Update(at(384)) == CachePressure::Critical);
        assert(c.Update(at(576)) == CachePressure::Pressure);
        assert(c.Update(at(704)) == CachePressure::Normal);
        SetTexturePressureMib(448); // never below Critical
        CachePressureController low;
        assert(low.Update(at(449)) == CachePressure::Normal);
        assert(low.Update(at(448)) == CachePressure::Critical);
        SetSystemTrimFreeMib(0);
        CachePressureController before;
        assert(before.Update(at(385)) == CachePressure::Pressure);
        assert(before.Update(at(384)) == CachePressure::Critical);
        assert(before.Update(at(192)) == CachePressure::Emergency);
    }
    std::cout << "PASS: walks that go on where they stopped, idle textures, levels above the system's line\n";
}
