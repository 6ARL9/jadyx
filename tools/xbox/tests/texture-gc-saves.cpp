// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// What the GPU wrote and nobody uses: nothing is lost whatever the order in which images of the same memory
// go, the ones on their way finish soon, and a pass stops when its time is up.
// g++ -std=c++20 -I src tools/xbox/tests/texture-gc-saves.cpp && ./a.out
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <map>
#include <random>
#include <thread>
#include "video_core/renderer_d3d12/d3d12_cache_policy.h"
#include "video_core/texture_cache/gc_saves.h"
using namespace VideoCommon;
namespace {
struct Alias {
    int id;
};
struct Image {
    u64 gpu_addr{}, guest_size_bytes{}, modification_tick{};
    std::size_t channel{};
    bool gpu{true}; ///< the GPU wrote it, and the guest's memory has not got it
    std::vector<Alias> aliased_images;
    std::vector<u64> bytes; ///< for each unit of memory, the write its contents are of
    [[nodiscard]] bool IsSafeGpuCopy() const {
        return gpu;
    }
};
/// Images over one memory, as the texture cache has them: each knows the ones it shares memory
/// with, and gets their newer contents before it is used.
struct Cache {
    std::map<int, Image> images;
    std::vector<u64> memory = std::vector<u64>(64);
    std::vector<u64> newest = std::vector<u64>(64); ///< what a reader has to find
    u64 tick{};
    int next{1};

    void Sync(int id) {
        Image& image = images[id];
        std::vector<int> newer;
        for (const Alias& alias : image.aliased_images)
            if (images[alias.id].modification_tick > image.modification_tick) newer.push_back(alias.id);
        std::sort(newer.begin(), newer.end(), [&](int a, int b) {
            return images[a].modification_tick < images[b].modification_tick;
        });
        for (const int other : newer) {
            const Image& from = images[other];
            for (u64 at = std::max(from.gpu_addr, image.gpu_addr);
                 at < std::min(from.gpu_addr + from.guest_size_bytes, image.gpu_addr + image.guest_size_bytes); ++at)
                image.bytes[at - image.gpu_addr] = from.bytes[at - from.gpu_addr];
            image.modification_tick = from.modification_tick;
            image.gpu |= from.gpu;
        }
    }
    int Make(u64 begin, u64 size) {
        const int id = next++;
        Image& image = images[id];
        image.gpu_addr = begin;
        image.guest_size_bytes = size;
        image.gpu = false;
        image.bytes.assign(memory.begin() + begin, memory.begin() + begin + size);
        for (auto& [other_id, other] : images) {
            if (other_id == id || other.gpu_addr >= begin + size || other.gpu_addr + other.guest_size_bytes <= begin) continue;
            other.aliased_images.push_back({id});
            image.aliased_images.push_back({other_id});
        }
        Sync(id);
        return id;
    }
    void Draw(int id) {
        Sync(id);
        Image& image = images[id];
        image.modification_tick = ++tick;
        image.gpu = true;
        for (u64 i = 0; i < image.guest_size_bytes; ++i) image.bytes[i] = newest[image.gpu_addr + i] = tick;
    }
    void Drop(int id, bool save) {
        const Image& image = images[id];
        if (save) std::copy(image.bytes.begin(), image.bytes.end(), memory.begin() + image.gpu_addr);
        for (const Alias& alias : image.aliased_images)
            std::erase_if(images[alias.id].aliased_images, [&](const Alias& other) { return other.id == id; });
        images.erase(id);
    }
    void Check() {
        const int reader = Make(0, 64);
        assert(images[reader].bytes == newest);
        Drop(reader, false);
    }
};
} // namespace
int main() {
    { // The squares of the ground: two of one size each, inside the one that is sampled.
        Cache cache;
        const int first = cache.Make(0, 16), second = cache.Make(16, 8);
        cache.Draw(first);
        cache.Draw(second);
        const int whole = cache.Make(0, 32);
        const auto get = [&](int id) -> const Image& { return cache.images[id]; };
        assert(SaveNeedOf(cache.images[first], get) == GcSaveNeed::Covered);
        assert(SaveNeedOf(cache.images[second], get) == GcSaveNeed::Covered);
        assert(SaveNeedOf(cache.images[whole], get) == GcSaveNeed::Wait);
        cache.Drop(first, false);
        cache.Drop(second, false);
        assert(SaveNeedOf(cache.images[whole], get) == GcSaveNeed::Save);
        cache.Check();
        cache.Drop(whole, true);
        cache.Check();
        // Another address space may have other memory at that address.
        const int one = cache.Make(0, 8), other = cache.Make(0, 16);
        cache.Draw(one);
        cache.Sync(other);
        cache.images[other].channel = 1;
        assert(SaveNeedOf(cache.images[one], get) == GcSaveNeed::Save);
    }
    { // Any images, drawn to, read and dropped in any order: a reader always finds the newest.
        std::mt19937 random{7};
        u32 saved = 0, covered = 0, waited = 0;
        for (u32 round = 0; round < 400; ++round) {
            Cache cache;
            for (u32 step = 0; step < 120; ++step) {
                const u32 what = random() % 10;
                if (cache.images.empty() || (what < 2 && cache.images.size() < 8)) {
                    const u64 begin = random() % 60;
                    cache.Make(begin, 1 + random() % (64 - begin));
                    continue;
                }
                const int id = std::next(cache.images.begin(), random() % cache.images.size())->first;
                if (what < 5) {
                    cache.Draw(id);
                } else if (what < 6) {
                    cache.Sync(id);
                } else {
                    const Image& image = cache.images[id];
                    if (!image.IsSafeGpuCopy()) { // the texture GC's other walks
                        cache.Drop(id, false);
                        cache.Check();
                        continue;
                    }
                    switch (SaveNeedOf(image, [&](int other) -> const Image& { return cache.images[other]; })) {
                    case GcSaveNeed::Save: cache.Drop(id, true); ++saved; break;
                    case GcSaveNeed::Covered: cache.Drop(id, false); ++covered; break;
                    case GcSaveNeed::Wait: ++waited; break;
                    }
                }
                cache.Check();
            }
        }
        std::printf("%u saved, %u covered, %u waited\n", saved, covered, waited);
        assert(saved > 1000 && covered > 1000 && waited > 1000);
    }
    { // Two frames for the GPU to copy each; all of them gone soon after.
        GcSaves<int> saves;
        std::map<int, int> asked;
        for (int id = 1; id <= 32; ++id) { saves.Add(id); asked[id] = 0; }
        u32 done = 0;
        const auto step = [&](int id) { return ++asked[id] < 3 ? GcSave::Waiting : (++done, GcSave::Done); };
        for (u32 frame = 0; frame < 3; ++frame) saves.Run(1'000'000, step);
        assert(done == 32 && saves.Size() == 0);
        // Time is up after the first that takes it, and the rest keep their order.
        for (int id = 1; id <= 4; ++id) saves.Add(id);
        std::vector<int> order;
        const auto slow = [&](int id) {
            order.push_back(id);
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
            return GcSave::Done;
        };
        saves.Run(500, slow);
        assert(order == std::vector<int>{1} && saves.Size() == 3);
        saves.Run(500, slow);
        assert((order == std::vector<int>{1, 2}) && saves.Size() == 2);
        // Deleted by others, before and during a pass.
        saves.Forget(3);
        saves.Add(5);
        std::vector<int> seen;
        saves.Run(1'000'000, [&](int id) {
            seen.push_back(id);
            saves.Forget(id);
            saves.Forget(5);
            return GcSave::Done;
        });
        assert(seen == std::vector<int>{4} && saves.Size() == 0);
    }
    // Seconds in frames, whatever the frames take.
    static_assert(D3D12::SaveAge(0, 50'000) == 0 && D3D12::SaveAge(10, 50'000) == 200);
    static_assert(D3D12::SaveAge(10, 0) == 299 && D3D12::SaveAge(3, 1'000'000) == 12);
    D3D12::SetTextureSaveIdleSeconds(1);
    assert(D3D12::texture_save_idle_s == 3);
    D3D12::SetTextureSaveIdleSeconds(0);
    assert(D3D12::texture_save_idle_s == 0);
    std::puts("texture-gc-saves PASS");
}
