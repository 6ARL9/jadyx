// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>

#include "common/common_types.h"

namespace Tegra::Host1x {

/// Timing of one video engine instance (an NVDEC decoder or a VIC), logged when it closes: how
/// long each frame took and how evenly the game asked for them.
struct VideoStats {
    using Clock = std::chrono::steady_clock;
    static constexpr u64 SLOW_US = 16'000;

    u64 frames{};
    u64 total_us{};
    u64 max_us{};
    u64 slow{};
    u64 empty{};          ///< runs with nothing to do (VIC: no new decoded frame)
    u64 gap_total_us{};   ///< time between the starts of consecutive runs
    u64 gap_max_us{};
    u64 gaps{};
    Clock::time_point first{};
    Clock::time_point last_start{};

    /// Records a run that started at start and took us.
    void Note(Clock::time_point start, u64 us) {
        if (frames + empty == 0) {
            first = start;
        } else {
            const u64 gap = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::microseconds>(start - last_start).count());
            gap_total_us += gap;
            gap_max_us = std::max(gap_max_us, gap);
            ++gaps;
        }
        last_start = start;
        ++frames;
        total_us += us;
        max_us = std::max(max_us, us);
        slow += us > SLOW_US ? 1 : 0;
    }

    [[nodiscard]] double AverageMs() const {
        return frames == 0 ? 0.0 : static_cast<double>(total_us) / frames / 1000.0;
    }
    [[nodiscard]] double AverageGapMs() const {
        return gaps == 0 ? 0.0 : static_cast<double>(gap_total_us) / gaps / 1000.0;
    }
    [[nodiscard]] double SpanS() const {
        return std::chrono::duration<double>(last_start - first).count();
    }
};

} // namespace Tegra::Host1x
