// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

#include "common/common_types.h"

/// "audio_wait_frames=1": the sound waits for the picture. A game that moves a scene on by frames
/// (Bayonetta 3) falls behind its own sound by as long as each stall lasts, since the sound plays
/// on: 1.3 s in the first scene of a session, and nothing brings them together again before the next
/// one. With it, the output stops taking the game's samples while a frame is late by far, until it
/// has waited as long as the picture did; shorter gaps are made up by playing a little slower.
namespace Common {

class FrameLag {
public:
    /// What the output does with the next period.
    enum class Play {
        On,      ///< The game's samples at Rate().
        FadeOut, ///< The same, down to silence at its end.
        Silence, ///< None of them.
        FadeIn,  ///< The same, up from silence.
    };

    struct Totals {
        u64 holds;
        s64 held_ns;
        s64 slowed_ns;
    };

    /// The game showed a frame, and asks for one every `vsyncs` refreshes of `refresh` nanoseconds.
    void Frame(s64 now, u32 vsyncs, s64 refresh) {
        std::scoped_lock lock{mutex};
        const s64 count = static_cast<s64>(std::clamp(vsyncs, 1u, 4u));
        const s64 nominal = count * refresh;
        if (last_frame != 0) {
            const s64 took = now - last_frame;
            const s64 late = took - std::max(nominal, frame_ns);
            if (took > LONGEST_HOLD_NS) {
                // A load, or the menu: the sound of what comes next starts with it.
                owed_ns = 0;
            } else {
                // For the game a refresh is a 60th of a second: on a 59.94 Hz display its scenes
                // take 1 ms more each second than their sound.
                const s64 stall = late > LATE_NS || held_ns != 0 ? late - held_ns : 0;
                owed_ns = std::clamp(owed_ns + stall + count * (refresh - GAME_REFRESH_NS),
                                     -MOST_OWED_NS, MOST_OWED_NS);
            }
        }
        held_ns = 0;
        last_frame = now;
        frame_ns = nominal;
    }

    /// The output is about to fill a period of `length` nanoseconds.
    Play Period(s64 now, s64 length) {
        std::scoped_lock lock{mutex};
        const s64 waited = now - last_frame;
        const bool hold =
            last_frame != 0 && waited > frame_ns + HOLD_AFTER_NS && waited < LONGEST_HOLD_NS;
        if (hold) {
            if (!holding) {
                holding = true;
                ++totals.holds;
                return Play::FadeOut;
            }
            held_ns += length;
            totals.held_ns += length;
            return Play::Silence;
        }
        if (holding && owed_ns >= length) {
            // The picture moves again: silent a little longer, for what played before the stop.
            owed_ns -= length;
            totals.held_ns += length;
            return Play::Silence;
        }
        const double rate = RateLocked();
        const s64 slowed = static_cast<s64>(static_cast<double>(length) * (1.0 - rate));
        owed_ns -= slowed;
        totals.slowed_ns += slowed;
        if (holding) {
            holding = false;
            return Play::FadeIn;
        }
        return Play::On;
    }

    /// Game samples to play per output sample.
    [[nodiscard]] double Rate() {
        std::scoped_lock lock{mutex};
        return RateLocked();
    }

    [[nodiscard]] Totals TakeTotals() {
        std::scoped_lock lock{mutex};
        const Totals taken = totals;
        totals = {};
        return taken;
    }

private:
    [[nodiscard]] double RateLocked() const {
        return owed_ns > MUCH_OWED_NS      ? 0.98
               : owed_ns > LITTLE_OWED_NS  ? 0.99
               : owed_ns < -LITTLE_OWED_NS ? 1.01
                                           : 1.0;
    }

    static constexpr s64 MS = 1'000'000;
    static constexpr s64 GAME_REFRESH_NS = 16'666'667;
    /// A frame later than this is a stall; below it, a game that runs slow all the time.
    static constexpr s64 LATE_NS = 25 * MS;
    /// How late a frame is when the sound stops: shorter gaps would be heard more than the lag.
    static constexpr s64 HOLD_AFTER_NS = 70 * MS;
    static constexpr s64 LONGEST_HOLD_NS = 1500 * MS;
    static constexpr s64 MOST_OWED_NS = 400 * MS;
    static constexpr s64 MUCH_OWED_NS = 60 * MS;
    static constexpr s64 LITTLE_OWED_NS = 8 * MS;

    std::mutex mutex;
    s64 last_frame{};
    s64 frame_ns{GAME_REFRESH_NS};
    s64 owed_ns{}; ///< How far the sound is ahead of the picture.
    s64 held_ns{}; ///< Held since the last frame.
    bool holding{};
    Totals totals{};
};

/// Off unless boot.cfg asks for it: neither side touches the tracker.
inline std::atomic<bool> audio_waits_for_frames{false};
inline FrameLag frame_lag;

} // namespace Common
