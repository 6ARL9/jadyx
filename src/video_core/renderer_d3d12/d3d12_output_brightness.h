// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>

#include "common/common_types.h"

/// Output brightness (Settings > Graphics, and a game's own): the present blit raises the guest's
/// image to a power below 1 on its way to the screen. Black stays black and white stays white;
/// the dark tones a TV showed as black come up. In Bayonetta 3's own brightness screen the image
/// meant to be barely visible was drawn at levels 9-11 of 255 and the TV showed none of it; level
/// 2 brings 10 to 16, level 3 to 20.
namespace D3D12 {

inline constexpr u32 MAX_OUTPUT_BRIGHTNESS = 5;

/// The exponent for each level, 0 (none) to MAX_OUTPUT_BRIGHTNESS.
inline constexpr std::array<float, MAX_OUTPUT_BRIGHTNESS + 1> OUTPUT_BRIGHTNESS_EXPONENTS{
    1.0f, 0.92f, 0.85f, 0.78f, 0.71f, 0.65f};

inline std::atomic<u32> output_brightness{0};

inline void SetOutputBrightness(u32 level) {
    output_brightness.store(level > MAX_OUTPUT_BRIGHTNESS ? MAX_OUTPUT_BRIGHTNESS : level,
                            std::memory_order_relaxed);
}

[[nodiscard]] inline u32 OutputBrightness() {
    return output_brightness.load(std::memory_order_relaxed);
}

} // namespace D3D12
