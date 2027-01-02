// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "core/memory/cheat_text.h"

namespace Core::Memory {

/// Cheats the community's database lists for a build of a game with the addresses of another one.
/// For Bayonetta 3 1.2.0 it repeats, word for word, the seventeen of 1.1.0: the code has moved by
/// 0x1FC to 0x3CEC bytes between the two and the data by 0x4000, so they patch whatever is there
/// now ("Resources for unlocking skills" puts a return in the middle of another function) or do
/// nothing. Known by name and by the first address, so that corrected ones would be listed again.
struct MisplacedCheat {
    std::string_view name;
    u32 address;
};

inline constexpr std::array<u8, 8> BAYONETTA_3_120{0xB4, 0x7C, 0xC7, 0x9B, 0x88, 0xB7, 0x09, 0x1E};
inline constexpr std::array<MisplacedCheat, 17> BAYONETTA_3_110_CHEATS{{
    {"Restore Code (Use after unchecking any cheats below)", 0x00445448},
    {"#01a 60 FPS mode (cutscenes playback 2x)", 0x0185813C},
    {"#01b 30 FPS mode (cutscenes playback normally)", 0x0185813C},
    {"#02. Invincible (HP MAX)", 0x0131FFF8},
    {"#03. Summon Gauge (MP) Max", 0x0042D970},
    {"#04. Death Count 0", 0x04E525DC},
    {"#05. 5x Income, Free Purchase", 0x0131FFEC},
    {"#06. 99999999 Seeds", 0x04E50834},
    {"#07. 9999999 Orbs", 0x04E50838},
    {"#08. 999999 Halos", 0x04E50830},
    {"#09. Items & Materials do not decrease", 0x00712FA4},
    {"#10. Resources for unlocking skills do not decrease", 0x00713024},
    {"#11. Attack Damage 5x", 0x000D0584},
    {"#12. Infinite Jump", 0x0044C8F8},
    {"#13a Combo 5x", 0x0131FFD8},
    {"#13b Combo 0", 0x0079C7B8},
    {"#14. Fast Motion (Hold L3)", 0x0269ABF0},
}};

/// Takes them out of cheats, as TextCheatParser returns them. How many there were.
inline std::size_t RemoveMisplacedCheats(std::span<const u8> build_id,
                                         std::vector<CheatEntry>& cheats) {
    if (cheats.empty() || build_id.size() < BAYONETTA_3_120.size() ||
        !std::equal(BAYONETTA_3_120.begin(), BAYONETTA_3_120.end(), build_id.begin())) {
        return 0;
    }
    const auto first = cheats.begin() + 1; // after the master cheat
    const auto kept = std::remove_if(first, cheats.end(), [](const CheatEntry& cheat) {
        return std::any_of(BAYONETTA_3_110_CHEATS.begin(), BAYONETTA_3_110_CHEATS.end(),
                           [&cheat](const MisplacedCheat& misplaced) {
                               return cheat.definition.num_opcodes >= 2 &&
                                      cheat.definition.opcodes[1] == misplaced.address &&
                                      CheatName(cheat) == misplaced.name;
                           });
    });
    const auto removed = static_cast<std::size_t>(cheats.end() - kept);
    cheats.erase(kept, cheats.end());
    return removed;
}

} // namespace Core::Memory
