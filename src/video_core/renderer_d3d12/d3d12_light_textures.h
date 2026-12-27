// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <map>

// Which textures are made without the right to be drawn or written by a shader (boot.cfg
// "texture_light=1"): no device here, so every decision is covered by
// tools/xbox/tests/light-textures.cpp.
//
// Every uncompressed texture used to be made as a render target and a UAV, as any of them may
// become one. The driver then lays it out in 64 KiB tiles: each of the 260x260 squares of Tears of
// the Kingdom's ground, a few texels over four tiles, took 640 KiB for 180 KiB of texels, and a
// 32x32 icon of Breath of the Wild 128 KiB for 5. 340 MiB held 110 in the first, with the game's
// own memory going to disk for want of 300. Nearly none of them is ever drawn to: they are made
// plain, and the few that turn out to be targets are copied into a full one once.
namespace D3D12 {

struct TextureShape {
    std::uint32_t format{};
    std::uint32_t dimension{};
    std::uint64_t width{};
    std::uint32_t height{};
    std::uint32_t layers{};
    std::uint32_t levels{};
    auto operator<=>(const TextureShape&) const = default;
};

class LightTextures {
public:
    /// A shape is made full from the start once one in this many of its light ones became targets,
    /// and no fewer than UPGRADES_MIN.
    static constexpr std::uint32_t UPGRADES_PER_CREATED = 8;
    static constexpr std::uint32_t UPGRADES_MIN = 4;
    /// Kept shapes; past them, new ones are made full.
    static constexpr std::size_t MAX_SHAPES = 16384;

    struct Stats {
        std::uint64_t created{};
        std::uint64_t upgraded{};
        std::uint64_t saved_now{}; ///< bytes, by the light ones alive
    };

    /// Bytes a light texture of this shape saves; 0: make it full. sizes() gives the bytes of a
    /// full one and of a light one, and is asked once per shape.
    template <typename Sizes>
    [[nodiscard]] std::uint64_t Saving(const TextureShape& shape, Sizes&& sizes) {
        auto it = shapes.find(shape);
        if (it == shapes.end()) {
            if (shapes.size() >= MAX_SHAPES) {
                return 0;
            }
            const auto [full, light] = sizes();
            // An invalid size reads as UINT64_MAX.
            const bool valid = full != ~std::uint64_t{0} && light != 0;
            it = shapes.emplace(shape, Shape{valid && full > light ? full - light : 0}).first;
        }
        const Shape& known = it->second;
        const bool often = known.upgraded >= UPGRADES_MIN &&
                           known.upgraded * UPGRADES_PER_CREATED > known.created;
        return often ? 0 : known.saving;
    }

    void Created(const TextureShape& shape, std::uint64_t saving) {
        ++shapes[shape].created;
        ++stats.created;
        stats.saved_now += saving;
    }

    void Upgraded(const TextureShape& shape, std::uint64_t saving) {
        ++shapes[shape].upgraded;
        ++stats.upgraded;
        Released(saving);
    }

    void Released(std::uint64_t saving) {
        stats.saved_now -= (std::min)(saving, stats.saved_now);
    }

    [[nodiscard]] const Stats& GetStats() const noexcept {
        return stats;
    }

private:
    struct Shape {
        std::uint64_t saving{};
        std::uint32_t created{};
        std::uint32_t upgraded{};
    };
    std::map<TextureShape, Shape> shapes;
    Stats stats;
};

} // namespace D3D12
