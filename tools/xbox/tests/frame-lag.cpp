// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -I src tools/xbox/tests/frame-lag.cpp

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "common/frame_lag.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr s64 Ms = 1'000'000;
constexpr s64 Vsync = 16'683'333; // 59.94 Hz
constexpr s64 PeriodNs = 10 * Ms;
using Play = Common::FrameLag::Play;

/// A game with three buffers as the composer and the sound output see it: a buffer is taken at a
/// vsync once the one before has been on screen for its interval, and the game may be working on
/// the frame after the next one then. The scene moves on one frame's worth per frame shown.
struct Session {
    Common::FrameLag lag;
    s64 now = 1'000'000'000;
    s64 next_period = now;
    double sound = 0;
    double scene = 0;
    int silent = 0;
    Play last = Play::On;
    s64 vsync = now;
    s64 ready = now;          ///< when the game finished its last frame
    s64 taken[2]{now, now};   ///< when the last two frames went to the screen
    int left = 0;             ///< refreshes the frame on screen still has

    void SoundTo(s64 end) {
        while (next_period < end) {
            const double rate = lag.Rate();
            const Play play = lag.Period(next_period, PeriodNs);
            // Silence begins after a fade out and ends with a fade in.
            CHECK(play != Play::Silence || last == Play::Silence || last == Play::FadeOut);
            CHECK(play != Play::On || last == Play::On || last == Play::FadeIn);
            if (play == Play::Silence) {
                ++silent;
            } else {
                sound += double(PeriodNs) * rate;
            }
            last = play;
            next_period += PeriodNs;
        }
    }

    /// One frame that takes the game `work` nanoseconds, shown for `interval` refreshes.
    void Frame(s64 work, u32 interval) {
        ready = std::max(ready, taken[0]) + work;
        do {
            vsync += Vsync;
            if (left > 0) --left;
            SoundTo(vsync);
        } while (left > 0 || vsync < ready);
        left = static_cast<int>(interval) - (lag.Frame(vsync, interval) ? 1 : 0);
        taken[0] = taken[1];
        taken[1] = vsync;
        scene += 1e9 / 60 * interval;
    }
    void Frames(int count, double work_ms, u32 interval) {
        for (int i = 0; i < count; ++i) Frame(static_cast<s64>(work_ms * Ms), interval);
    }
    double AheadMs() const { return (sound - scene) / Ms; }
};

} // namespace

int main() {
    {
        // A scene on time, five minutes of it: 0.3 s apart without this on a 59.94 Hz display.
        Session session;
        session.Frames(100, 20, 2);
        const double before = session.AheadMs();
        session.Frames(9000, 20, 2);
        std::printf("on time: %.0f ms ahead after 5 minutes\n", session.AheadMs() - before);
        CHECK(session.silent == 0 && std::abs(session.AheadMs() - before) < 25);
    }
    {
        // The scene of 0.4.4.70: frames of 50 ms at each cut, 28 ms of work otherwise.
        Session session;
        session.Frames(100, 28, 2);
        const double before = session.AheadMs();
        for (int cut = 0; cut < 12; ++cut) {
            session.Frames(4, 45, 2);
            session.Frames(25, 28, 2);
        }
        session.Frames(60, 28, 2);
        std::printf("late frames at each cut: %.0f ms ahead\n", session.AheadMs() - before);
        CHECK(session.silent == 0 && std::abs(session.AheadMs() - before) < 40);
        CHECK(session.lag.TakeTotals().hurried > 10);
    }
    {
        // A stall of 250 ms, as at the first cut: a moment of silence, then together again.
        Session session;
        session.Frames(100, 25, 2);
        const double before = session.AheadMs();
        session.Frame(250 * Ms, 2);
        session.Frames(90, 25, 2);
        std::printf("a stall: %.0f ms ahead, %d ms of silence\n", session.AheadMs() - before,
                    session.silent * 10);
        CHECK(session.silent > 0 && session.silent <= 15);
        CHECK(std::abs(session.AheadMs() - before) < 40);
    }
    {
        // Slower than the scene for ten seconds: apart meanwhile, but less, and together later.
        Session session;
        session.Frames(100, 25, 2);
        const double before = session.AheadMs();
        session.Frames(200, 40, 2);
        const double worst = session.AheadMs() - before;
        session.Frames(400, 25, 2);
        std::printf("ten slow seconds: %.0f ms ahead, %.0f ms later on\n", worst,
                    session.AheadMs() - before);
        CHECK(worst > 0 && std::abs(session.AheadMs() - before) < 40 && session.silent == 0);
    }
    {
        // A load, and scenes at 60: the sound goes on, no frame is hurried.
        Session session;
        session.Frames(100, 25, 2);
        session.Frame(7000 * Ms, 2);
        CHECK(session.silent <= 150);
        const int silent = session.silent;
        static_cast<void>(session.lag.TakeTotals());
        session.Frames(100, 25, 2);
        for (int i = 0; i < 300; ++i) {
            session.Frame((i % 5 == 1 ? 200 : 20) * Ms, 1);
            CHECK(session.lag.Rate() == 1.0);
        }
        CHECK(session.silent == silent);
        const auto totals = session.lag.TakeTotals();
        CHECK(totals.holds == 0 && totals.hurried == 0);
    }
    {
        // A recorded video, at 30 too.
        Session session;
        session.Frames(100, 25, 2);
        session.lag.Video(1);
        for (int i = 0; i < 100; ++i) {
            session.Frame((i % 10 == 0 ? 300 : 40) * Ms, 2);
        }
        CHECK(session.silent == 0 && session.lag.TakeTotals().hurried == 0);
        session.lag.Video(-1);
        session.lag.Video(-1); // One that was never opened here.
        session.Frames(50, 40, 2);
        CHECK(session.lag.TakeTotals().hurried != 0);
        session.lag.Reset();
        CHECK(session.lag.Rate() == 1.0);
    }
    std::puts("PASS");
    return 0;
}
