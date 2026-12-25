// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -Isrc tools/xbox/tests/core-lending.cpp
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "core/hle/kernel/core_lending.h"

using namespace Kernel::CoreLending;
using Step = Clock::Step;

int main() {
    const Rules rules{60, 30, 20};
    {
        // Ticks in a row, not in total.
        WaitTrack track;
        assert(track.Waiting(10) == 1 && track.Waiting(11) == 2 && track.Waiting(12) == 3);
        assert(track.Waiting(14) == 1 && track.Waiting(15) == 2);
        track.Lent();
        auto taken = track.Take(500);
        assert(taken.waited_ms == 50 && taken.longest_ms == 30 && taken.lent_ms == 10 &&
               taken.cpu_ticks == 500);
        taken = track.Take(700);
        assert(taken.waited_ms == 0 && taken.longest_ms == 0 && taken.cpu_ticks == 200);
        assert(track.Waiting(16) == 3); // the report does not restart the wait
    }
    {
        Clock clock;
        for (u32 waited = 0; waited < 6; ++waited) {
            assert(clock.Tick(rules, false, false, waited, true) == Step::None);
        }
        assert(clock.Tick(rules, false, false, 6, false) == Step::None); // the core is taken
        assert(clock.Tick(rules, false, false, 6, true) == Step::Lend);
        // Cut short after 30 ms: 20 ms of rest, whoever waits.
        assert(clock.Tick(rules, true, true, 9, true) == Step::None);
        assert(clock.Tick(rules, true, true, 9, true) == Step::None);
        assert(clock.Tick(rules, true, true, 9, true) == Step::Return);
        assert(clock.Tick(rules, false, false, 50, true) == Step::None);
        assert(clock.Tick(rules, false, false, 50, true) == Step::None);
        assert(clock.Tick(rules, false, false, 50, true) == Step::Lend);
        // Done by itself: no rest.
        assert(clock.Tick(rules, true, false, 50, true) == Step::Return);
        assert(clock.Tick(rules, false, false, 50, true) == Step::Lend);
        // Turned off meanwhile: given back at once, and never again.
        assert(clock.Tick(Rules{}, true, true, 50, true) == Step::Return);
        for (int tick = 0; tick < 100; ++tick) {
            assert(clock.Tick(Rules{}, false, false, 50, true) == Step::None);
        }
    }
    {
        // Threads that never stop waiting get at most run / (run + rest) of the core.
        Clock clock;
        bool lent = false;
        int busy = 0;
        for (int tick = 0; tick < 10000; ++tick) {
            const Step step = clock.Tick(rules, lent, true, 100, true);
            lent = step == Step::Lend || (lent && step != Step::Return);
            busy += lent;
        }
        assert(busy <= 6000 && busy > 4000);
        std::printf("duty %d %%\n", busy / 100);
    }
    Configure({60, 30, 20, 48});
    assert(Current().wait_ms == 60 && Current().least_priority == 48 && Current().Enabled());
    std::puts("PASS: core lending (waits in a row, loans cut and rested, off, duty)");
}
