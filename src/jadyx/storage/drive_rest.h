// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>

namespace Jadyx {

/// When to read a little from a drive so it does not go to rest, and what its rests cost the game.
///
/// A portable drive parks its heads, or its USB link sleeps, after some seconds without reads. In
/// four sessions of a Series S the first slow read after ten quiet seconds took 325 ms (median of
/// 66), against 20 ms for one that followed another: a scene change stayed black for as long, and
/// what the game streams came that much later. Times in milliseconds of a clock that only goes
/// forward. Not synchronized.
class DriveRest {
public:
    /// A game's read after this long without another finds a drive left alone resting.
    static constexpr std::uint64_t QUIET_MS = 10'000;
    /// What only a drive that wakes up takes: other reads logged as slow stay under 100.
    static constexpr std::uint64_t WAKING_MS = 200;

    struct Stats {
        std::uint64_t touches{};
        std::uint64_t slow_touches{};
        std::uint64_t longest_touch_ms{};
        std::uint64_t reads{};
        std::uint64_t quiet_reads{};      ///< the game's, QUIET_MS or more after its last one
        std::uint64_t slow_quiet_reads{}; ///< of those, WAKING_MS or longer
        std::uint64_t longest_quiet_ms{};
    };

    explicit DriveRest(std::uint64_t now_ms = 0) : last_any_ms{now_ms}, last_read_ms{now_ms} {}

    void BeginRead() noexcept {
        ++reading;
    }

    /// A read of the game's ended, begun at began_ms.
    void EndRead(std::uint64_t began_ms, std::uint64_t now_ms) noexcept {
        reading -= reading != 0 ? 1 : 0;
        ++stats.reads;
        const std::uint64_t took = now_ms - std::min(began_ms, now_ms);
        if (began_ms >= last_read_ms && began_ms - last_read_ms >= QUIET_MS) {
            ++stats.quiet_reads;
            stats.slow_quiet_reads += took >= WAKING_MS ? 1 : 0;
            stats.longest_quiet_ms = std::max(stats.longest_quiet_ms, took);
        }
        last_read_ms = std::max(last_read_ms, now_ms);
        last_any_ms = std::max(last_any_ms, now_ms);
    }

    /// A read of ours, only to keep the drive awake.
    void Touched(std::uint64_t began_ms, std::uint64_t now_ms) noexcept {
        const std::uint64_t took = now_ms - std::min(began_ms, now_ms);
        ++stats.touches;
        stats.slow_touches += took >= WAKING_MS ? 1 : 0;
        stats.longest_touch_ms = std::max(stats.longest_touch_ms, took);
        last_any_ms = std::max(last_any_ms, now_ms);
    }

    /// Milliseconds until the drive needs a read of ours; 0 for now. A read of the game's under way
    /// keeps it awake by itself.
    [[nodiscard]] std::uint64_t DueIn(std::uint64_t now_ms, std::uint64_t every_ms) const noexcept {
        if (reading != 0) {
            return every_ms;
        }
        const std::uint64_t quiet = now_ms - std::min(last_any_ms, now_ms);
        return quiet >= every_ms ? 0 : every_ms - quiet;
    }

    [[nodiscard]] const Stats& GetStats() const noexcept {
        return stats;
    }

private:
    std::uint64_t last_any_ms;  ///< end of the last read, the game's or ours
    std::uint64_t last_read_ms; ///< end of the game's last one
    std::uint32_t reading{};
    Stats stats{};
};

} // namespace Jadyx
