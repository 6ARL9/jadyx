// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Which way an indirect draw goes, and that the short record ends up the same as the rebuilt one
// whatever the order its copies run in.
// g++ -std=c++20 -I src tools/xbox/tests/indirect-path.cpp && ./a.out
#undef NDEBUG
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
#include "video_core/renderer_d3d12/d3d12_indirect_path.h"
using namespace D3D12;
namespace {
struct Copy {
    std::vector<u32> words;
    std::size_t to;
};
} // namespace
int main() {
    const IndirectDraw plain{.enabled = true, .indexed = true, .include_count = true, .args_readable = true,
                             .count_readable = true, .max_draws = 1, .args_offset = 20, .count_offset = 4,
                             .stride = 20};
    assert(ChooseIndirectPath(plain) == IndirectPath::Guest);
    const auto with = [&](auto change) {
        IndirectDraw draw = plain;
        change(draw);
        return ChooseIndirectPath(draw);
    };
    using D = IndirectDraw;
    assert(with([](D& d) { d.enabled = false; }) == IndirectPath::Rebuilt);
    assert(with([](D& d) { d.max_draws = 0; }) == IndirectPath::Rebuilt);
    // A shader that reads the draw's numbers needs them as constants.
    assert(with([](D& d) { d.reads_numbers = true; }) == IndirectPath::Short);
    assert(with([](D& d) { d.args_readable = false; }) == IndirectPath::Short);
    // The draw itself writes the count's buffer: as before.
    assert(with([](D& d) { d.count_readable = false; }) == IndirectPath::Rebuilt);
    assert(with([](D& d) { d.include_count = d.count_readable = false; }) == IndirectPath::Guest);
    assert(with([](D& d) { d.args_offset = 2; }) == IndirectPath::Short);
    assert(with([](D& d) { d.count_offset = 2; }) == IndirectPath::Rebuilt);
    // Several draws: only records packed as D3D12 has them.
    assert(with([](D& d) { d.max_draws = 8; }) == IndirectPath::Guest);
    assert(with([](D& d) { d.max_draws = 8; d.stride = 32; }) == IndirectPath::Rebuilt);
    assert(with([](D& d) { d.max_draws = 8; d.reads_numbers = true; }) == IndirectPath::Rebuilt);
    assert(with([](D& d) { d.max_draws = 8; d.indexed = false; }) == IndirectPath::Rebuilt);
    assert(with([](D& d) { d.max_draws = 8; d.indexed = false; d.stride = 16; }) == IndirectPath::Guest);

    // Record: first vertex, base instance | indexed, flips, draw | the guest's words.
    std::mt19937 random{7};
    for (u32 round = 0; round < 1000; ++round) {
        const std::size_t guest_words = round % 2 != 0 ? 5 : 4;
        std::vector<u32> guest(guest_words);
        std::generate(guest.begin(), guest.end(), random);
        const std::array<u32, 3> known{round % 2, 0x10001u, 0};
        std::vector<u32> rebuilt{guest[guest_words - 2], guest[guest_words - 1], known[0], known[1], known[2]};
        rebuilt.insert(rebuilt.end(), guest.begin(), guest.end());
        std::vector<Copy> copies{{{known.begin(), known.end()}, 2},
                                 {{guest.end() - 2, guest.end()}, 0},
                                 {guest, 5}};
        std::shuffle(copies.begin(), copies.end(), random);
        std::vector<u32> record(5 + guest_words, 0xDEADBEEF);
        for (const Copy& copy : copies) std::copy(copy.words.begin(), copy.words.end(), record.begin() + copy.to);
        assert(record == rebuilt);
    }
    std::puts("indirect-path PASS");
}
