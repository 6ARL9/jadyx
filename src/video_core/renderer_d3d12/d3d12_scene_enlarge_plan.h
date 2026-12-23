// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which guest draw is the game enlarging its own finished picture, so that FSR can do it instead
// of the game's bilinear filter (d3d12_scene_enlarge.h). Free of D3D12 so it can be tested on its
// own (tools/xbox/tests/scene-enlarge.cpp).

#include <atomic>
#include <cmath>

#include "common/common_types.h"

namespace D3D12::SceneEnlarge {

/// boot.cfg "scene_enlarge=1", the default: with FSR chosen, the pass in which a game enlarges
/// its picture itself reads an image FSR 1 already enlarged. Breath of the Wild draws its world at
/// 1600x900, copies it to 1920x1080 with a bilinear filter and draws its interface over that: on a
/// 1080p screen the present has nothing left to enlarge, so FSR never saw the small picture.
inline std::atomic<bool> enabled_setting{true};

[[nodiscard]] inline bool Enabled() noexcept {
    return enabled_setting.load(std::memory_order_relaxed);
}

inline void SetEnabled(bool enabled) noexcept {
    enabled_setting.store(enabled, std::memory_order_relaxed);
}

/// The color a texture holds, as far as the two passes care.
enum class SourceColor : u8 {
    Unsupported, ///< float, integer, depth or compressed
    Unorm8,      ///< 8 bits per channel, alpha included
    Unorm10,     ///< 10 bits per channel, 2 of alpha
};

/// The smallest target the pass is looked for in: below it a full-screen draw is a step of an
/// effect (bloom, reflections), not the picture.
inline constexpr u32 MIN_TARGET_HEIGHT = 720;
/// And the smallest picture a game draws, at its lowest dynamic resolution. Breath of the Wild also
/// enlarges a blurred 640x360 copy of it to 1280x720, behind its menu: a step of an effect, which
/// gains nothing from being sharpened, and which had the pass make its targets again at another
/// size each time the menu opened and closed.
inline constexpr u32 MIN_SOURCE_HEIGHT = 540;
/// EASU's range (ffx_fsr1.h: up to 4x the area), and what is worth a pass.
inline constexpr f32 MIN_SCALE = 1.02f;
inline constexpr f32 MAX_SCALE = 2.0f;

/// A guest draw with one texture and one color target.
struct Draw {
    u32 vertices{};
    u32 instances{};
    u32 source_width{};
    u32 source_height{};
    u32 target_width{};
    u32 target_height{};
    f32 viewport_width{};
    f32 viewport_height{};
    SourceColor color{};
    /// Guest register: the draw blends, or tests depth or stencil.
    bool blends{};
    bool tests{};
    /// The source has one level, one layer, one sample, and the GPU drew it.
    bool plain_source{};
};

enum class Verdict : u8 {
    Enlarge,
    OtherDraw,     ///< nothing like the pass
    NotSupported,  ///< it enlarges a whole picture, in a way this does not handle (worth a log line)
};

/// The number of vertices of a full-screen triangle, strip or pair of triangles: cheap enough to
/// ask of every draw.
[[nodiscard]] constexpr bool CoversWithFewVertices(u32 vertices, u32 instances) noexcept {
    return instances == 1 && (vertices == 3 || vertices == 4 || vertices == 6);
}

[[nodiscard]] inline Verdict Decide(const Draw& draw) noexcept {
    if (!CoversWithFewVertices(draw.vertices, draw.instances) || draw.source_width == 0 ||
        draw.source_height < MIN_SOURCE_HEIGHT || draw.target_height < MIN_TARGET_HEIGHT) {
        return Verdict::OtherDraw;
    }
    // The draw covers its whole target: a picture shown in a corner is not the game's frame.
    const f32 target_w = static_cast<f32>(draw.target_width);
    const f32 target_h = static_cast<f32>(draw.target_height);
    if (std::abs(draw.viewport_width - target_w) > 1.0f ||
        std::abs(draw.viewport_height - target_h) > 1.0f) {
        return Verdict::OtherDraw;
    }
    // Larger than its source by the same factor on both axes.
    const f32 scale_x = target_w / static_cast<f32>(draw.source_width);
    const f32 scale_y = target_h / static_cast<f32>(draw.source_height);
    if (!(scale_x >= MIN_SCALE && scale_x <= MAX_SCALE && scale_y >= MIN_SCALE &&
          scale_y <= MAX_SCALE) ||
        std::abs(scale_x - scale_y) > 0.02f * scale_x) {
        return Verdict::OtherDraw;
    }
    if (draw.color == SourceColor::Unsupported || draw.blends || draw.tests ||
        !draw.plain_source) {
        return Verdict::NotSupported;
    }
    return Verdict::Enlarge;
}

} // namespace D3D12::SceneEnlarge
