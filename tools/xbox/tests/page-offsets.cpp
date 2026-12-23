// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -I src tools/xbox/tests/page-offsets.cpp

#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>

#include "common/page_offsets.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

int main() {
    // Against a plain table of pages, with the pieces mapped, remapped and unmapped at random.
    constexpr u64 Pages = 256;
    std::mt19937 rng{7};
    for (int round = 0; round < 40; ++round) {
        Common::PageOffsets offsets;
        std::vector<u64> table(Pages);
        for (int step = 0; step < 400; ++step) {
            const u64 begin = rng() % Pages;
            const u64 end = begin + rng() % (Pages - begin + 1);
            const u64 offset = rng() % 3 == 0 ? 0 : (1 + rng() % 4) << 12;
            if (offset) {
                offsets.Map(begin, end, offset);
            } else {
                offsets.Unmap(begin, end);
            }
            std::fill(table.begin() + begin, table.begin() + end, offset);

            std::map<u64, u64> counts;
            u64 mapped = 0;
            for (const u64 value : table) {
                if (value) {
                    ++counts[value];
                    ++mapped;
                }
            }
            u64 most = 0;
            for (const auto& [value, count] : counts) {
                most = std::max(most, count);
            }
            CHECK(offsets.MappedPages() == mapped);
            CHECK(offsets.MostPages() == most);
            CHECK(offsets.Distances() == counts.size());
            CHECK(mapped == 0 ? offsets.Most() == 0 : counts[offsets.Most()] == most);
            const auto largest = offsets.Largest(2);
            CHECK(largest.size() == std::min<std::size_t>(2, counts.size()));
            if (!largest.empty()) {
                CHECK(largest[0].pages == most);
                CHECK(counts[largest[0].offset] == most);
                for (u64 page = 0; page < largest[0].run_pages; ++page) {
                    CHECK(table[largest[0].begin + page] == largest[0].offset);
                }
            }
        }
    }
    std::puts("PASS");
}
