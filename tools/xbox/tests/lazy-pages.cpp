// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -Isrc tools/xbox/tests/lazy-pages.cpp src/common/lazy_pages.cpp
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "common/lazy_pages.h"

using Common::LazyPages;

int main() {
    constexpr std::size_t CHUNK = LazyPages::CHUNK;
    LazyPages pages;
    assert(!pages.Reserve(0) && pages.data() == nullptr);
    assert(!pages.Commit(0, 1));
    assert(pages.Reserve(CHUNK * 10 - 5000));
    assert(pages.size() == CHUNK * 10 && pages.CommittedBytes() == 0);

    // One page takes its chunk; the same chunk again takes nothing; a run over a border takes two.
    assert(pages.Commit(4096, 4096) && pages.CommittedBytes() == CHUNK);
    assert(pages.data()[4096] == 0 && pages.data()[CHUNK - 1] == 0);
    pages.data()[4096] = 7;
    assert(pages.Commit(0, CHUNK) && pages.CommittedBytes() == CHUNK && pages.data()[4096] == 7);
    assert(pages.Commit(3 * CHUNK - 1, 2) && pages.CommittedBytes() == 3 * CHUNK);
    pages.data()[3 * CHUNK] = 9;

    // The end, and past it.
    assert(pages.Commit(10 * CHUNK - 4096, 4096) && pages.CommittedBytes() == 4 * CHUNK);
    assert(!pages.Commit(10 * CHUNK - 4096, 4097) && !pages.Commit(10 * CHUNK, 1));
    assert(!pages.Commit(CHUNK, ~std::size_t{0}) && pages.CommittedBytes() == 4 * CHUNK);
    assert(pages.Commit(5 * CHUNK, 0) && pages.CommittedBytes() == 4 * CHUNK);

    // A new reservation starts over, zeroed.
    assert(pages.Reserve(CHUNK) && pages.CommittedBytes() == 0);
    assert(pages.Commit(0, CHUNK) && pages.data()[4096] == 0);
    pages.Release();
    assert(pages.data() == nullptr && pages.size() == 0);
    std::puts("PASS: lazy pages (by chunk, once each, bounds, reuse)");
}
