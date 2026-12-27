// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

/// The light behind the library: two colours taken from the selected game's cover, laid across the
/// screen in one wide, even sweep that sinks into the canvas under the titles and the rows. Every
/// game gets the same brightness, whether its cover is white or black, and only the colour changes.
/// (It used to be the cover itself, blurred: a white one left a bright patch with edges.)
///
/// No Direct2D here: tools/xbox/tests/backdrop-wash.cpp covers it.
namespace Jadyx::BackdropWash {

/// The cover is reduced to this many pixels a side before its colours are taken.
inline constexpr std::size_t SampleSide = 16;

struct Hue {
    float a{}, b{}; ///< OKLab's.
};
struct Colors {
    Hue lit;  ///< The bright side.
    Hue deep; ///< The dark one: another colour of the cover, or close to the first.
};

namespace Detail {
struct Lab {
    float l{}, a{}, b{};
};
inline float ToLinear(float value) {
    return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
}
inline float ToDisplay(float value) {
    value = std::clamp(value, 0.0f, 1.0f);
    return value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}
inline Lab ToLab(std::uint32_t bgra) {
    const float r = ToLinear(static_cast<float>(bgra >> 16 & 0xff) / 255.0f);
    const float g = ToLinear(static_cast<float>(bgra >> 8 & 0xff) / 255.0f);
    const float b = ToLinear(static_cast<float>(bgra & 0xff) / 255.0f);
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return {0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
            1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}
/// Display values, 0 to 255.
inline std::array<float, 3> ToRgb(const Lab& c) {
    const auto cube = [](float v) { return v * v * v; };
    const float l = cube(c.l + 0.3963377774f * c.a + 0.2158037573f * c.b);
    const float m = cube(c.l - 0.1055613458f * c.a - 0.0638541728f * c.b);
    const float s = cube(c.l - 0.0894841775f * c.a - 1.2914855480f * c.b);
    return {255.0f * ToDisplay(4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s),
            255.0f * ToDisplay(-1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s),
            255.0f * ToDisplay(-0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s)};
}
/// From 0 to 1 with no corner at either end, so no edge shows where a gradient begins.
inline float Ease(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * x * (x * (6.0f * x - 15.0f) + 10.0f);
}
inline Hue Limit(Hue hue, float most) {
    const float chroma = std::sqrt(hue.a * hue.a + hue.b * hue.b);
    const float scale = chroma > most ? most / chroma : 1.0f;
    return {hue.a * scale, hue.b * scale};
}
} // namespace Detail

/// The two colours of a cover that weigh the most, each pixel by how vivid it is: the whites, greys
/// and blacks of a cover say nothing about its colour. `pixels`: opaque BGRA.
inline Colors ColorsOf(std::span<const std::uint32_t> pixels) {
    std::vector<Detail::Lab> labs;
    std::vector<float> weights;
    labs.reserve(pixels.size());
    weights.reserve(pixels.size());
    std::size_t heaviest = 0;
    for (const std::uint32_t pixel : pixels) {
        const auto lab = Detail::ToLab(pixel);
        labs.push_back(lab);
        weights.push_back(std::sqrt(lab.a * lab.a + lab.b * lab.b) * (0.25f + lab.l) + 1e-4f);
        if (weights.back() > weights[heaviest]) heaviest = weights.size() - 1;
    }
    if (labs.empty()) return {};
    const auto distance = [&](std::size_t i, const Hue& to) {
        const float a = labs[i].a - to.a, b = labs[i].b - to.b;
        return a * a + b * b;
    };
    // Two groups: around the heaviest pixel, and around the one that is heavy and far from it.
    std::array<Hue, 2> centers{};
    centers[0] = {labs[heaviest].a, labs[heaviest].b};
    std::size_t far_one = 0;
    float farthest = -1;
    for (std::size_t i = 0; i < labs.size(); ++i) {
        const float value = weights[i] * distance(i, centers[0]);
        if (value > farthest) {
            farthest = value;
            far_one = i;
        }
    }
    centers[1] = {labs[far_one].a, labs[far_one].b};
    std::array<float, 2> total{};
    for (int round = 0; round < 8; ++round) {
        std::array<Hue, 2> sum{};
        total = {};
        for (std::size_t i = 0; i < labs.size(); ++i) {
            const std::size_t group = distance(i, centers[1]) < distance(i, centers[0]) ? 1 : 0;
            sum[group].a += labs[i].a * weights[i];
            sum[group].b += labs[i].b * weights[i];
            total[group] += weights[i];
        }
        for (std::size_t group = 0; group < 2; ++group) {
            if (total[group] > 0) centers[group] = {sum[group].a / total[group], sum[group].b / total[group]};
        }
    }
    if (total[1] > total[0]) {
        std::swap(total[0], total[1]);
        std::swap(centers[0], centers[1]);
    }
    // A colour the cover has little of only tints the other.
    const float share = std::min(1.0f, 2.2f * total[1] / (total[0] + total[1]));
    const Hue deep{centers[0].a + (centers[1].a - centers[0].a) * share,
                     centers[0].b + (centers[1].b - centers[0].b) * share};
    return {Detail::Limit(centers[0], 0.075f), Detail::Limit(deep, 0.065f)};
}

/// The picture, opaque BGRA: light at the upper right, the canvas (0xRRGGBB) towards the lower left.
/// A step of a colour is wider than a thumb in gradients this dark, so each pixel is rounded with a
/// little noise and no bands show.
inline std::vector<std::uint32_t> Paint(const Colors& colors, std::uint32_t canvas, std::size_t width,
                                        std::size_t height) {
    constexpr std::size_t Steps = 512;
    std::array<std::array<float, 3>, Steps + 1> sweep{};
    for (std::size_t i = 0; i <= Steps; ++i) {
        const float t = static_cast<float>(i) / Steps;
        sweep[i] = Detail::ToRgb({0.29f + 0.10f * t, colors.deep.a + (colors.lit.a - colors.deep.a) * t,
                                  colors.deep.b + (colors.lit.b - colors.deep.b) * t});
    }
    const std::array<float, 3> base{static_cast<float>(canvas >> 16 & 0xff), static_cast<float>(canvas >> 8 & 0xff),
                                    static_cast<float>(canvas & 0xff)};
    std::vector<float> across(width);
    for (std::size_t x = 0; x < width; ++x) {
        const float at = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
        across[x] = 1.0f - 0.58f * (1.0f - Detail::Ease(at / 1.05f));
    }
    std::vector<std::uint32_t> picture(width * height);
    std::uint32_t noise = 0x9e3779b9;
    const auto random = [&noise] {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        return static_cast<float>(noise >> 8) / 16777216.0f;
    };
    for (std::size_t y = 0; y < height; ++y) {
        const float down = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
        const float light = (1.0f - 0.80f * Detail::Ease((down - 0.22f) / 0.86f)) *
                            (1.0f - 0.30f * (1.0f - Detail::Ease(down / 0.42f)));
        for (std::size_t x = 0; x < width; ++x) {
            const float along = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
            const float t = Detail::Ease((0.75f * along + 0.45f * (1.0f - down)) / 1.1f);
            const auto& color = sweep[static_cast<std::size_t>(t * Steps + 0.5f)];
            const float shown = across[x] * light;
            const float grain = random() - random() + 0.5f;
            std::uint32_t pixel = 0xff;
            for (std::size_t c = 0; c < 3; ++c) {
                const float value = base[c] + (color[c] - base[c]) * shown + grain;
                pixel = pixel << 8 | static_cast<std::uint32_t>(std::clamp(value, 0.0f, 255.0f));
            }
            picture[y * width + x] = pixel;
        }
    }
    return picture;
}

} // namespace Jadyx::BackdropWash
