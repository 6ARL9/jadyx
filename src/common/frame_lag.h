// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

#include "common/common_types.h"

/// "audio_wait_frames=1": picture and sound stay together in scenes that move on by frames.
///
/// Bayonetta 3 plays its scenes at 30 frames a second (swap interval 2) and moves them on a 30th of
/// a second per frame, whatever the frame took: the same scene had 1349 frames in two sessions and
/// lasted 45.33 s in one and 45.68 s in the other. Its sound plays on meanwhile, so each frame that
/// comes a refresh late leaves the picture 17 ms further behind until the scene ends; two scenes
/// that ran at 25 frames a second lost 3.5 s in 22 s.
///
/// The lag is counted frame by frame and made up from both sides: a frame of the game stays on
/// screen one refresh instead of two while the picture is behind, so the game may catch up, and the
/// sound plays a little slower. Only a stall that everyone sees also stops the sound.
///
/// Scenes at 60 frames a second and recorded videos keep to the clock by themselves: nothing is
/// touched there. Before, their sound was stopped at each stall too (3.2 s in the first 90 s of a
/// session), and came late from then on.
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
        u64 hurried; ///< frames shown for one refresh less
        s64 most_behind_ns;
    };

    /// A new frame of the game goes to the screen, for `vsyncs` refreshes. True: one less, the
    /// picture is behind.
    [[nodiscard]] bool Frame(s64 now, u32 vsyncs) {
        std::scoped_lock lock{mutex};
        if (vsyncs != SCENE_VSYNCS || videos != 0) {
            in_scene = false;
            behind_ns = 0;
            held_ns = 0;
            return false;
        }
        if (in_scene) {
            const s64 took = now - last_frame;
            // Past the longest stall it was a load or the menu: what comes next starts together.
            behind_ns = took > LONGEST_STALL_NS
                            ? 0
                            : std::clamp(behind_ns + took - held_ns - FRAME_NS, -FRAME_NS,
                                         MOST_BEHIND_NS);
        }
        in_scene = true;
        held_ns = 0;
        last_frame = now;
        totals.most_behind_ns = std::max(totals.most_behind_ns, behind_ns);
        if (behind_ns < HURRY_NS) {
            return false;
        }
        ++totals.hurried;
        return true;
    }

    /// The output is about to fill a period of `length` nanoseconds.
    Play Period(s64 now, s64 length) {
        std::scoped_lock lock{mutex};
        const s64 waited = now - last_frame;
        if (in_scene && waited > FRAME_NS + HOLD_AFTER_NS && waited < LONGEST_STALL_NS) {
            if (!holding) {
                holding = true;
                ++totals.holds;
                return Play::FadeOut;
            }
            held_ns += length;
            totals.held_ns += length;
            return Play::Silence;
        }
        if (const double rate = RateLocked(); rate != 1.0) {
            const s64 slowed = static_cast<s64>(static_cast<double>(length) * (1.0 - rate));
            behind_ns -= slowed;
            totals.slowed_ns += slowed;
        }
        if (holding) {
            holding = false;
            return Play::FadeIn;
        }
        return Play::On;
    }

    /// Game samples to play per output sample: 1 when it is not for the picture to say.
    [[nodiscard]] double Rate() {
        std::scoped_lock lock{mutex};
        return RateLocked();
    }

    /// A game starts.
    void Reset() {
        std::scoped_lock lock{mutex};
        behind_ns = 0;
        held_ns = 0;
        videos = 0;
        in_scene = false;
        totals = {};
    }

    /// A recorded video starts (+1) or ends (-1).
    void Video(int change) {
        std::scoped_lock lock{mutex};
        videos = std::max(0, videos + change);
        if (videos != 0) {
            in_scene = false;
            behind_ns = 0;
        }
    }

    [[nodiscard]] Totals TakeTotals() {
        std::scoped_lock lock{mutex};
        const Totals taken = totals;
        totals = {};
        return taken;
    }

private:
    [[nodiscard]] double RateLocked() const {
        return !in_scene                    ? 1.0
               : behind_ns > VERY_BEHIND_NS ? 0.96
               : behind_ns > MUCH_BEHIND_NS ? 0.98
               : behind_ns > BEHIND_NS      ? 0.99
               : behind_ns < -BEHIND_NS     ? 1.01
                                            : 1.0;
    }

    static constexpr s64 MS = 1'000'000;
    static constexpr u32 SCENE_VSYNCS = 2;
    /// What a frame of such a scene stands for. A 59.94 Hz display shows it 0.03 ms longer.
    static constexpr s64 FRAME_NS = 33'333'333;
    /// A frame shown for one refresh less makes up 16.7 ms.
    static constexpr s64 HURRY_NS = 14 * MS;
    /// How late a frame is when the sound stops: shorter gaps would be heard more than the lag.
    static constexpr s64 HOLD_AFTER_NS = 100 * MS;
    static constexpr s64 LONGEST_STALL_NS = 1500 * MS;
    static constexpr s64 MOST_BEHIND_NS = 3000 * MS;
    static constexpr s64 VERY_BEHIND_NS = 200 * MS;
    static constexpr s64 MUCH_BEHIND_NS = 60 * MS;
    static constexpr s64 BEHIND_NS = 8 * MS;

    std::mutex mutex;
    s64 last_frame{};
    s64 behind_ns{}; ///< How far the picture is behind the sound.
    s64 held_ns{};   ///< The sound was stopped this long since the last frame.
    int videos{};
    bool in_scene{};
    bool holding{};
    Totals totals{};
};

/// Off unless boot.cfg asks for it: neither side touches the tracker.
inline std::atomic<bool> audio_waits_for_frames{false};
inline FrameLag frame_lag;

} // namespace Common
