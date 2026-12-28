// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Age of Calamity 1.0.0 multiplies how far a character moves by a number in four functions next to
// each other, each 0x90 bytes after the one before: the community's "Movement speed" cheats of two
// other builds of the game scale that number there. This finds the same four places in the build that
// was loaded and leaves ready, in the unused end of the code's last page, four short pieces that do it
// by a factor. Nothing of the game goes there until a cheat of Jadyx's (Jadyx::Cheats::OwnCheats)
// writes a speed to SWITCH, an address of no memory: the cheat engine turns it into the words of
// Words(), which it takes back like those of any cheat.
// Free of the loader so it can be tested on its own (tools/xbox/tests/run-speed.cpp).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Loader::RunSpeed {

/// From the program's start: past any program, within the 40 bits a cheat's address has.
constexpr u64 SWITCH = 0xFF00001000;
constexpr std::size_t SITES = 4;
constexpr std::size_t APART = 0x90;
constexpr std::size_t PIECE_WORDS = 6;
constexpr std::size_t PIECES_BYTES = SITES * PIECE_WORDS * sizeof(u32);
constexpr u32 LEAST_PERCENT = 50;
constexpr u32 MOST_PERCENT = 150;

constexpr u32 MULTIPLY = 0x1E210800;     ///< FMUL S0, S0, S1: what the game has in each place
constexpr u32 KEEP = 0x3C9F0FFF;         ///< STR Q31, [SP, #-16]!
constexpr u32 SCALE = 0x1E3F0821;        ///< FMUL S1, S1, S31
constexpr u32 GIVE_BACK = 0x3CC107FF;    ///< LDR Q31, [SP], #16

struct Places {
    std::array<u32, SITES> sites{};
    u32 pieces{};

    [[nodiscard]] u32 Piece(std::size_t index) const {
        return pieces + static_cast<u32>(index * PIECE_WORDS * sizeof(u32));
    }
};

/// FMOV S31, #factor, to the nearest of the values it can hold: steps of 1/32 below 1, 1/16 above.
[[nodiscard]] constexpr u32 Factor(u32 percent) {
    percent = (std::clamp)(percent, LEAST_PERCENT, MOST_PERCENT);
    const u32 fine = (percent * 32 + 50) / 100;
    // n/16 (16 to 31) times 1/2 or 1.
    const u32 bits = fine < 32 ? 0x60 | (fine - 16) : 0x70 | (std::min)((percent * 16 + 50) / 100 - 16, 15u);
    return 0x1E201000u | bits << 13 | 31;
}

[[nodiscard]] constexpr u32 Branch(u32 from, u32 to) {
    return 0x14000000u | (static_cast<u32>((static_cast<s64>(to) - static_cast<s64>(from)) / 4) & 0x3FFFFFF);
}

/// The first place of every four that look like the game's in the code [begin, end).
[[nodiscard]] inline std::vector<std::size_t> Find(std::span<const u8> image, std::size_t begin,
                                                   std::size_t end) {
    std::vector<std::size_t> found;
    end = (std::min)(end, image.size());
    const auto multiplies = [&](std::size_t at) {
        u32 word{};
        if (at < begin || at + sizeof(word) > end) {
            return false;
        }
        std::memcpy(&word, image.data() + at, sizeof(word));
        return word == MULTIPLY;
    };
    for (std::size_t at = begin; at + (SITES - 1) * APART + 4 <= end; at += 4) {
        if (multiplies(at) && multiplies(at + APART) && multiplies(at + 2 * APART) &&
            multiplies(at + 3 * APART) && !multiplies(at + 4 * APART) &&
            (at < APART || !multiplies(at - APART))) {
            found.push_back(at);
        }
    }
    return found;
}

/// The one to use: the only one, or the only one about where the other builds have it.
[[nodiscard]] inline std::optional<std::size_t> Choose(const std::vector<std::size_t>& found) {
    if (found.size() == 1) {
        return found.front();
    }
    constexpr std::size_t FROM = 0x110000;
    constexpr std::size_t TO = 0x140000;
    std::optional<std::size_t> chosen;
    for (const std::size_t at : found) {
        if (at >= FROM && at < TO) {
            if (chosen) {
                return std::nullopt;
            }
            chosen = at;
        }
    }
    return chosen;
}

/// Writes the pieces, at the game's own speed, after the code: `room` bytes there are mapped with it.
/// Nothing happens unless they are all blank.
[[nodiscard]] inline std::optional<Places> Prepare(std::span<u8> image, std::size_t end,
                                                   std::size_t room, std::size_t first_site) {
    const std::size_t pieces = (end + 15) / 16 * 16;
    if (pieces + PIECES_BYTES > end + room || pieces + PIECES_BYTES > image.size() ||
        !std::all_of(image.begin() + pieces, image.begin() + pieces + PIECES_BYTES,
                     [](u8 byte) { return byte == 0; })) {
        return std::nullopt;
    }
    Places places{.pieces = static_cast<u32>(pieces)};
    for (std::size_t i = 0; i < SITES; ++i) {
        places.sites[i] = static_cast<u32>(first_site + i * APART);
        const u32 at = places.Piece(i);
        const std::array<u32, PIECE_WORDS> words{
            KEEP, Factor(100), SCALE, GIVE_BACK, MULTIPLY,
            Branch(at + (PIECE_WORDS - 1) * 4, places.sites[i] + 4)};
        std::memcpy(image.data() + at, words.data(), sizeof(words));
    }
    return places;
}

/// What makes the game run at `percent` of its speed, in the order to write it.
[[nodiscard]] inline std::array<std::pair<u32, u32>, SITES * 2> Words(const Places& places,
                                                                      u32 percent) {
    std::array<std::pair<u32, u32>, SITES * 2> words{};
    for (std::size_t i = 0; i < SITES; ++i) {
        words[i] = {places.Piece(i) + 4, Factor(percent)};
        words[SITES + i] = {places.sites[i], Branch(places.sites[i], places.Piece(i))};
    }
    return words;
}

/// Of the program that was loaded last.
class Current {
public:
    static void Set(std::optional<Places> places) {
        const std::scoped_lock lock{mutex};
        current = places;
    }
    [[nodiscard]] static std::optional<Places> Get() {
        const std::scoped_lock lock{mutex};
        return current;
    }

private:
    static inline std::mutex mutex;
    static inline std::optional<Places> current;
};

} // namespace Loader::RunSpeed
