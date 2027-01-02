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
    int repeats = 0;
    double worst = 0;         ///< most the sound was heard ahead, past the first frames
    int apart = 0;            ///< periods heard over 45 ms ahead
    double base = 0;
    bool measure = false;
    Play last = Play::On;
    s64 vsync = now;
    s64 ready = now;          ///< when the game finished its last frame
    s64 taken[2]{now, now};   ///< when the last two frames went to the screen
    int left = 0;             ///< refreshes the frame on screen still has

    void SoundTo(s64 end) {
        while (next_period < end) {
            const double rate = lag.Rate();
            const auto step = lag.Period(next_period, PeriodNs);
            const Play play = step.play;
            // Silence begins after a fade out and ends with a fade in.
            CHECK(play != Play::Silence || last == Play::Silence || last == Play::FadeOut);
            CHECK(play != Play::On || last == Play::On || last == Play::FadeIn);
            if (play == Play::Silence) {
                ++silent;
            } else {
                sound += double(PeriodNs) * rate;
                CHECK(step.longer_ns >= 0 && (step.longer_ns == 0 || play == Play::On));
                if (step.longer_ns >= 5 * Ms) {
                    // SoundStretch adds 5 to 20 ms, as the sound allows.
                    const s64 added = std::min<s64>(step.longer_ns, (5 + repeats * 7 % 16) * Ms);
                    sound -= double(added);
                    lag.Longer(added);
                    ++repeats;
                }
                if (measure) {
                    // The scene goes on with its frames; between two, by the clock.
                    const double shown = scene + std::min<double>(double(next_period - taken[1]), 33.4 * Ms);
                    const double ahead = (sound - shown) / Ms - base;
                    worst = std::max(worst, ahead);
                    apart += ahead > 45;
                }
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
    void Measure() {
        measure = true;
        const double shown = scene + std::min<double>(double(next_period - taken[1]), 33.4 * Ms);
        base = (sound - shown) / Ms;
    }
};

} // namespace

int main() {
    {
        // A scene on time, five minutes of it: 0.3 s apart without this on a 59.94 Hz display.
        Session session;
        session.Frames(100, 20, 2);
        const double before = session.AheadMs();
        session.Frames(9000, 20, 2);
        std::printf("on time: %.0f ms ahead after 5 minutes, %d repeats\n",
                    session.AheadMs() - before, session.repeats);
        CHECK(session.silent == 0 && session.repeats == 0);
        CHECK(std::abs(session.AheadMs() - before) < 15);
    }
    {
        // The scene of 0.4.4.70: frames of 45 ms at each cut, 28 ms of work otherwise.
        Session session;
        session.Frames(100, 28, 2);
        session.Measure();
        const double before = session.AheadMs();
        for (int cut = 0; cut < 12; ++cut) {
            session.Frames(4, 45, 2);
            session.Frames(25, 28, 2);
        }
        session.Frames(60, 28, 2);
        std::printf("late frames at each cut: %.0f ms ahead, %.0f at worst, %d ms over 45, %d repeats\n",
                    session.AheadMs() - before, session.worst, session.apart * 10, session.repeats);
        CHECK(session.silent == 0 && std::abs(session.AheadMs() - before) < 25);
        CHECK(session.worst < 60 && session.apart < 20);
    }
    {
        // The pauses of 0.4.4.73 in its long scene: 60 to 150 ms, one every five seconds. It was
        // over 45 ms ahead for seconds after each.
        Session session;
        session.Frames(100, 25, 2);
        session.Measure();
        const double before = session.AheadMs();
        for (const int pause : {72, 93, 106, 74, 150, 60}) {
            session.Frame(pause * Ms, 2);
            session.Frames(150, 25, 2);
        }
        std::printf("short pauses: %.0f ms ahead, %.0f at worst, %d ms over 45 in 30 s, %d repeats, "
                    "%d ms of silence\n", session.AheadMs() - before, session.worst,
                    session.apart * 10, session.repeats, session.silent * 10);
        CHECK(std::abs(session.AheadMs() - before) < 25 && session.apart < 60);
        CHECK(session.worst < 110);
    }
    for (const int stall : {250, 600, 1200}) {
        // A stall everyone sees: silence, then together again at once.
        Session session;
        session.Frames(100, 25, 2);
        session.Measure();
        const double before = session.AheadMs();
        session.Frame(stall * Ms, 2);
        session.Frames(15, 25, 2);
        std::printf("a stall of %d ms: %.0f ms ahead half a second later, %d ms of silence\n", stall,
                    session.AheadMs() - before, session.silent * 10);
        CHECK(session.silent > 0 && session.silent * 10 < stall + 40);
        CHECK(std::abs(session.AheadMs() - before) < 30);
    }
    {
        // Slower than the scene for ten seconds: the sound follows it.
        Session session;
        session.Frames(100, 25, 2);
        session.Measure();
        const double before = session.AheadMs();
        session.Frames(200, 40, 2);
        std::printf("ten slow seconds: %.0f ms ahead, %.0f at worst, ", session.AheadMs() - before,
                    session.worst);
        session.Frames(100, 25, 2);
        std::printf("%.0f ms after them, %d repeats\n", session.AheadMs() - before, session.repeats);
        CHECK(session.worst < 70 && session.silent == 0);
        CHECK(std::abs(session.AheadMs() - before) < 25);
    }
    {
        // A scene whose first frame is slow, after a stretch at 60: its sound waits for it.
        Session session;
        session.Frames(200, 10, 1);
        const double before = session.AheadMs();
        session.Frame(130 * Ms, 2);
        session.Frames(90, 25, 2);
        std::printf("a slow first frame: %.0f ms ahead\n", session.AheadMs() - before);
        CHECK(std::abs(session.AheadMs() - before) < 60);
    }
    {
        // A load, and scenes at 60: the sound goes on, no frame is hurried, none of it repeated.
        Session session;
        session.Frames(100, 25, 2);
        session.Frame(7000 * Ms, 2);
        CHECK(session.silent <= 150);
        session.Frames(100, 25, 2);
        session.Frame(20 * Ms, 1);
        const int silent = session.silent;
        const int repeats = session.repeats;
        session.Frames(3, 20, 1);
        static_cast<void>(session.lag.TakeTotals());
        for (int i = 0; i < 300; ++i) {
            session.Frame((i % 5 == 1 ? 200 : 20) * Ms, 1);
            CHECK(session.lag.Rate() == 1.0);
        }
        CHECK(session.silent == silent && session.repeats == repeats);
        const auto totals = session.lag.TakeTotals();
        CHECK(totals.holds == 0 && totals.hurried == 0 && totals.repeats == 0);
    }
    {
        // A recorded video, at 30 too.
        Session session;
        session.Frames(100, 25, 2);
        session.lag.VideoPicture(session.vsync);
        const int repeats = session.repeats;
        for (int i = 0; i < 100; ++i) {
            session.lag.VideoPicture(session.vsync);
            session.Frame((i % 10 == 0 ? 200 : 40) * Ms, 2);
        }
        CHECK(session.silent == 0 && session.repeats == repeats);
        CHECK(session.lag.TakeTotals().hurried == 0);
        // It stays open with nothing to show, and a scene plays: that is a scene.
        session.Frames(40, 25, 2); // the second it takes to tell
        session.Frames(50, 40, 2);
        CHECK(session.repeats > repeats);
        session.lag.Reset();
        CHECK(session.lag.Rate() == 1.0);
    }
    std::puts("PASS");
    return 0;
}
