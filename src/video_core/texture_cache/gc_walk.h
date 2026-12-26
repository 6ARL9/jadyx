// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <chrono>
#include "common/common_types.h"
namespace VideoCommon {

/// What became of an image the texture GC looked at.
enum class GcVisit : u8 {
    Kept,
    Evicted,
    Stop, ///< Not looked at: this walk may do no more.
};

/// One of the texture GC's walks over the images, least recently used first. Each frame it goes on
/// where the last one ran out of time, so images that always stay cannot hide the ones behind
/// them; past the newest it may evict, it starts over.
///
/// Breath of the Wild filled its memory for that reason: over the cap, with 6000 to 8500 images,
/// the walk for the emptier heaps used the frame's whole millisecond, and in the 8 minutes the game
/// was shortest of memory the walks after it looked at nothing.
///
/// A round over all of them that found nothing to evict, or next to nothing, will not find more in
/// the next frame: the walk rests for a while. The same game spent up to 1.7 ms of each frame's
/// drawing on looking again at images it had just decided to keep.
class GcWalk {
public:
    /// `visit(id)` for the images last used at `below` or before, for `budget_us` microseconds (0:
    /// no limit, nor any rest). `rest`: frames until the next round after one that evicted nothing.
    template <class Lru, class Visit>
    void Run(Lru& images, u64 below, u64 budget_us, u32 rest, Visit&& visit) {
        if (budget_us != 0 && resting != 0) {
            --resting;
            return;
        }
        resting = 0;
        const auto start = std::chrono::steady_clock::now();
        u64 at = resume;
        u32 kept_at = 0; ///< Images of tick `at` seen and kept, in this round.
        u32 looked = 0;
        bool stopped = false;
        images.ForEachItemFrom(resume, below, [&](auto id, u64 tick) {
            if (tick != at) {
                at = tick;
                kept_at = 0;
            }
            // Thousands of images share a tick after a load: the ones already kept are passed over.
            if (tick == resume && kept_at < passed) {
                ++kept_at;
                return false;
            }
            // Reading the clock costs as much as looking at an image: not for each one kept.
            if (budget_us != 0 && looked == CLOCK_EVERY) {
                looked = 0;
                if (std::chrono::steady_clock::now() - start >=
                    std::chrono::microseconds{budget_us}) {
                    stopped = true;
                    return true;
                }
            }
            switch (visit(id)) {
            case GcVisit::Kept:
                ++kept_at;
                ++looked;
                ++round_kept;
                return false;
            case GcVisit::Evicted:
                looked = CLOCK_EVERY; // took far longer than a look
                ++round_evicted;
                return false;
            case GcVisit::Stop:
                break;
            }
            stopped = true;
            return true;
        });
        resume = stopped ? at : 0;
        passed = stopped ? kept_at : 0;
        if (!stopped) {
            resting = round_evicted == 0                    ? rest
                      : round_evicted * FEW_IN < round_kept ? rest / 3
                                                            : 0;
            round_kept = 0;
            round_evicted = 0;
        }
    }

private:
    static constexpr u32 CLOCK_EVERY = 32;
    static constexpr u32 FEW_IN = 64; ///< One evicted in so many kept is next to nothing.
    u64 resume{}; ///< The tick the next walk starts at,
    u32 passed{}; ///< past this many images of it.
    u32 resting{}; ///< Frames left until the next round.
    u32 round_kept{};
    u32 round_evicted{};
};

} // namespace VideoCommon
