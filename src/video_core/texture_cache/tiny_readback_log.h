// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <span>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"

namespace VideoCommon {

/// What the guest reads back from render targets of a few texels: exposures, light queries and, in
/// Breath of the Wild, the colour of each type of water, which it draws into one texel, reads two
/// frames later and keeps. A wrong value there is a wrong colour on screen for the whole session,
/// so these go to the log as numbers: each target's first ones, then one every few seconds.
class TinyReadbackLog {
public:
    enum class Texel : u8 { Float32x4, Half4, Unorm16x4, Other };

    static constexpr size_t MAX_TARGETS = 48;
    static constexpr u32 FIRST_LINES = 12;
    static constexpr u32 MAX_LINES = 900;
    static constexpr u32 MAX_ROWS = 8;
    static constexpr std::chrono::seconds SPACING{20};

    /// A line for the log, empty when there is nothing new to tell. data: rows of row_bytes.
    [[nodiscard]] std::string Note(u64 address, Texel texel, u32 row_bytes, u32 rows,
                                   std::span<const u8> data,
                                   std::chrono::steady_clock::time_point now) {
        if (lines >= MAX_LINES || row_bytes == 0) {
            return {};
        }
        u64 hash = 0xcbf29ce484222325ULL;
        for (const u8 byte : data) {
            hash = (hash ^ byte) * 0x100000001b3ULL;
        }
        Target* const end = targets.data() + used;
        Target* const target = std::ranges::find(targets.data(), end, address, &Target::address);
        if (target == end) {
            if (used == MAX_TARGETS) {
                return {};
            }
            *target = Target{.address = address};
            ++used;
        }
        ++target->landings;
        if (target->hash == hash && target->told != 0) {
            return {};
        }
        if (target->told >= FIRST_LINES && now - target->last < SPACING) {
            return {};
        }
        target->hash = hash;
        target->last = now;
        ++target->told;
        ++lines;
        std::string text = fmt::format("landing {}:", target->landings);
        for (u32 row = 0; row < (std::min)(rows, MAX_ROWS); ++row) {
            const size_t offset = size_t{row} * row_bytes;
            const size_t bytes = texel == Texel::Float32x4 ? 16 : 8;
            if (offset + bytes > data.size()) {
                break;
            }
            text += " [";
            for (size_t i = 0; i < 4; ++i) {
                text += fmt::format("{}{:.4g}", i != 0 ? " " : "",
                                    Component(texel, data.subspan(offset, bytes), i));
            }
            text += ']';
        }
        return text;
    }

    [[nodiscard]] static f32 HalfToFloat(u16 half) noexcept {
        const u32 sign = u32{half & 0x8000u} << 16;
        const u32 exponent = (half >> 10) & 0x1F;
        const u32 mantissa = half & 0x3FF;
        if (exponent == 0) {
            const f32 value = static_cast<f32>(mantissa) * 0x1p-24f;
            return sign != 0 ? -value : value;
        }
        if (exponent == 31) {
            return std::bit_cast<f32>(sign | 0x7F800000u | (mantissa << 13));
        }
        return std::bit_cast<f32>(sign | ((exponent + 112) << 23) | (mantissa << 13));
    }

private:
    struct Target {
        u64 address{};
        u64 hash{};
        u64 landings{};
        u32 told{};
        std::chrono::steady_clock::time_point last{};
    };

    [[nodiscard]] static f32 Component(Texel texel, std::span<const u8> bytes, size_t index) {
        if (texel == Texel::Float32x4) {
            f32 value;
            std::memcpy(&value, bytes.data() + index * sizeof(value), sizeof(value));
            return value;
        }
        u16 value;
        std::memcpy(&value, bytes.data() + index * sizeof(value), sizeof(value));
        return texel == Texel::Half4       ? HalfToFloat(value)
               : texel == Texel::Unorm16x4 ? static_cast<f32>(value) / 65535.0f
                                           : static_cast<f32>(value);
    }

    std::array<Target, MAX_TARGETS> targets{};
    size_t used{};
    u32 lines{};
};

} // namespace VideoCommon
