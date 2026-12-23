// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

#include "common/common_types.h"

namespace Core::Timing {

/// The guest's tick counter as a function of the host's: a percent of real time and, with a frame
/// budget, less than that for the part of a frame that runs late.
///
/// A game with a dynamic vsync measures its frames with this counter and drops to 20 fps by itself
/// when one takes too long, for some 17 frames each time. Breath of the Wild did it 9.8 times a
/// minute in a 100 minute session, and that cost four times what the pauses that set it off did
/// (138 s against 36 s). With the counter at 90 % it did it less than half as often as with it at
/// 100 % (12 against 27 a minute, for the same pauses). The budget goes on from there: a frame the
/// host delays reads as one that took the budget, so one pause is one pause.
///
/// Sustained lateness is not hidden: with frames over SUSTAINED_MS on average the counter runs
/// at its percent throughout, and the game picks the frame rate it can hold.
///
/// A game that has dropped to 20 fps takes 50 ms a frame because it asked to. Counted as lateness,
/// that kept the budget off when the game went back to 30: Tears of the Kingdom tried it seven
/// times in ten seconds, and fell back each time at the first frame a little late. OnFrame takes
/// the vsyncs the game asks for, and the average starts again at the rate it goes up to.
class GuestClock {
public:
    static constexpr u64 TICKS_PER_MS = 19200; ///< CNTFRQ, 19.2 MHz.
    /// Past the budget the counter runs this many times slower. It never stops: a guest that
    /// spins on it must see it move.
    static constexpr u64 LATE_DIVISOR = 64;
    /// From here on the counter runs at its percent again: not a late frame but a loading screen,
    /// or a guest waiting with a timeout.
    static constexpr u64 LATE_END_MS = 400;
    static constexpr u64 SUSTAINED_MS = 38;
    /// Longest frame the average takes in: a single pause must not pass for sustained lateness.
    static constexpr u64 AVERAGE_CLAMP_MS = 60;
    static constexpr u64 AVERAGE_FRAMES = 32;
    static constexpr u64 VSYNC_TICKS = TICKS_PER_MS * 1000 / 60;

    /// No other thread may use the clock meanwhile.
    void Reset(u64 raw = 0, u64 guest = 0) {
        std::scoped_lock lock{mutex};
        const u64 next = sequence.load(std::memory_order_relaxed);
        Store(ring[next % RING], {raw, guest, percent, 0});
        last_frame = 0;
        last_interval = 0;
        average = 0;
    }

    void SetPercent(u64 raw, u32 new_percent) {
        std::scoped_lock lock{mutex};
        if (percent == new_percent) {
            return;
        }
        const u64 guest = Scale(raw);
        percent = new_percent;
        Publish({raw, guest, percent, 0});
    }

    /// Host milliseconds of a frame the counter runs at its percent for; 0 turns it off.
    void SetFrameBudget(u32 milliseconds) {
        budget.store(milliseconds * TICKS_PER_MS, std::memory_order_relaxed);
    }

    [[nodiscard]] bool HasFrameBudget() const noexcept {
        return budget.load(std::memory_order_relaxed) != 0;
    }

    /// The guest queued a frame: the next one starts here. True when its lateness is hidden.
    /// interval: the vsyncs it asked for the frame to stay up, 0 to leave its frame rate out.
    bool OnFrame(u64 raw, u32 interval = 0) {
        const u64 frame_budget = budget.load(std::memory_order_relaxed);
        std::scoped_lock lock{mutex};
        if (last_frame != 0 && raw > last_frame) {
            const u64 taken = (std::min)(raw - last_frame, AVERAGE_CLAMP_MS * TICKS_PER_MS);
            average = average == 0 ? taken
                                   : average - average / AVERAGE_FRAMES + taken / AVERAGE_FRAMES;
        }
        if (interval != 0) {
            if (interval < last_interval) {
                average = interval * VSYNC_TICKS;
            }
            last_interval = interval;
        }
        last_frame = raw;
        const bool hides = frame_budget != 0 && average <= SUSTAINED_MS * TICKS_PER_MS;
        Publish({raw, Scale(raw), percent, hides ? frame_budget : 0});
        return hides;
    }

    [[nodiscard]] u64 Scale(u64 raw) const noexcept {
        for (;;) {
            const u64 seen = sequence.load(std::memory_order_acquire);
            const Segment segment = Load(ring[seen % RING]);
            std::atomic_thread_fence(std::memory_order_acquire);
            // A reader stopped for RING - 1 changes may have read a slot being filled again.
            if (sequence.load(std::memory_order_relaxed) - seen < RING - 1) [[likely]] {
                return Apply(segment, raw);
            }
        }
    }

private:
    static constexpr u64 RING = 64;

    struct Segment {
        u64 raw_base;
        u64 guest_base;
        u64 percent;
        u64 budget;
    };
    struct Slot {
        std::atomic<u64> raw_base{};
        std::atomic<u64> guest_base{};
        std::atomic<u64> percent{100};
        std::atomic<u64> budget{};
    };

    static void Store(Slot& slot, const Segment& segment) noexcept {
        slot.raw_base.store(segment.raw_base, std::memory_order_relaxed);
        slot.guest_base.store(segment.guest_base, std::memory_order_relaxed);
        slot.percent.store(segment.percent, std::memory_order_relaxed);
        slot.budget.store(segment.budget, std::memory_order_relaxed);
    }

    [[nodiscard]] static Segment Load(const Slot& slot) noexcept {
        return {slot.raw_base.load(std::memory_order_relaxed),
                slot.guest_base.load(std::memory_order_relaxed),
                slot.percent.load(std::memory_order_relaxed),
                slot.budget.load(std::memory_order_relaxed)};
    }

    void Publish(const Segment& segment) noexcept {
        const u64 next = sequence.load(std::memory_order_relaxed) + 1;
        Store(ring[next % RING], segment);
        sequence.store(next, std::memory_order_release);
    }

    [[nodiscard]] static u64 Apply(const Segment& segment, u64 raw) noexcept {
        // A reader that took its ticks just before a change may be behind the new segment.
        if (raw <= segment.raw_base) {
            return segment.guest_base;
        }
        const u64 elapsed = raw - segment.raw_base;
        if (segment.budget == 0 || elapsed <= segment.budget) {
            return segment.guest_base + elapsed * segment.percent / 100;
        }
        constexpr u64 late_end = LATE_END_MS * TICKS_PER_MS;
        const u64 late = (std::min)(elapsed, (std::max)(late_end, segment.budget)) - segment.budget;
        const u64 rest = elapsed - segment.budget - late;
        return segment.guest_base + segment.budget * segment.percent / 100 + late / LATE_DIVISOR +
               rest * segment.percent / 100;
    }

    std::array<Slot, RING> ring{};
    std::atomic<u64> sequence{};
    std::atomic<u64> budget{};
    std::mutex mutex;
    u64 percent{100};
    u64 last_frame{};
    u32 last_interval{};
    u64 average{};
};

} // namespace Core::Timing
