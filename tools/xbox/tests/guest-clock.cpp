// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Guest clock gate: the counter never goes back, keeps its percent, hides one late frame and not
// a run of them, and catches no reader with a slot half written.
#include "core/guest_clock.h"
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using Core::Timing::GuestClock;
namespace {
constexpr u64 MS = GuestClock::TICKS_PER_MS;
void Expect(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
double Ms(u64 ticks) { return static_cast<double>(ticks) / static_cast<double>(MS); }
} // namespace
int main() try {
    {
        GuestClock clock;
        Expect(clock.Scale(12345) == 12345, "100 % is the host's counter");
        clock.SetPercent(1000 * MS, 90);
        Expect(clock.Scale(1000 * MS) == 1000 * MS, "no jump on a change");
        Expect(clock.Scale(1100 * MS) == 1090 * MS, "90 %");
        Expect(!clock.OnFrame(1100 * MS), "no budget hides nothing");
        Expect(clock.Scale(1300 * MS) == (1090 + 180) * MS, "late frames run at the percent");
        clock.SetPercent(1300 * MS, 100);
        Expect(clock.Scale(1310 * MS) == (1090 + 180 + 10) * MS, "back to 100 %");
    }
    {
        GuestClock clock;
        clock.SetPercent(0, 90);
        clock.SetFrameBudget(34);
        u64 now = 5000 * MS;
        clock.OnFrame(now);
        for (int i = 0; i < 100; ++i) { now += 33 * MS + MS / 3; Expect(clock.OnFrame(now), "30 fps"); }
        const u64 start = clock.Scale(now);
        Expect(Ms(clock.Scale(now + 33 * MS) - start) > 29.6, "a frame in time reads at 90 %");
        const double late = Ms(clock.Scale(now + 120 * MS) - start);
        Expect(late > 30.6 && late < 32.5, "a 120 ms frame reads as one in time");
        const double load = Ms(clock.Scale(now + 2400 * MS) - start);
        Expect(load > 1800.0 && load < 1850.0, "past the limit it runs at the percent again");
        now += 120 * MS;
        Expect(clock.OnFrame(now), "one pause is not sustained lateness");
        const u64 after = clock.Scale(now);
        Expect(Ms(after - start) > 30.6 && Ms(after - start) < 32.5, "no jump at the next frame");
        bool hidden = true;
        int frames = 0;
        while (hidden && frames < 200) { now += 50 * MS; hidden = clock.OnFrame(now); ++frames; }
        Expect(!hidden && frames > 3 && frames < 40, "20 fps for long is not hidden");
        const u64 slow = clock.Scale(now);
        Expect(clock.Scale(now + 50 * MS) - slow == 45 * MS, "sustained lateness is told");
        frames = 0;
        while (!hidden && frames < 200) { now += 33 * MS + MS / 3; hidden = clock.OnFrame(now); ++frames; }
        Expect(hidden && frames < 100, "hides again after recovering");
        u64 last = clock.Scale(now);
        for (u64 step = 0; step < 6000; ++step) {
            now += 7 * MS / 5;
            if (step % 24 == 0 || step % 61 == 0) clock.OnFrame(now);
            const u64 value = clock.Scale(now);
            Expect(value >= last, "went back");
            last = value;
        }
    }
    {
        // A game that chose 20 fps, then asks for 30 again. 30 fps are two vsyncs, 20 are three.
        const auto back_at_30 = [](bool follows) {
            GuestClock clock;
            clock.SetPercent(0, 90);
            clock.SetFrameBudget(34);
            u64 now = 5000 * MS;
            const auto frame = [&](u64 ms, u32 interval) {
                now += ms * MS;
                return clock.OnFrame(now, follows ? interval : 0);
            };
            for (int i = 0; i < 60; ++i) frame(33, 2);
            for (int i = 0; i < 100; ++i) frame(50, 3);
            Expect(!frame(50, 3), "the game sees what its frames take at 20 fps");
            // The first frame it queues at the new rate still took the old one's 50 ms.
            const bool hides = frame(50, 2);
            const u64 start = clock.Scale(now);
            const double late = Ms(clock.Scale(now + 45 * MS) - start);
            Expect(hides ? late < 31.5 : late > 40.0, "45 ms at 90 %, or a frame in time");
            // One it cannot hold is told soon after.
            int frames = 0;
            bool hidden = hides;
            while (hidden && frames < 200) { hidden = frame(50, 2); ++frames; }
            Expect(!hides || (frames > 5 && frames < 25), "too slow for 30 is not hidden for long");
            return hides;
        };
        Expect(!back_at_30(false), "without the interval, 20 fps counted as lateness");
        Expect(back_at_30(true), "with it, the game gets a fair try at 30");
        // Down to 20, or steady: the average goes on as it was.
        GuestClock clock;
        clock.SetFrameBudget(34);
        u64 now = 1000 * MS;
        for (int i = 0; i < 100; ++i) { now += 45 * MS; clock.OnFrame(now, 2); }
        now += 45 * MS;
        Expect(!clock.OnFrame(now, 2), "steady lateness at one rate");
        now += 45 * MS;
        Expect(!clock.OnFrame(now, 3), "a lower rate forgets nothing");
    }
    {
        GuestClock clock;
        clock.Reset(700 * MS, 300 * MS);
        Expect(clock.Scale(710 * MS) == 310 * MS, "rebased");
    }
    {
        // Readers against a writer: a torn slot would jump by the bases mixed.
        GuestClock clock;
        clock.SetPercent(0, 90);
        clock.SetFrameBudget(34);
        std::atomic<u64> host{1000 * MS};
        std::atomic<bool> stop{};
        std::atomic<bool> bad{};
        std::vector<std::thread> readers;
        for (int r = 0; r < 2; ++r) {
            readers.emplace_back([&] {
                u64 last = 0;
                while (!stop) {
                    const u64 value = clock.Scale(host.load());
                    if (value < last || value > host.load()) bad = true;
                    last = value;
                }
            });
        }
        for (int i = 0; i < 300000; ++i) clock.OnFrame(host.fetch_add(20 * MS) + 20 * MS);
        stop = true;
        for (auto& reader : readers) reader.join();
        Expect(!bad, "a reader saw a torn clock");
    }
    std::cout << "PASS guest clock: percent, one late frame, sustained lateness, back to 30 fps, "
                 "loading, rebase, concurrent readers\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
