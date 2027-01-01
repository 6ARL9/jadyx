// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A drive that parks itself, a game that reads from it now and then, and the small reads that keep
// it awake (jadyx/storage/drive_rest.h).
// g++ -std=c++20 -I src tools/xbox/tests/drive-rest.cpp && ./a.out

#include <cstdio>
#include <cstdlib>
#include <random>

#include "jadyx/storage/drive_rest.h"

using Jadyx::DriveRest;
using u64 = std::uint64_t;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("drive-rest FAIL line %d: %s\n", __LINE__, #condition);                    \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

namespace {
/// Rests 8 s after its last read, and takes 330 ms to wake up.
struct Drive {
    u64 last{};
    u64 Read(u64 now) {
        const u64 took = now - last >= 8000 ? 330 : 15;
        last = now + took;
        return took;
    }
};

struct Result {
    DriveRest::Stats stats;
    u64 waited{};
};

Result Play(u64 every_ms, unsigned seed) {
    std::mt19937 random{seed};
    Drive drive;
    DriveRest rest{0};
    Result result;
    u64 now = 0;
    u64 next_read = 500;
    while (now < 3'600'000) {
        const u64 due = every_ms != 0 ? now + rest.DueIn(now, every_ms) : ~0ULL;
        if (due < next_read) {
            now = due;
            CHECK(rest.DueIn(now, every_ms) == 0);
            const u64 took = drive.Read(now);
            rest.Touched(now, now + took);
            now += took;
            CHECK(rest.DueIn(now, every_ms) == every_ms);
            next_read = std::max(next_read, now);
            continue;
        }
        now = next_read;
        rest.BeginRead();
        CHECK(every_ms == 0 || rest.DueIn(now + 60'000, every_ms) == every_ms);
        const u64 took = drive.Read(now);
        rest.EndRead(now, now + took);
        result.waited += took;
        now += took;
        next_read = now + (random() % 3 == 0 ? 10'000 + random() % 40'000 : random() % 900);
    }
    result.stats = rest.GetStats();
    return result;
}
} // namespace

int main() {
    u64 waited_alone = 0;
    u64 waited_awake = 0;
    for (unsigned seed = 1; seed <= 200; ++seed) {
        const Result alone = Play(0, seed);
        const Result awake = Play(4000, seed);
        CHECK(alone.stats.touches == 0);
        CHECK(alone.stats.quiet_reads > 50);
        CHECK(alone.stats.slow_quiet_reads == alone.stats.quiet_reads);
        CHECK(alone.stats.longest_quiet_ms == 330);
        CHECK(awake.stats.quiet_reads > 50);
        CHECK(awake.stats.slow_quiet_reads == 0);
        CHECK(awake.stats.slow_touches == 0);
        CHECK(awake.stats.touches < 3'600'000 / 4000);
        waited_alone += alone.waited;
        waited_awake += awake.waited;
    }
    CHECK(waited_awake * 3 < waited_alone);
    // Two reads at once: the drive is busy until both end.
    DriveRest rest{1000};
    rest.BeginRead();
    rest.BeginRead();
    rest.EndRead(1000, 1100);
    CHECK(rest.DueIn(9000, 4000) == 4000);
    rest.EndRead(1050, 9100);
    CHECK(rest.DueIn(9100, 4000) == 4000 && rest.DueIn(13'100, 4000) == 0);
    rest.EndRead(9100, 9101); // one too many: harmless
    CHECK(rest.DueIn(20'000, 4000) == 0);
    std::printf("drive-rest PASS: the game waited %llu s for a drive left alone, %llu s for one kept "
                "awake\n",
                static_cast<unsigned long long>(waited_alone / 1000),
                static_cast<unsigned long long>(waited_awake / 1000));
}
