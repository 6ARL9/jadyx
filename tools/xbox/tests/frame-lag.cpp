// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -I src tools/xbox/tests/frame-lag.cpp

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <random>
#include <vector>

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
constexpr s64 Frame60 = 16'683'333;
constexpr s64 PeriodNs = 10 * Ms;

/// Plays frames of the given lengths against 10 ms output periods. Returns how far the sound ends
/// up ahead of the scene, which moves on one nominal frame per frame.
struct Session {
    Common::FrameLag lag;
    s64 now = 1'000'000'000;
    s64 next_period = now;
    double sound = 0;
    double scene = 0;
    int silent = 0;
    Common::FrameLag::Play last = Common::FrameLag::Play::On;

    void Frame(s64 took, u32 vsyncs = 1) {
        const s64 end = now + took;
        while (next_period < end) {
            const double rate = lag.Rate();
            const auto play = lag.Period(next_period, PeriodNs);
            using Play = Common::FrameLag::Play;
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
        now = end;
        lag.Frame(now, vsyncs, Frame60);
        scene += 1e9 / 60 * vsyncs;
    }
    double AheadMs() const { return (sound - scene) / Ms; }
};

} // namespace

int main() {
    {
        // On time, and slow all the time: the sound is left alone.
        Session session;
        for (int i = 0; i < 2000; ++i) session.Frame(Frame60);
        CHECK(session.silent == 0 && std::abs(session.AheadMs()) < 25);
        const double scene_only = session.AheadMs();
        for (int i = 0; i < 40; ++i) session.Frame(50 * Ms); // One stall after another.
        CHECK(session.silent == 0 && session.AheadMs() > scene_only);
        for (int i = 0; i < 5000; ++i) session.Frame(Frame60);
        CHECK(session.lag.Rate() >= 0.99);
        for (int i = 0; i < 2000; ++i) session.Frame(22 * Ms);
        CHECK(session.silent == 0 && session.lag.Rate() >= 0.99);
    }
    {
        // Ten minutes on a 59.94 Hz display: 0.6 s apart without this.
        Session session;
        for (int i = 0; i < 36000; ++i) session.Frame(Frame60);
        CHECK(session.silent == 0 && std::abs(session.AheadMs()) < 25);
    }
    {
        // The stalls of the scene Bayonetta 3 begins with: 1.3 s behind without this.
        Session session;
        for (int i = 0; i < 100; ++i) session.Frame(Frame60);
        const double before = session.AheadMs();
        double lost = 0;
        for (const int stall : {107, 268, 33, 700, 58, 81, 34, 91, 170, 84, 110, 33}) {
            session.Frame(stall * Ms);
            lost += stall - 16.68;
            for (int i = 0; i < 6; ++i) session.Frame(Frame60);
        }
        CHECK(lost > 1500);
        for (int i = 0; i < 1500; ++i) session.Frame(Frame60);
        std::printf("%.0f ms of stalls: the sound is %.0f ms ahead, %d ms of silence\n", lost,
                    session.AheadMs() - before, session.silent * 10);
        CHECK(std::abs(session.AheadMs() - before) < 120);
        CHECK(session.lag.Rate() >= 0.99);
    }
    {
        // A load without a frame: silent for a moment at most, and nothing to make up after it.
        Session session;
        for (int i = 0; i < 100; ++i) session.Frame(2 * Frame60, 2);
        session.Frame(7000 * Ms, 2);
        CHECK(session.silent <= 150 && session.silent > 100);
        for (int i = 0; i < 3; ++i) session.Frame(2 * Frame60, 2);
        CHECK(session.lag.Rate() >= 0.99);
        const int silent = session.silent;
        for (int i = 0; i < 300; ++i) session.Frame(2 * Frame60, 2);
        CHECK(session.silent == silent);
        // From 30 to 60 frames a second and back.
        for (int i = 0; i < 100; ++i) session.Frame(Frame60, 1);
        for (int i = 0; i < 100; ++i) session.Frame(2 * Frame60, 2);
        CHECK(session.silent == silent && session.lag.Rate() >= 0.99);
        const auto totals = session.lag.TakeTotals();
        CHECK(totals.holds == 1 && totals.held_ns == s64(silent) * PeriodNs);
    }
    {
        std::mt19937 rng{1};
        Session session;
        for (int i = 0; i < 20000; ++i) {
            session.Frame(rng() % 50 == 0 ? s64(20 + rng() % 600) * Ms : Frame60);
        }
        std::printf("random stalls: %.0f ms ahead after %.0f s\n", session.AheadMs(), session.scene / 1e9);
    }
    std::puts("PASS");
}
