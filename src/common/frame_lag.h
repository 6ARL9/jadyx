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
/// The lag is counted frame by frame and the sound waits for the picture: for a few hundredths of a
/// second by repeating pieces of itself (SoundStretch), for a stall everyone sees by stopping. It
/// first made up 1 to 4 % of the time, by its speed: after a stall of 100 ms the voices were ahead
/// of the lips for 3 to 10 seconds more, and in the heavier scenes there was always a last one.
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
    struct Step {
        Play play{Play::On};
        s64 longer_ns{}; ///< Repeat up to this much of the sound just played; tell Longer().
    };

    struct Totals {
        u64 holds;
        s64 held_ns;
        s64 slowed_ns;
        u64 repeats;
        s64 repeated_ns;
        u64 hurried; ///< frames shown for one refresh less
        s64 most_behind_ns;
        s64 apart_ns; ///< how long the sound was heard more than APART_NS ahead
    };

    /// A new frame of the game goes to the screen, for `vsyncs` refreshes. True: one less, the
    /// picture is behind.
    [[nodiscard]] bool Frame(s64 now, u32 vsyncs) {
        std::scoped_lock lock{mutex};
        const s64 took = now - last_frame;
        const u32 before = last_vsyncs;
        last_frame = now;
        last_vsyncs = vsyncs;
        repeats_waiting = 0;
        const bool video = last_video != 0 && now - last_video < VIDEO_NS;
        if (vsyncs != SCENE_VSYNCS || video) {
            in_scene = false;
            behind_ns = 0;
            return false;
        }
        if (in_scene) {
            // Past the longest stall it was a load or the menu: what comes next starts together.
            behind_ns = took > LONGEST_STALL_NS
                            ? 0
                            : std::clamp(behind_ns + took - FRAME_NS, -FRAME_NS, MOST_BEHIND_NS);
        } else {
            // The scene's first frame is often its slowest, and its sound began with it.
            const s64 late = took - static_cast<s64>(before) * FRAME_NS / 2;
            behind_ns = before != 0 && took < FIRST_STALL_NS
                            ? std::clamp<s64>(late, 0, FIRST_BEHIND_NS)
                            : 0;
        }
        in_scene = true;
        totals.most_behind_ns = std::max(totals.most_behind_ns, behind_ns);
        if (behind_ns < HURRY_NS) {
            return false;
        }
        ++totals.hurried;
        return true;
    }

    /// The output is about to fill a period of `length` nanoseconds.
    Step Period(s64 now, s64 length) {
        std::scoped_lock lock{mutex};
        const s64 waited = now - last_frame;
        const bool waiting = in_scene && waited < LONGEST_STALL_NS;
        const s64 overdue = waiting ? std::max<s64>(waited - FRAME_NS, 0) : 0;
        const s64 ahead = waiting ? behind_ns + overdue : 0; // the sound, of the picture
        const bool stop = holding ? ahead > TOGETHER_NS || overdue > HOLD_AFTER_NS
                                  : ahead > HOLD_BEHIND_NS || overdue > HOLD_AFTER_NS;
        if (stop) {
            if (!holding) {
                holding = true;
                ++totals.holds;
                return {Play::FadeOut};
            }
            behind_ns -= length;
            totals.held_ns += length;
            return {Play::Silence};
        }
        if (const double rate = RateLocked(); rate != 1.0) {
            const s64 slowed = static_cast<s64>(static_cast<double>(length) * (1.0 - rate));
            behind_ns -= slowed;
            totals.slowed_ns += slowed;
        }
        if (holding) {
            holding = false;
            return {Play::FadeIn};
        }
        if (ahead > APART_NS) {
            totals.apart_ns += length;
        }
        if (rest != 0) {
            --rest;
            return {};
        }
        if (ahead <= REPEAT_FROM_NS || repeats_waiting == MOST_REPEATS_WAITING) {
            return {};
        }
        return {Play::On, ahead - TOGETHER_NS / 2};
    }

    /// The output repeated this much, after Period() asked for it.
    void Longer(s64 ns) {
        std::scoped_lock lock{mutex};
        behind_ns -= ns;
        totals.repeated_ns += ns;
        ++totals.repeats;
        ++repeats_waiting;
        rest = REST_PERIODS;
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
        last_vsyncs = 0;
        last_video = 0;
        rest = 0;
        in_scene = false;
        totals = {};
    }

    /// A picture of a recorded video was decoded. Only then is one playing: Bayonetta 3 opens the
    /// next one at the start of a scene, and that whole scene was left alone (44 s, in which three
    /// stalls put the picture 0.9 s behind).
    void VideoPicture(s64 now) {
        std::scoped_lock lock{mutex};
        last_video = now;
        in_scene = false;
        behind_ns = 0;
    }

    [[nodiscard]] Totals TakeTotals() {
        std::scoped_lock lock{mutex};
        const Totals taken = totals;
        totals = {};
        return taken;
    }

private:
    /// Only for the slow drift between the display's clock and the sound's: too little to hear.
    [[nodiscard]] double RateLocked() const {
        return !in_scene || holding     ? 1.0
               : behind_ns > BEHIND_NS  ? 0.99
               : behind_ns < -BEHIND_NS ? 1.01
                                        : 1.0;
    }

    static constexpr s64 MS = 1'000'000;
    static constexpr u32 SCENE_VSYNCS = 2;
    /// A video with no new picture for this long is not on screen: they have 24 or more a second,
    /// and the longest stalls seen in one took 0.6 s.
    static constexpr s64 VIDEO_NS = 1000 * MS;
    /// What a frame of such a scene stands for. A 59.94 Hz display shows it 0.03 ms longer.
    static constexpr s64 FRAME_NS = 33'333'333;
    /// A frame shown for one refresh less makes up 16.7 ms, and is seen: only past a stall.
    static constexpr s64 HURRY_NS = 45 * MS;
    /// How late a frame is when the sound stops: shorter gaps would be heard more than the lag.
    static constexpr s64 HOLD_AFTER_NS = 80 * MS;
    /// So far behind, the sound stops too, until they are together: repeating would take longer.
    static constexpr s64 HOLD_BEHIND_NS = 250 * MS;
    static constexpr s64 LONGEST_STALL_NS = 1500 * MS;
    static constexpr s64 MOST_BEHIND_NS = 3000 * MS;
    static constexpr s64 FIRST_STALL_NS = 500 * MS;
    static constexpr s64 FIRST_BEHIND_NS = 150 * MS;
    /// Sound this much ahead of the picture begins to be noticed (ITU-R BT.1359: 45 ms).
    static constexpr s64 APART_NS = 45 * MS;
    static constexpr s64 REPEAT_FROM_NS = 20 * MS;
    static constexpr s64 TOGETHER_NS = 10 * MS;
    static constexpr s64 BEHIND_NS = 6 * MS;
    /// Periods played as they are between two repeats.
    static constexpr u32 REST_PERIODS = 1;
    /// Repeats while one frame is awaited: more of the same sound would buzz.
    static constexpr u32 MOST_REPEATS_WAITING = 2;

    std::mutex mutex;
    s64 last_frame{};
    u32 last_vsyncs{};
    s64 behind_ns{}; ///< How far the picture was behind the sound when its last frame came.
    u32 rest{};
    u32 repeats_waiting{};
    s64 last_video{};
    bool in_scene{};
    bool holding{};
    Totals totals{};
};

/// Off unless boot.cfg asks for it: neither side touches the tracker.
inline std::atomic<bool> audio_waits_for_frames{false};
inline FrameLag frame_lag;

} // namespace Common
