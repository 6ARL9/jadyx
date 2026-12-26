// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild multiplies the distance at which each thing of its map appears by a factor its
// detail manager (LODMgr) works out as it runs. Wherever its code reads that factor from the manager,
// boot.cfg "actor_distance_floor=1.0" has it take this value instead if the factor is less. The read
// is moved to a few instructions in the unused end of the code's last page, which put the greater of
// the two in the same register and touch nothing else. Free of the loader so it can be tested on its
// own (tools/xbox/tests/distance-floor.cpp).

#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace Loader::DistanceFloor {

/// Where the manager's address is kept in the image, and the factor in the manager.
struct Place {
    u64 pointer;
    u32 factor;
};
/// Version 1.6.0, the one of build id 8E9978D50BDD20B4C8395A106C27FFDE.
constexpr Place GAME_1_6_0{.pointer = 0x2CC43B0, .factor = 0x310};

/// The 8 bits FMOV holds a value in: n/16 (16 to 31) times a power of two from 1/8 to 16.
[[nodiscard]] inline std::optional<u32> Immediate(f32 value) {
    for (u32 bits = 0; bits < 128; ++bits) {
        const s32 exponent = static_cast<s32>((bits >> 4) ^ 4) - 3;
        const f32 mantissa = static_cast<f32>(16 + (bits & 15)) / 16.0f;
        const f32 scale = exponent < 0 ? 1.0f / static_cast<f32>(1 << -exponent)
                                       : static_cast<f32>(1 << exponent);
        if (mantissa * scale == value) {
            return bits;
        }
    }
    return std::nullopt;
}

struct Result {
    std::size_t reads{};   ///< of the factor
    std::size_t patched{}; ///< of them
    std::vector<std::size_t> at;
};

/// `code`: the program from its start to the end of its code; `room`: how many bytes after it are
/// mapped with it and hold nothing.
inline Result Apply(std::span<u8> image, std::size_t begin, std::size_t end, std::size_t room,
                    const Place& place, f32 floor) {
    Result result;
    const auto immediate = Immediate(floor);
    if (!immediate || end + room > image.size() || begin % 4 != 0) {
        return result;
    }
    end -= end % 4;
    const auto get = [&](std::size_t at) {
        u32 word;
        std::memcpy(&word, image.data() + at, sizeof(word));
        return word;
    };
    const auto put = [&](std::size_t at, u32 word) {
        std::memcpy(image.data() + at, &word, sizeof(word));
    };
    const u32 read_factor = 0xBD400000u | (place.factor / 4) << 10;             // LDR St, [Xn, #factor]
    const u32 read_pointer = 0xF9400000u | static_cast<u32>(place.pointer % 4096 / 8) << 10; // LDR Xt, [Xn, #low]
    const s64 page = static_cast<s64>(place.pointer / 4096);

    // Whether the register `base`, just before `at`, holds the manager's address.
    const auto holds_manager = [&](std::size_t at, u32 base) {
        constexpr std::size_t NEAR_BY = 12;
        constexpr std::size_t FAR_OFF = 1024;
        for (std::size_t back = 1; back <= NEAR_BY && at >= begin + back * 4; ++back) {
            const std::size_t load = at - back * 4;
            const u32 word = get(load);
            if ((word & 0xFFFFFC00u) != read_pointer || (word & 31) != base) {
                continue;
            }
            const u32 from = word >> 5 & 31;
            for (std::size_t more = 1; more <= FAR_OFF && load >= begin + more * 4; ++more) {
                const std::size_t where = load - more * 4;
                const u32 earlier = get(where);
                if ((earlier & 0x9F00001Fu) == (0x90000000u | from)) { // ADRP to it, the latest one
                    s64 pages = static_cast<s64>((earlier >> 5 & 0x7FFFF) << 2 | (earlier >> 29 & 3));
                    pages = pages >= 1 << 20 ? pages - (1 << 21) : pages;
                    return static_cast<s64>(where / 4096) + pages == page;
                }
            }
            return false;
        }
        return false;
    };

    std::size_t next = (end + 15) / 16 * 16;
    const std::size_t room_end = end + room;
    for (std::size_t at = begin; at + 4 <= end; at += 4) {
        const u32 word = get(at);
        if ((word & 0xFFFFFC00u) != read_factor || !holds_manager(at, word >> 5 & 31)) {
            continue;
        }
        ++result.reads;
        constexpr std::size_t WORDS = 6;
        if (next + WORDS * 4 > room_end) {
            continue;
        }
        bool blank = true;
        for (std::size_t i = 0; i < WORDS; ++i) {
            blank = blank && get(next + i * 4) == 0;
        }
        const s64 there = (static_cast<s64>(next) - static_cast<s64>(at)) / 4;
        if (!blank || there >= 1 << 25) {
            continue;
        }
        const u32 out = word & 31;
        const u32 spare = out == 31 ? 30 : 31;
        const s64 back = (static_cast<s64>(at) + 4 - static_cast<s64>(next + (WORDS - 1) * 4)) / 4;
        put(next, 0x3C9F0FE0u | spare);                                    // STR Qs, [SP, #-16]!
        put(next + 4, 0x1E201000u | *immediate << 13 | spare);             // FMOV Ss, #floor
        put(next + 8, word);                                               // LDR St, [Xn, #factor]
        put(next + 12, 0x1E206800u | spare << 16 | out << 5 | out);        // FMAXNM St, St, Ss
        put(next + 16, 0x3CC107E0u | spare);                               // LDR Qs, [SP], #16
        put(next + 20, 0x14000000u | (static_cast<u32>(back) & 0x3FFFFFF)); // B, back
        put(at, 0x14000000u | static_cast<u32>(there));
        next += WORDS * 4;
        ++result.patched;
        result.at.push_back(at);
    }
    return result;
}

} // namespace Loader::DistanceFloor
