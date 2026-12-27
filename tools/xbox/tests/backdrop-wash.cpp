// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The library's background: the colours it takes from a cover and the picture it paints.
// g++ -std=c++20 -O2 -I src tools/xbox/tests/backdrop-wash.cpp
// With arguments (a raw 16x16 BGRA cover, a raw file to write) it paints that one, 640x360.

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>

#include "jadyx/library/backdrop_wash.h"

using namespace Jadyx::BackdropWash;

namespace {
constexpr std::uint32_t Canvas = 0x08090b;
constexpr std::size_t W = 640, H = 360;

float Luma(std::uint32_t p) {
    return 0.2126f * static_cast<float>(p >> 16 & 0xff) + 0.7152f * static_cast<float>(p >> 8 & 0xff) +
           0.0722f * static_cast<float>(p & 0xff);
}
/// Mean of a block, so the grain is out of it.
float Block(const std::vector<std::uint32_t>& p, std::size_t x, std::size_t y) {
    float sum = 0;
    for (std::size_t j = 0; j < 16; ++j)
        for (std::size_t i = 0; i < 16; ++i) sum += Luma(p[(y + j) * W + x + i]);
    return sum / 256;
}
} // namespace

int main(int argc, char** argv) {
    std::vector<std::uint32_t> cover(SampleSide * SampleSide, 0xffffffff);
    if (argc == 3) {
        std::FILE* in = std::fopen(argv[1], "rb");
        assert(in && std::fread(cover.data(), 4, cover.size(), in) == cover.size());
        std::fclose(in);
        const auto picture = Paint(ColorsOf(cover), Canvas, W, H);
        std::FILE* out = std::fopen(argv[2], "wb");
        assert(out && std::fwrite(picture.data(), 4, picture.size(), out) == picture.size());
        std::fclose(out);
        return 0;
    }
    // White, black, vivid and two-coloured covers light the screen alike.
    float least = 255, most = 0;
    for (const std::uint32_t color : {0xffffffffU, 0xff000000U, 0xffe01020U, 0xff20c0a0U, 0xff1040ffU, 0xfff0c040U}) {
        for (const std::uint32_t other : {color, 0xff3060a0U}) {
            for (std::size_t i = 0; i < cover.size(); ++i) cover[i] = i % 3 ? color : other;
            const auto picture = Paint(ColorsOf(cover), Canvas, W, H);
            const float lit = Block(picture, 600, 120);
            least = std::min(least, lit);
            most = std::max(most, lit);
            // Titles stay readable, the rows' end is almost the canvas, and it never goes past dark.
            assert(Block(picture, 40, 130) < 42 && Block(picture, 20, 340) < 16);
            for (const std::uint32_t p : picture) assert(p >> 24 == 0xff && Luma(p) < 90);
            // One even sweep: neighbouring blocks hardly differ, anywhere.
            for (std::size_t y = 0; y + 32 <= H; y += 16)
                for (std::size_t x = 0; x + 32 <= W; x += 16) {
                    assert(std::abs(Block(picture, x + 16, y) - Block(picture, x, y)) < 6.0f);
                    assert(std::abs(Block(picture, x, y + 16) - Block(picture, x, y)) < 6.0f);
                }
        }
    }
    assert(least > 40 && most - least < 18);
    // A cover without colour gives none; a red one gives red.
    std::fill(cover.begin(), cover.end(), 0xff808080);
    const auto grey = ColorsOf(cover);
    assert(std::abs(grey.lit.a) < 0.01f && std::abs(grey.lit.b) < 0.01f);
    std::fill(cover.begin(), cover.end(), 0xffc02020);
    assert(ColorsOf(cover).lit.a > 0.05f);
    // One vivid pixel in a white cover still names the colour.
    std::fill(cover.begin(), cover.end(), 0xffffffff);
    for (std::size_t i = 0; i < 40; ++i) cover[i] = 0xff2050d0;
    assert(ColorsOf(cover).lit.b < -0.04f);
    assert(ColorsOf({}).lit.a == 0);
    std::printf("backdrop-wash: PASS (lit side %.0f to %.0f of 255)\n", least, most);
}
