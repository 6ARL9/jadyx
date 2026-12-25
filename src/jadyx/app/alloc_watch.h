// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>
#include <vector>

// Diagnostic: the call stacks of the first operator new calls of chosen sizes ("alloc_watch=" in
// boot.cfg). The heap report gives the sizes of what fills the heaps but not their owners; a size
// seen there, watched here, names the code that allocates it. The check on every allocation is one
// relaxed load while nothing is watched.
namespace Jadyx::AllocWatch {

inline constexpr std::size_t MAX_SIZES = 16;
inline constexpr std::size_t MAX_CAPTURES = 32;
inline constexpr std::size_t MAX_FRAMES = 28;

/// Sets the sizes to watch (at most MAX_SIZES); call before the allocations of interest.
void Watch(std::span<const std::size_t> sizes) noexcept;

struct Capture {
    std::size_t size;
    unsigned short frame_count;
    void* frames[MAX_FRAMES];
};

/// Captures recorded since the last call, each returned once.
std::span<const Capture> TakeNew() noexcept;

inline constexpr std::size_t LARGE_MIN = 1024 * 1024;
inline constexpr std::size_t LARGE_FRAMES = 12;

/// The live blocks of LARGE_MIN bytes and more with one size and one call stack.
struct LargeBlocks {
    std::size_t size;
    unsigned count;
    unsigned short frame_count;
    void* frames[LARGE_FRAMES];
};

/// boot.cfg "large_blocks=1": keeps who allocated every live block of LARGE_MIN and more from here
/// on. Smaller allocations cost one compare, and every delete one load.
void TrackLarge(bool enabled) noexcept;

/// What is live now, most memory first.
std::vector<LargeBlocks> LiveLarge();

} // namespace Jadyx::AllocWatch
