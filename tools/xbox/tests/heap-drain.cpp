// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -Isrc tools/xbox/tests/heap-drain.cpp
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

#include "video_core/renderer_d3d12/d3d12_heap_drain.h"

using D3D12::HeapDrain;

namespace {
constexpr std::uint64_t MiB = 1ULL << 20;
constexpr std::uint64_t HEAP = 32 * MiB;
constexpr std::uint64_t NO = HeapDrain::NO_HEAP;

std::size_t Pick(std::vector<std::uint64_t> used) {
    return HeapDrain::Pick(used, HEAP);
}

/// The pool's placement (fullest heap with room, tightest range) with buffers that come and go
/// around a load, with and without draining.
struct Pool {
    struct Buffer {
        std::size_t heap;
        std::uint64_t offset, bytes;
    };
    std::vector<std::map<std::uint64_t, std::uint64_t>> free_ranges;
    std::vector<std::uint64_t> used;
    std::map<int, Buffer> buffers;
    std::size_t draining = HeapDrain::NONE;
    int next_id = 0;
    std::uint64_t moved = 0;

    bool Place(int id, std::uint64_t bytes, bool grow) {
        std::size_t best = HeapDrain::NONE;
        std::uint64_t best_offset = 0, best_free = NO, best_waste = NO;
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (used[i] == NO || i == draining) continue;
            const std::uint64_t room = HEAP - used[i];
            if (room < bytes || room > best_free) continue;
            for (const auto& [offset, range] : free_ranges[i]) {
                if (range < bytes) continue;
                if (room < best_free || range - bytes < best_waste) {
                    best = i, best_offset = offset, best_free = room, best_waste = range - bytes;
                }
            }
        }
        if (best == HeapDrain::NONE) {
            if (!grow) return false;
            const auto slot = std::ranges::find(used, NO);
            best = static_cast<std::size_t>(slot - used.begin());
            if (slot == used.end()) {
                used.push_back(0);
                free_ranges.emplace_back();
            }
            used[best] = 0;
            free_ranges[best] = {{0, HEAP}};
            best_offset = 0;
        }
        auto& ranges = free_ranges[best];
        const std::uint64_t range = ranges.at(best_offset);
        ranges.erase(best_offset);
        if (range > bytes) ranges.emplace(best_offset + bytes, range - bytes);
        used[best] += bytes;
        buffers[id] = {best, best_offset, bytes};
        return true;
    }
    void Free(int id) {
        const Buffer b = buffers.at(id);
        buffers.erase(id);
        auto& ranges = free_ranges[b.heap];
        std::uint64_t offset = b.offset, size = b.bytes;
        auto next = ranges.lower_bound(offset);
        if (next != ranges.begin()) {
            const auto prev = std::prev(next);
            if (prev->first + prev->second == offset) {
                offset = prev->first, size += prev->second;
                ranges.erase(prev);
            }
        }
        next = ranges.lower_bound(offset);
        if (next != ranges.end() && offset + size == next->first) {
            size += next->second;
            ranges.erase(next);
        }
        ranges.emplace(offset, size);
        used[b.heap] -= b.bytes;
    }
    void Trim() {
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (used[i] == 0) used[i] = NO, free_ranges[i].clear();
        }
    }
    /// One frame of draining. False when the heap could not be emptied.
    bool Drain() {
        if (draining == HeapDrain::NONE) draining = HeapDrain::Pick(used, HEAP);
        if (draining == HeapDrain::NONE) return true;
        std::uint64_t bytes = 0;
        std::vector<int> ids;
        for (const auto& [id, b] : buffers) {
            if (b.heap != draining) continue;
            ids.push_back(id);
            bytes += b.bytes;
            if (ids.size() == HeapDrain::BUFFERS_PER_FRAME || bytes >= HeapDrain::BYTES_PER_FRAME)
                break;
        }
        for (const int id : ids) {
            const std::uint64_t size = buffers.at(id).bytes;
            const Buffer old = buffers.at(id);
            if (!Place(id, size, false)) {
                buffers[id] = old;
                draining = HeapDrain::NONE;
                return false;
            }
            const Buffer now = buffers.at(id);
            buffers[id] = old;
            Free(id);
            buffers[id] = now;
            moved += size;
        }
        if (used[draining] == 0) draining = HeapDrain::NONE;
        return true;
    }
    std::uint64_t Bytes() const {
        std::uint64_t total = 0;
        for (const std::uint64_t u : used) total += u == NO ? 0 : HEAP;
        return total;
    }
    std::uint64_t Live() const {
        std::uint64_t total = 0;
        for (const std::uint64_t u : used) total += u == NO ? 0 : u;
        return total;
    }
};

Pool Session(bool drain) {
    std::mt19937 random{7};
    Pool pool;
    const auto size = [&] {
        const std::uint64_t pages = 1 + random() % (random() % 6 == 0 ? 64 : 12);
        return pages * 64 * 1024;
    };
    std::vector<int> ids;
    // A load up to 350 MiB; two buffers in three go soon after, and the rest stay for good. Play
    // then brings short-lived ones, some 30 MiB at a time.
    while (pool.Live() < 350 * MiB) {
        pool.Place(pool.next_id, size(), true);
        ids.push_back(pool.next_id++);
    }
    std::erase_if(ids, [&](int id) {
        const bool gone = random() % 3 != 0;
        if (gone) pool.Free(id);
        return gone;
    });
    std::vector<int> play;
    std::uint64_t next_drain = 0;
    for (std::uint64_t frame = 0; frame < 6000; ++frame) {
        if (frame % 3 == 0) {
            pool.Place(pool.next_id, size(), true);
            play.push_back(pool.next_id++);
        }
        if (play.size() > 60) {
            const std::size_t i = random() % play.size();
            pool.Free(play[i]);
            play[i] = play.back();
            play.pop_back();
        }
        if (drain && frame >= next_drain) {
            const bool busy = pool.draining != HeapDrain::NONE;
            const bool moved = pool.Drain();
            if (!moved) next_drain = frame + HeapDrain::RETRY_FRAMES;
            else if (busy && pool.draining == HeapDrain::NONE)
                next_drain = frame + HeapDrain::NEXT_FRAMES;
        }
        if (frame % 60 == 0) pool.Trim();
    }
    pool.Trim();
    return pool;
}
} // Anonymous namespace

int main() {
    assert(Pick({}) == HeapDrain::NONE && Pick({4 * MiB}) == HeapDrain::NONE);
    // The others need room for it and the slack: 28 + 32 MiB free is not 4 + 32 with 28 only.
    assert(Pick({4 * MiB, 4 * MiB}) == HeapDrain::NONE);
    assert(Pick({4 * MiB, 0, NO}) == HeapDrain::NONE); // 32 free, 36 needed
    assert(Pick({4 * MiB, 8 * MiB, 16 * MiB}) == 0);   // 40 free
    assert(Pick({16 * MiB, NO, 8 * MiB, 2 * MiB}) == 3);
    assert(Pick({NO, NO}) == HeapDrain::NONE);
    // Full heaps: nothing to gain.
    assert(Pick({30 * MiB, 30 * MiB, 30 * MiB, 28 * MiB}) == HeapDrain::NONE);

    const Pool before = Session(false);
    const Pool after = Session(true);
    std::printf("sin mover: %llu MiB para %llu; moviendo: %llu MiB para %llu (%llu MiB movidos)\n",
                static_cast<unsigned long long>(before.Bytes() / MiB),
                static_cast<unsigned long long>(before.Live() / MiB),
                static_cast<unsigned long long>(after.Bytes() / MiB),
                static_cast<unsigned long long>(after.Live() / MiB),
                static_cast<unsigned long long>(after.moved / MiB));
    assert(after.Bytes() <= after.Live() + 3 * HEAP && after.Bytes() < before.Bytes());
    // Every buffer is where its heap says: nothing lost or doubled by the moves.
    std::vector<std::uint64_t> sum(after.used.size());
    for (const auto& [id, b] : after.buffers) sum[b.heap] += b.bytes;
    for (std::size_t i = 0; i < sum.size(); ++i) {
        assert(after.used[i] == NO ? sum[i] == 0 : sum[i] == after.used[i]);
    }
    std::puts("PASS: heap drain (pick, slack, a session around a load)");
}
