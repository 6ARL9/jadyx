// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include "common/common_types.h"

namespace VideoCommon {

/// Render targets of a few texels the guest CPU reads back all the time, told from the ones it
/// reads once and keeps. tiny_reads_exact waits for the GPU on those reads: right for the colour
/// Breath of the Wild draws once for each type of water, twelve reads in a row and never again. The
/// same game reads its exposures and ambient light the same way every frame, where last frame's
/// value is as good, and waiting for them held the GPU thread 1.3 ms of every frame of the heavy
/// scenes, and up to 850 ms while a compute shader was being built ahead of them in the queue.
/// Guarded by the texture cache's lock.
class RecurrentReads {
public:
    /// Reads in different frames, none further apart than MAX_GAP, before one counts as recurrent.
    static constexpr u32 STEADY = 48;
    static constexpr u64 MAX_GAP = 12;
    static constexpr size_t MAX_ENTRIES = 32;

    /// A read of the target at this address, in this frame. True once it is a recurrent one.
    bool Note(u64 address, u64 frame) noexcept {
        Entry* oldest = &entries[0];
        for (Entry& entry : entries) {
            if (entry.reads != 0 && entry.address == address) {
                if (frame - entry.last_frame > MAX_GAP) {
                    entry.reads = 1;
                } else if (frame != entry.last_frame && entry.reads < STEADY) {
                    ++entry.reads;
                }
                entry.last_frame = frame;
                return entry.reads >= STEADY;
            }
            if (entry.reads == 0 ? oldest->reads != 0
                                 : oldest->reads != 0 && entry.last_frame < oldest->last_frame) {
                oldest = &entry;
            }
        }
        *oldest = Entry{.address = address, .last_frame = frame, .reads = 1};
        return false;
    }

private:
    struct Entry {
        u64 address{};
        u64 last_frame{};
        u32 reads{};
    };
    std::array<Entry, MAX_ENTRIES> entries{};
};

} // namespace VideoCommon
