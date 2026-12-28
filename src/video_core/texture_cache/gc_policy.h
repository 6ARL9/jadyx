// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include "common/common_types.h"
namespace VideoCommon {
/// Optional backend policy. A time budget stops starting more work; one download may exceed it.
struct TextureGcPolicy {
    bool high_priority{};
    bool aggressive{};
    u64 min_age{};
    std::size_t iterations{};
    u64 time_budget_us{}; // zero = emergency/unbounded; preserves allocation recovery
    std::size_t max_downloads{};
    /// Whether an image the GC visits and keeps uses up an iteration while nothing hurries. The
    /// oldest images are often render targets, always kept then: with 4 iterations a frame the
    /// walk saw the same 4 for a session of 2 h 48 min and evicted none of the textures behind.
    bool count_kept{true};
    /// An aggressive pass that still keeps what came back soon after an eviction (gc_keep_until).
    bool keep_reloads{};
    /// Images the GPU wrote that nobody used for so many frames are saved to the guest's memory and
    /// dropped, as many as fit in time_budget_us (gc_saves.h). 0: only through max_downloads.
    u64 save_age{};
};
}
