// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>

#include "common/common_types.h"

namespace Kernel {

/// Core 3 lent to a game's background threads that wait too long for their own.
///
/// Breath of the Wild creates what comes into view ("ActorCreate", "PlacementMgr") at nearly the
/// lowest priority on cores 1 and 2, which run 87-96 % of the time here: animals and objects show
/// up once the player is next to them. Core 3, the system's on the console, has nothing to do.
/// Running there takes from the host core it shares, so it is a loan: after a wait, for a while.
///
/// No Windows, clock or kernel object here: tools/xbox/tests/core-lending.cpp covers it.
namespace CoreLending {

inline constexpr s32 LENT_CORE = 3;
/// The scheduler's preemption runs this often; everything here counts in its ticks.
inline constexpr u32 TICK_MS = 10;

struct Rules {
    u32 wait_ms{}; ///< Runnable this long without its core; 0 turns the loans off.
    u32 run_ms{};  ///< Longest loan.
    u32 rest_ms{}; ///< Between two when the first was cut short.
    s32 least_priority{47}; ///< Threads from this priority down (the game's frame is above).
    s32 most_priority{63};  ///< And up to this one.
    /// Not a loan: a thread in that range that waited once may use core 3 from then on, whenever
    /// its own is busy and that one is not. With loans of 30 ms Breath of the Wild's PlacementMgr
    /// still waited 17 of every 30 seconds, and core 3 ran a fifth of the time.
    bool open{};

    [[nodiscard]] constexpr bool Enabled() const {
        return wait_ms != 0;
    }
    [[nodiscard]] constexpr bool Covers(s32 priority) const {
        return priority >= least_priority && priority <= most_priority;
    }
};

/// Of one thread; written by the preemption tick, under the scheduler lock.
class WaitTrack {
public:
    /// The thread is runnable and not running at this tick. Ticks in a row it has been so.
    u32 Waiting(u64 tick) {
        in_a_row = seen + 1 == tick ? in_a_row + 1 : 1;
        seen = tick;
        waited.fetch_add(1, std::memory_order_relaxed);
        if (in_a_row > longest.load(std::memory_order_relaxed)) {
            longest.store(in_a_row, std::memory_order_relaxed);
        }
        return in_a_row;
    }
    void Lent() {
        lent.fetch_add(1, std::memory_order_relaxed);
    }

    struct Taken {
        u32 waited_ms;
        u32 longest_ms;
        u32 lent_ms;
        s64 cpu_ticks;
    };
    /// What happened since the last call, for the log (one reader).
    Taken Take(s64 cpu_ticks) {
        const Taken taken{waited.exchange(0, std::memory_order_relaxed) * TICK_MS,
                          longest.exchange(0, std::memory_order_relaxed) * TICK_MS,
                          lent.exchange(0, std::memory_order_relaxed) * TICK_MS,
                          cpu_ticks - cpu_taken};
        cpu_taken = cpu_ticks;
        return taken;
    }

private:
    u64 seen{};
    u32 in_a_row{};
    std::atomic<u32> waited{};
    std::atomic<u32> longest{};
    std::atomic<u32> lent{};
    s64 cpu_taken{};
};

/// When to lend and when to take back, one step per tick.
class Clock {
public:
    enum class Step { None, Lend, Return };

    /// lent: a thread has the core; runnable: it still has work. longest_wait: ticks in a row of
    /// the thread that has waited most (0: none waits). core_free: nothing else is on it.
    Step Tick(const Rules& rules, bool lent, bool runnable, u32 longest_wait, bool core_free) {
        if (lent) {
            ++ran;
            if (!runnable) {
                rest = 0; // It finished: the next one may come.
                return Step::Return;
            }
            if (ran * TICK_MS >= rules.run_ms || !rules.Enabled()) {
                rest = rules.rest_ms / TICK_MS;
                return Step::Return;
            }
            return Step::None;
        }
        if (rest != 0) {
            --rest;
            return Step::None;
        }
        if (!rules.Enabled() || !core_free || longest_wait * TICK_MS < rules.wait_ms ||
            longest_wait == 0) {
            return Step::None;
        }
        ran = 0;
        return Step::Lend;
    }

private:
    u32 ran{};
    u32 rest{};
};

namespace Detail {
inline std::atomic<u32> wait_ms{};
inline std::atomic<u32> run_ms{};
inline std::atomic<u32> rest_ms{};
inline std::atomic<s32> least_priority{47};
inline std::atomic<s32> most_priority{63};
inline std::atomic<bool> open{};
} // namespace Detail

/// boot.cfg "guest_lend_core=WAIT,RUN,REST" (ms) or "guest_lend_core=open", and
/// "guest_lend_priority=LEAST,MOST".
inline void Configure(const Rules& rules) {
    Detail::run_ms.store(rules.run_ms, std::memory_order_relaxed);
    Detail::rest_ms.store(rules.rest_ms, std::memory_order_relaxed);
    Detail::least_priority.store(rules.least_priority, std::memory_order_relaxed);
    Detail::most_priority.store(rules.most_priority, std::memory_order_relaxed);
    Detail::open.store(rules.open, std::memory_order_relaxed);
    Detail::wait_ms.store(rules.wait_ms, std::memory_order_relaxed);
}

[[nodiscard]] inline Rules Current() {
    return {Detail::wait_ms.load(std::memory_order_relaxed),
            Detail::run_ms.load(std::memory_order_relaxed),
            Detail::rest_ms.load(std::memory_order_relaxed),
            Detail::least_priority.load(std::memory_order_relaxed),
            Detail::most_priority.load(std::memory_order_relaxed),
            Detail::open.load(std::memory_order_relaxed)};
}

} // namespace CoreLending
} // namespace Kernel
