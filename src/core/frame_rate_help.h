// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>

#include "common/common_types.h"

namespace Core::Timing {

/// How fast the guest's counter runs while a game picks its own frame rate.
///
/// A game with a dynamic vsync goes from 2 vsyncs a frame to 3 when its frames read as slow, and
/// comes back when they read as very short. Between the two it stays at 20 fps with time to spare:
/// Tears of the Kingdom spent 86 % of 37 minutes there, up to 247 seconds in a row, and in half of
/// it neither the game nor the thread that draws needed more than 37 ms. Showing the frames sooner
/// is no way out, because the game moves by the vsyncs it asked for and would run fast. It has to
/// go back by itself, so its counter runs slower while the work of a frame fits the faster rate.
///
/// What is measured here is the host's: the longest of two stages that run at the same time, the
/// game up to its next free framebuffer and the thread that draws. A game that comes back and falls
/// again at once is left alone for longer each time.
///
/// No clock or lock here: tools/xbox/tests/guest-clock.cpp covers it.
class FrameRateHelp {
public:
    struct Rules {
        u32 slower_percent{}; ///< At the slower rate, once the work fits the faster one; 0: off.
        u32 near_percent{};   ///< At the faster rate, when the work comes close to filling it.
        [[nodiscard]] constexpr bool Enabled() const {
            return slower_percent != 0;
        }
    };

    static constexpr u32 VSYNC_US = 16'667;
    /// The faster rate counts as fitting with frames up to 11 % too long (37 ms for 30 fps): one in
    /// ten then takes a vsync more, against one more for each of them.
    static constexpr u32 FITS_PERCENT = 111;
    /// Close to filling it from here (27 ms).
    static constexpr u32 NEAR_PERCENT = 80;
    static constexpr u32 FIRST_REST = 15;  ///< Frames without help after a fall.
    static constexpr u32 LONGEST_REST = 600;
    static constexpr u32 SHORT_STAY = 90;  ///< It fell again within this many frames.
    static constexpr u32 LONG_STAY = 300;

    /// One queued frame. frame_us: since the last one; drawing_us and game_us: the part of it each
    /// stage worked. Returns the percent of real time the counter runs at until the next frame.
    u32 OnFrame(const Rules& rules, u32 base, u32 interval, u32 frame_us, u32 drawing_us,
                u32 game_us) {
        // A pause is not the work of a frame.
        const u32 most = 4 * VSYNC_US;
        const u32 stage = (std::min)((std::max)(drawing_us, game_us), (std::min)(frame_us, most));
        work = work == 0 ? stage : (work * 7 + stage) / 8;
        if (interval == 0 || interval >= seen.size()) {
            return base;
        }
        if (interval != current) {
            if (interval < current) {
                stay = 0;
            } else if (current != 0 && stay < SHORT_STAY) {
                rest = (std::min)((std::max)(rest * 2, FIRST_REST), LONGEST_REST);
            }
            current = interval;
            since = 0;
            helped = 0;
        }
        ++since;
        ++stay;
        if (++seen[interval] >= LONG_STAY && stay >= LONG_STAY) {
            rest = 0;
        }
        if (!rules.Enabled()) {
            return base;
        }
        const u32 faster = interval - 1;
        if (faster != 0 && seen[faster] >= SHORT_STAY) {
            // At the slower rate of a game that has been at the faster one.
            if (since <= rest || !Fits(faster)) {
                return base;
            }
            ++helped;
            return (std::min)(base, rules.slower_percent);
        }
        return work >= u64{interval} * VSYNC_US * NEAR_PERCENT / 100 && Fits(interval)
                   ? (std::min)(base, rules.near_percent)
                   : base;
    }

    /// Of the longest stage, averaged over some eight frames.
    [[nodiscard]] u32 WorkUs() const {
        return work;
    }
    /// Frames at the current rate, and how many of them had help.
    [[nodiscard]] u32 Frames() const {
        return since;
    }
    [[nodiscard]] u32 Helped() const {
        return helped;
    }

private:
    [[nodiscard]] bool Fits(u32 interval) const {
        return work <= u64{interval} * VSYNC_US * FITS_PERCENT / 100;
    }

    u32 work{};
    u32 current{};
    u32 since{};  ///< Frames at the current rate.
    u32 stay{};   ///< Frames since it last went up.
    u32 rest{};
    u32 helped{};
    std::array<u32, 5> seen{}; ///< Frames at each interval.
};

} // namespace Core::Timing
