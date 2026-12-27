// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Guest clock gate: the counter never goes back, keeps its percent, hides one late frame and not
// a run of them, and catches no reader with a slot half written.
#include "core/frame_rate_help.h"
#include "core/guest_clock.h"
#include <algorithm>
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
        // A game that measures its longest stage by the counter: three frames over 31 ms and it
        // asks for 3 vsyncs, thirty under 22 and it asks for 2. Seconds of 60 at the slower rate.
        using Core::Timing::FrameRateHelp;
        struct Result { double slow; double felt; u32 falls; };
        const auto play = [](FrameRateHelp::Rules rules, auto&& work_ms) {
            FrameRateHelp help;
            u32 interval = 2, late = 0, quick = 0, percent = 90, falls = 0;
            double now = 0.0, slow = 0.0, felt = 0.0;
            while (now < 60'000.0) {
                const double work = work_ms(now);
                const double frame = (std::max)(work, interval * 1000.0 / 60.0);
                const double measured = work * percent / 100.0;
                now += frame;
                slow += interval == 3 ? frame : 0.0;
                felt += interval * 1000.0 / 60.0; // the game's own time goes on by this
                late = measured > 31.0 ? late + 1 : 0;
                quick = measured < 22.0 ? quick + 1 : 0;
                if (interval == 2 && late >= 3) { interval = 3; late = quick = 0; ++falls; }
                if (interval == 3 && quick >= 30) { interval = 2; late = quick = 0; }
                percent = help.OnFrame(rules, 90, interval, static_cast<u32>(frame * 1000),
                                       static_cast<u32>(work * 1000), 5000);
            }
            return Result{slow / 1000.0, felt / now, falls};
        };
        constexpr FrameRateHelp::Rules help{.slower_percent = 50, .near_percent = 75};
        // A heavy second in the tenth, then work that fits but does not read as short.
        const auto stuck = [](double now) { return now > 10'000 && now < 11'000 ? 48.0 : 30.0; };
        Expect(play({}, stuck).slow > 45.0, "without help it stays at 20 fps for good");
        const Result freed = play(help, stuck);
        Expect(freed.slow < 4.0 && freed.falls < 4, "with it, back in seconds");
        // 45 ms of work fit nowhere: the game is told so and keeps its pace.
        const auto heavy = [](double now) { return now < 5'000 ? 25.0 : 45.0; };
        const Result still = play(help, heavy);
        Expect(still.slow > 50.0 && still.felt > 0.98, "too much work is not hidden");
        Expect(play(help, [](double) { return 20.0; }).falls == 0, "light work changes nothing");
        // It falls whatever it reads: left alone for longer each time.
        FrameRateHelp stubborn;
        u32 helped = 0;
        for (u32 i = 0; i < 200; ++i) stubborn.OnFrame(help, 90, 2, 33'333, 30'000, 5000);
        for (u32 i = 0; i < 6000; ++i) {
            const u32 interval = i % 40 < 35 ? 3 : 2;
            helped += stubborn.OnFrame(help, 90, interval, interval * 16'667, 30'000, 5000) == 50;
        }
        Expect(helped < 200, "a game that keeps falling is left alone");
        // 32 ms of work that become 44 at the faster rate. The game goes up once it reads short
        // frames and down after a few long ones, as in the heavy places of Tears of the Kingdom.
        const auto contended = [&](double heavy_ms, double extra) {
            FrameRateHelp learns;
            u32 interval = 2, late = 0, quick = 0, percent = 85, climbs = 0;
            for (double now = 0.0; now < 300'000.0;) {
                const double work =
                    now < 10'000.0 ? 15.0 : heavy_ms * (interval == 2 ? extra : 1.0);
                const double frame = (std::max)(work, interval * 1000.0 / 60.0);
                now += frame;
                late = work * percent / 100.0 > 31.0 ? late + 1 : 0;
                quick = work * percent / 100.0 < 22.0 ? quick + 1 : 0;
                if (interval == 2 && late >= 12) { interval = 3; late = quick = 0; }
                if (interval == 3 && quick >= 7) { interval = 2; late = quick = 0; ++climbs; }
                percent = learns.OnFrame(help, 85, interval, static_cast<u32>(frame * 1000),
                                         static_cast<u32>(work * 1000), 5000);
            }
            return climbs;
        };
        // It was 40 in five minutes, whatever the work.
        for (const double heavy_ms : {28.0, 32.0, 36.0}) {
            const u32 tries = contended(heavy_ms, 1.38);
            Expect(tries >= 1 && tries <= 9, "a rate that does not hold is not tried over and over");
        }
        // One fall right after going up teaches nothing yet: it goes up again within seconds.
        {
            FrameRateHelp once;
            for (u32 i = 0; i < 400; ++i) once.OnFrame(help, 90, 2, 33'333, 30'000, 5000);
            for (u32 i = 0; i < 40; ++i) once.OnFrame(help, 90, 3, 50'000, 32'000, 5000);
            for (u32 i = 0; i < 20; ++i) once.OnFrame(help, 90, 2, 45'000, 45'000, 5000);
            u32 waited = 0;
            while (waited < 1000 && once.OnFrame(help, 90, 3, 50'000, 33'000, 5000) != 50) ++waited;
            Expect(waited < 60, "one fall alone is not held against it");
        }
        Expect(contended(32.0, 1.0) == 0, "one that holds is kept");
        FrameRateHelp steady;
        for (u32 i = 0; i < 2000; ++i)
            Expect(steady.OnFrame(help, 90, 3, 50'000, 20'000, 5000) == 90, "20 fps of its own");
        Expect(FrameRateHelp{}.OnFrame({}, 85, 2, 33'000, 1, 1) == 85, "off");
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
                 "help to get there, "
                 "loading, rebase, concurrent readers\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
