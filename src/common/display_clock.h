// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/common_types.h"

/// The display's refresh as the renderer measures it from the swapchain's frame statistics, for
/// the emulated vsync to follow ("vsync_follow_display=1", Service::VI::Conductor).
///
/// The emulated vsync ticked at 60.000 Hz against a TV refreshing at 59.94 Hz: the two drifted a
/// frame apart every 16.7 s and a frame was repeated each time (3-4 a minute in Metroid Prime
/// Remastered windows with no other drop, 0.4.4.25-0.4.4.31). Following the measured period, and
/// holding the vsync a few ms after each vblank, the game's frames reach the screen at a fixed
/// point of the refresh instead of drifting across it.
namespace Common::DisplayClock {

/// The measured refresh period, 0 until known.
inline std::atomic<u64> period_ns{0};
/// A vblank of the display (steady_clock nanoseconds since its epoch), 0 until known.
inline std::atomic<u64> vblank_ns{0};
/// "vsync_follow_display=1".
inline std::atomic<bool> follow{false};
/// "audio_follow_display=1": the audio output plays the guest's samples at the display's pace too.
inline std::atomic<bool> audio_follow{false};
/// How long after a vblank the emulated vsync aims to fire.
inline constexpr s64 VSYNC_OFFSET_NS = 3'000'000;

inline void Publish(u64 period, u64 vblank) noexcept {
    vblank_ns.store(vblank, std::memory_order_relaxed);
    period_ns.store(period, std::memory_order_release);
}

[[nodiscard]] inline s64 NowNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// The interval to the next emulated vsync for one that was due at `due_ns`: the display's period,
/// nudged (at most 0.2 ms a frame) toward VSYNC_OFFSET_NS after a vblank. 0 when the display is
/// not followed or not measured yet, or its refresh is not near 60 Hz.
[[nodiscard]] inline s64 NextVsyncInterval(s64 due_ns) noexcept {
    if (!follow.load(std::memory_order_relaxed)) {
        return 0;
    }
    const s64 period = static_cast<s64>(period_ns.load(std::memory_order_acquire));
    const s64 vblank = static_cast<s64>(vblank_ns.load(std::memory_order_relaxed));
    if (period < 16'400'000 || period > 17'000'000 || vblank == 0) {
        return 0;
    }
    s64 phase = (due_ns - vblank) % period;
    if (phase < 0) {
        phase += period;
    }
    s64 error = VSYNC_OFFSET_NS - phase;
    if (error > period / 2) {
        error -= period;
    } else if (error < -period / 2) {
        error += period;
    }
    constexpr s64 MAX_STEP_NS = 200'000;
    const s64 step = error / 8;
    return period + (step > MAX_STEP_NS ? MAX_STEP_NS : step < -MAX_STEP_NS ? -MAX_STEP_NS : step);
}

/// Guest audio frames to play per output frame: the followed display's refresh over 60 Hz (0.999 on
/// a 59.94 Hz TV), 1 when the display or the audio does not follow. Following the display, the
/// game's vsync runs 0.1% slow; its audio played at the device's 48 kHz drifted ahead of
/// vsync-paced video, 0.6 s over a ten-minute cutscene (Bayonetta 3).
[[nodiscard]] inline double AudioRate() noexcept {
    if (!follow.load(std::memory_order_relaxed) || !audio_follow.load(std::memory_order_relaxed)) {
        return 1.0;
    }
    const u64 period = period_ns.load(std::memory_order_acquire);
    if (period < 16'400'000 || period > 17'000'000) {
        return 1.0;
    }
    return 1'000'000'000.0 / 60.0 / static_cast<double>(period);
}

} // namespace Common::DisplayClock
