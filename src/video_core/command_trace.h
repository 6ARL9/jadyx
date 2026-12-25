// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

#include "common/common_types.h"

namespace Tegra::CommandTrace {

/// How a command segment was read, for the log of one that stopped making sense.
///
/// A word taken for a command that is not one says little by itself: what matters is where the
/// reading went off. That is one command back, in the segment before, or in memory that changed
/// under the parser, and this tells the three apart. Pure: tools/xbox/tests/command-trace.cpp.

/// What the parser had pending when a segment began.
struct Pending {
    u32 method{};
    u32 subchannel{};
    u32 count{};
};

/// A segment as it was read.
struct Segment {
    u64 address{};
    u32 words{};
    u32 first{};
    Pending pending{};
};

/// The last few segments, oldest overwritten first.
class Recent {
public:
    static constexpr std::size_t KEPT = 6;

    void Note(const Segment& segment) {
        segments[at++ % KEPT] = segment;
    }
    /// 0 is the newest. A segment of no words was never read.
    [[nodiscard]] Segment Back(std::size_t age) const {
        return age < (std::min)(at, KEPT) ? segments[(at - 1 - age) % KEPT] : Segment{};
    }

private:
    std::array<Segment, KEPT> segments{};
    std::size_t at{};
};

/// Words a header takes after it, as DmaPusher::ProcessCommands reads it.
[[nodiscard]] constexpr u32 Arguments(u32 header) {
    constexpr u32 increasing = 1;
    constexpr u32 non_increasing = 3;
    constexpr u32 increase_once = 5;
    const u32 mode = header >> 29;
    return mode == increasing || mode == non_increasing || mode == increase_once
               ? (header >> 16) & 0x1fff
               : 0;
}

/// Positions of the headers read before `end`, the last ones, oldest first, in `out`. `pending`
/// words at the start belong to the segment before. Returns how many it wrote.
[[nodiscard]] inline std::size_t Headers(std::span<const u32> words, u32 pending, std::size_t end,
                                         std::span<u32> out) {
    if (out.empty()) {
        return 0;
    }
    end = (std::min)(end, words.size());
    std::size_t found = 0;
    for (std::size_t at = pending; at < end; at += 1 + Arguments(words[at])) {
        if (words[at] == 0) {
            continue; // Padding: it would push the commands out of the list.
        }
        if (found == out.size()) {
            std::copy(out.begin() + 1, out.end(), out.begin());
            --found;
        }
        out[found++] = static_cast<u32>(at);
    }
    return found;
}

} // namespace Tegra::CommandTrace
