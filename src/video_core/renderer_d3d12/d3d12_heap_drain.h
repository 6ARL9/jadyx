// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace D3D12 {

/// Which of the buffer heaps to empty by moving its buffers to the others. A heap goes back to the
/// system only when nothing is left in it, and a few long-lived buffers are enough to hold one:
/// after a load that peaked at 352 MiB, Tears of the Kingdom kept 480-512 MiB of heaps for 60 to
/// 190 MiB of buffers for the rest of the session, while its textures were dropped and decoded
/// again for lack of that memory.
///
/// No device or clock: tools/xbox/tests/heap-drain.cpp covers it.
struct HeapDrain {
    static constexpr std::size_t NONE = SIZE_MAX;
    static constexpr std::uint64_t NO_HEAP = UINT64_MAX;
    /// Free bytes left in the other heaps once the buffers are in: a load finds room, and the
    /// ranges need not fit exactly.
    static constexpr std::uint64_t SLACK = 32ULL << 20;
    /// Moved in one frame, so that a frame never copies a whole heap.
    static constexpr std::uint64_t BYTES_PER_FRAME = 6ULL << 20;
    static constexpr std::size_t BUFFERS_PER_FRAME = 12;
    /// Frames until the next heap, after one that emptied and after one that did not.
    static constexpr std::uint64_t NEXT_FRAMES = 60;
    static constexpr std::uint64_t RETRY_FRAMES = 1800;
    /// A heap that is not empty by then holds something that cannot move.
    static constexpr std::uint64_t GIVE_UP_FRAMES = 600;

    /// `used`: bytes in use of each heap (NO_HEAP: an empty slot or one to leave alone). The heap
    /// with the least in it, when the others have room for that and SLACK more; NONE otherwise.
    [[nodiscard]] static constexpr std::size_t Pick(std::span<const std::uint64_t> used,
                                                    std::uint64_t heap_size) {
        std::size_t least = NONE;
        std::uint64_t free = 0;
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (used[i] == NO_HEAP) {
                continue;
            }
            free += heap_size - used[i];
            if (used[i] != 0 && (least == NONE || used[i] < used[least])) {
                least = i;
            }
        }
        if (least == NONE) {
            return NONE;
        }
        const std::uint64_t others = free - (heap_size - used[least]);
        return others >= used[least] + SLACK ? least : NONE;
    }
};

} // namespace D3D12
