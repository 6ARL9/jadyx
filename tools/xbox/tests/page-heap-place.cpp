// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// KPageHeap::AllocateAt and FindFreeRun (jit_expect_offset) against a plain table of pages, mixed
// with the block allocations and frees of the kernel. Build it with src/core/hle/kernel/k_page_heap.cpp
// and the include paths of the core library.

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "core/hle/kernel/k_page_heap.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

using namespace Kernel;

int main() {
    // Not aligned to the larger blocks at either end, as the application pool is.
    constexpr u64 Base = 0x80000000ull + 0x12D5000;
    constexpr size_t Pages = (400ull << 20) / PageSize + 37;
    std::mt19937_64 rng{3};
    for (int round = 0; round < 6; ++round) {
        KPageHeap heap;
        const size_t management = KPageHeap::CalculateManagementOverheadSize(Pages * PageSize);
        // A management address past any of the host's, for the check that its tables fit.
        heap.Initialize(Base, Pages * PageSize, u64{1} << 62, management);
        heap.Free(Base, Pages);
        std::vector<bool> used(Pages);
        std::vector<std::pair<size_t, size_t>> pieces;
        const auto take = [&](u64 address, size_t count) {
            const size_t first = (address - Base) / PageSize;
            for (size_t i = first; i < first + count; ++i) {
                CHECK(!used[i]);
                used[i] = true;
            }
            pieces.emplace_back(first, count);
        };
        const auto free_run = [&](size_t count) -> u64 {
            size_t run = 0;
            for (size_t i = 0; i < Pages; ++i) {
                run = used[i] ? 0 : run + 1;
                if (run == count) {
                    return Base + (i + 1 - count) * PageSize;
                }
            }
            return 0;
        };
        for (int step = 0; step < 1500; ++step) {
            const size_t count = 1 + rng() % (rng() % 4 == 0 ? 20000 : 300);
            switch (rng() % 5) {
            case 0: {
                const size_t first = rng() % Pages;
                bool is_free = first + count <= Pages;
                for (size_t i = first; is_free && i < first + count; ++i) {
                    is_free = !used[i];
                }
                const bool took = heap.AllocateAt(Base + first * PageSize, count);
                CHECK(took == is_free);
                if (took) {
                    take(Base + first * PageSize, count);
                }
                break;
            }
            case 1: {
                const u64 place = GetInteger(heap.FindFreeRun(count));
                CHECK(place == free_run(count));
                if (place != 0) {
                    CHECK(heap.AllocateAt(place, count));
                    take(place, count);
                }
                break;
            }
            case 2: {
                const s32 index = static_cast<s32>(rng() % 4);
                const u64 block = GetInteger(heap.AllocateBlock(index, rng() % 2 != 0));
                if (block != 0) {
                    take(block, KPageHeap::GetBlockNumPages(index));
                }
                break;
            }
            default:
                if (!pieces.empty()) {
                    const size_t which = rng() % pieces.size();
                    const auto [first, size] = pieces[which];
                    pieces[which] = pieces.back();
                    pieces.pop_back();
                    heap.Free(Base + first * PageSize, size);
                    for (size_t i = first; i < first + size; ++i) {
                        used[i] = false;
                    }
                }
                break;
            }
            size_t free_pages = 0;
            for (const bool page : used) {
                free_pages += !page;
            }
            CHECK(heap.GetFreeSize() == free_pages * PageSize);
        }
        CHECK(!heap.AllocateAt(Base - PageSize, 1));
        CHECK(!heap.AllocateAt(Base + Pages * PageSize, 1));
        CHECK(!heap.AllocateAt(Base, 0));
    }
    std::puts("PASS");
}
