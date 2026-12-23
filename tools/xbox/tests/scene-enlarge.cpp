// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build (Developer Command Prompt, from the repo root):
//   cl /std:c++20 /EHsc /Zc:preprocessor /utf-8 /W4 /Isrc tools\xbox\tests\scene-enlarge.cpp
//
// Checks which draws count as the game enlarging its own picture (d3d12_scene_enlarge_plan.h). The
// draws are those a trace of Breath of the Wild lists at the end of a frame.
#include <cstdio>
#include <cstdlib>

#include "video_core/renderer_d3d12/d3d12_scene_enlarge_plan.h"

namespace {
void Check(bool ok, const char* what, int line) {
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
        std::abort();
    }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

using namespace D3D12::SceneEnlarge;

/// Draw 1627: the picture at 1600x900 copied to the target the interface goes on.
Draw Picture() {
    return {.vertices = 3,
            .instances = 1,
            .source_width = 1600,
            .source_height = 900,
            .target_width = 1920,
            .target_height = 1080,
            .viewport_width = 1920.0f,
            .viewport_height = 1080.0f,
            .color = SourceColor::Unorm10,
            .blends = false,
            .tests = false,
            .plain_source = true};
}
} // namespace

int main() {
    CHECK(Enabled());
    SetEnabled(false);
    CHECK(!Enabled());
    SetEnabled(true);

    CHECK(Decide(Picture()) == Verdict::Enlarge);
    // As a strip or a pair of triangles, and from 720 lines.
    for (const u32 vertices : {4u, 6u}) {
        Draw draw = Picture();
        draw.vertices = vertices;
        CHECK(Decide(draw) == Verdict::Enlarge);
    }
    Draw from_720 = Picture();
    from_720.source_width = 1280;
    from_720.source_height = 720;
    from_720.color = SourceColor::Unorm8;
    CHECK(Decide(from_720) == Verdict::Enlarge);

    // Draw 1659: the finished frame copied to the display's image, at the same size.
    Draw copy = Picture();
    copy.source_width = 1920;
    copy.source_height = 1080;
    CHECK(Decide(copy) == Verdict::OtherDraw);
    // Draw 1626: tone mapping, 1600x900 to 1600x900.
    Draw tone = Picture();
    tone.target_width = 1600;
    tone.target_height = 900;
    tone.viewport_width = 1600.0f;
    tone.viewport_height = 900.0f;
    CHECK(Decide(tone) == Verdict::OtherDraw);
    // Draw 1645: a panel of the interface, stretched over the whole target.
    Draw panel = Picture();
    panel.vertices = 6;
    panel.source_width = 918;
    panel.source_height = 192;
    CHECK(Decide(panel) == Verdict::OtherDraw);
    // The minimap, a square drawn into a square.
    Draw map = Picture();
    map.source_width = 135;
    map.source_height = 135;
    map.target_width = 288;
    map.target_height = 288;
    map.viewport_width = 288.0f;
    map.viewport_height = 288.0f;
    CHECK(Decide(map) == Verdict::OtherDraw);
    // A step of the bloom: twice as large, but small.
    Draw bloom = Picture();
    bloom.source_width = 160;
    bloom.source_height = 90;
    bloom.target_width = 320;
    bloom.target_height = 180;
    bloom.viewport_width = 320.0f;
    bloom.viewport_height = 180.0f;
    CHECK(Decide(bloom) == Verdict::OtherDraw);
    // The blurred copy behind the menu, 640x360 to 1280x720: the picture is never that small.
    Draw menu = Picture();
    menu.source_width = 640;
    menu.source_height = 360;
    menu.target_width = 1280;
    menu.target_height = 720;
    menu.viewport_width = 1280.0f;
    menu.viewport_height = 720.0f;
    CHECK(Decide(menu) == Verdict::OtherDraw);
    // The lowest resolutions the game itself falls to, and 540 lines of a portable mode.
    for (const u32 height : {675u, 720u, 810u, 900u}) {
        Draw lowered = Picture();
        lowered.source_width = height * 16 / 9;
        lowered.source_height = height;
        CHECK(Decide(lowered) == Verdict::Enlarge);
    }
    Draw portable = menu;
    portable.source_width = 960;
    portable.source_height = 540;
    CHECK(Decide(portable) == Verdict::Enlarge);
    // Lighting spread over the picture: float colors, never mistaken for the picture.
    Draw lighting = Picture();
    lighting.source_width = 1280;
    lighting.source_height = 720;
    lighting.target_width = 1600;
    lighting.target_height = 900;
    lighting.viewport_width = 1600.0f;
    lighting.viewport_height = 900.0f;
    lighting.color = SourceColor::Unsupported;
    CHECK(Decide(lighting) == Verdict::NotSupported);

    // The world itself, and anything repeated.
    Draw mesh = Picture();
    mesh.vertices = 4242;
    CHECK(Decide(mesh) == Verdict::OtherDraw);
    Draw repeated = Picture();
    repeated.instances = 60;
    CHECK(Decide(repeated) == Verdict::OtherDraw);
    // The picture shown in a corner of the target.
    Draw corner = Picture();
    corner.viewport_width = 960.0f;
    corner.viewport_height = 540.0f;
    CHECK(Decide(corner) == Verdict::OtherDraw);
    // Stretched, not enlarged.
    Draw stretched = Picture();
    stretched.source_width = 1440;
    CHECK(Decide(stretched) == Verdict::OtherDraw);
    // Past what EASU does well.
    Draw small = Picture();
    small.source_width = 640;
    small.source_height = 360;
    CHECK(Decide(small) == Verdict::OtherDraw);

    // Right in shape, but not a plain copy.
    Draw blended = Picture();
    blended.blends = true;
    CHECK(Decide(blended) == Verdict::NotSupported);
    Draw tested = Picture();
    tested.tests = true;
    CHECK(Decide(tested) == Verdict::NotSupported);
    Draw file = Picture();
    file.plain_source = false; // a picture the game loaded, or an image with levels
    CHECK(Decide(file) == Verdict::NotSupported);

    CHECK(Decide(Draw{}) == Verdict::OtherDraw);
    std::puts("scene-enlarge: ok");
    return 0;
}
