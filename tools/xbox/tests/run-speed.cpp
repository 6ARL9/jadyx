// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The four places of a program made here: found, prepared without touching the game's code, and run
// with a few instructions' worth of interpreter at every speed.
// g++ -std=c++20 -I src tools/xbox/tests/run-speed.cpp && ./a.out
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include "core/loader/run_speed.h"
using namespace Loader::RunSpeed;
namespace {
constexpr std::size_t END = 0x1FF123 / 4 * 4;
constexpr std::size_t ROOM = 0x200000 - END;
std::vector<u8> Program(std::initializer_list<std::size_t> firsts) {
    std::vector<u8> image(0x210000);
    const u32 nop = 0xD503201F;
    for (std::size_t at = 0; at < END; at += 4) std::memcpy(&image[at], &nop, 4);
    for (const std::size_t first : firsts)
        for (std::size_t i = 0; i < SITES; ++i) std::memcpy(&image[first + i * APART], &MULTIPLY, 4);
    return image;
}
/// S0 and S1 after the place at `at`, up to the instruction that follows it.
std::pair<f32, f32> Run(const std::vector<u8>& image, u32 at, f32 s0, f32 s1) {
    const u32 after = at + 4;
    f32 s31 = 1234.0f;
    std::vector<f32> stack;
    for (u32 steps = 0; at != after; ++steps) {
        assert(steps < 16);
        u32 word;
        std::memcpy(&word, &image.at(at), 4);
        u32 next = at + 4;
        if (word == MULTIPLY) s0 *= s1;
        else if (word == SCALE) s1 *= s31;
        else if (word == KEEP) stack.push_back(s31);
        else if (word == GIVE_BACK) s31 = stack.back(), stack.pop_back();
        else if ((word & 0xFFE01FFF) == 0x1E20101F) {
            const u32 bits = word >> 13 & 255;
            assert((bits & 0xE0) == 0x60); // n/16 times 1/2 or 1
            s31 = static_cast<f32>(16 + (bits & 15)) / 16.0f * ((bits & 0x10) != 0 ? 1.0f : 0.5f);
        } else if ((word & 0xFC000000) == 0x14000000) {
            const s32 by = static_cast<s32>(word << 6) >> 6;
            next = static_cast<u32>(static_cast<s64>(at) + s64{by} * 4);
        } else assert(false);
        at = next;
    }
    assert(s31 == 1234.0f && stack.empty()); // the game's registers as they were
    return {s0, s1};
}
} // namespace
int main() {
    // As llvm-mc has them.
    static_assert(Factor(100) == 0x1E2E101F && Factor(87) == 0x1E2D901F);
    auto image = Program({0x1256EC});
    assert((Find(image, 0, END) == std::vector<std::size_t>{0x1256EC}) && Choose(Find(image, 0, END)) == 0x1256EC);
    const auto original = image;
    const auto places = Prepare(image, END, ROOM, 0x1256EC);
    assert(places && places->pieces % 16 == 0 && places->pieces >= END);
    for (std::size_t at = 0; at < image.size(); ++at)
        assert(image[at] == original[at] || (at >= places->pieces && at < places->pieces + PIECES_BYTES));
    const auto prepared = image;
    for (const u32 percent : {0u, 50u, 62u, 75u, 87u, 99u, 100u, 101u, 125u, 150u, 4000u}) {
        for (const auto& [at, word] : Words(*places, percent)) std::memcpy(&image[at], &word, 4);
        const f32 wanted = static_cast<f32>(std::clamp(percent, 50u, 150u)) / 100.0f;
        for (const u32 site : places->sites) {
            const auto [s0, s1] = Run(image, site, 3.0f, 2.0f);
            assert(std::abs(s1 / 2.0f - wanted) <= 0.032f && s0 == 3.0f * s1);
        }
        std::size_t changed = 0;
        for (std::size_t at = 0; at < image.size(); at += 4) changed += std::memcmp(&image[at], &prepared[at], 4) != 0;
        assert(changed <= SITES * 2 && changed >= SITES);
        image = prepared; // the cheat turned off
        assert(Run(image, places->sites[0], 3.0f, 2.0f).first == 6.0f);
    }
    // Exactly the speeds of the cheats.
    for (const auto& [percent, factor] : {std::pair{87u, 0.875f}, {75u, 0.75f}, {62u, 0.625f}}) {
        for (const auto& [at, word] : Words(*places, percent)) std::memcpy(&image[at], &word, 4);
        assert(Run(image, places->sites[3], 1.0f, 1.0f).first == factor);
        image = prepared;
    }
    // None, several, and several with one about where it should be.
    assert(!Choose(Find(Program({}), 0, END)));
    assert(!Choose(Find(Program({0x20000, 0x80000}), 0, END)));
    assert(!Choose(Find(Program({0x120000, 0x130000}), 0, END)));
    assert(Choose(Find(Program({0x20000, 0x125F9C}), 0, END)) == 0x125F9C);
    // Five in a row are something else.
    auto five = Program({0x30000});
    std::memcpy(&five[0x30000 + 4 * APART], &MULTIPLY, 4);
    assert(Find(five, 0, END).empty());
    // No room, or something there.
    auto full = Program({0x1256EC});
    assert(!Prepare(full, END, 64, 0x1256EC));
    full[END + 40] = 1;
    const auto before = full;
    assert(!Prepare(full, END, ROOM, 0x1256EC) && full == before);
    assert(!Current::Get());
    Current::Set(places);
    assert(Current::Get()->sites == places->sites);
    Current::Set(std::nullopt);
    assert(!Current::Get());
    std::puts("run-speed PASS");
}
