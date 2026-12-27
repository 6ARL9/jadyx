// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What the log says of a frame timed step by step on the GPU.
// clang++ -std=c++20 -I src tools/xbox/tests/gpu-step-table.cpp && ./a.out

#include <cstdio>
#include <cstdlib>

#include "video_core/renderer_d3d12/diagnostics/gpu_step_table.h"

#define CHECK(...)                                                                                 \
    do {                                                                                           \
        if (!(__VA_ARGS__)) {                                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                     \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

int main() {
    using namespace D3D12::GpuSteps;
    const Pass scene{.width = 1440, .height = 816, .num_colors = 2, .colors = {26, 28}, .depth = 45, .image = 0x1000};
    const Pass shadow{.width = 2048, .height = 2048, .depth = 45, .image = 0x2000};
    CHECK((Step{.pass = scene, .shader = 1}.Continues({.pass = scene, .shader = 1, .work = 7})));
    CHECK(!(Step{.pass = scene, .shader = 1}.Continues({.pass = scene, .shader = 2})));
    CHECK(!(Step{.pass = scene, .shader = 1}.Continues({.pass = shadow, .shader = 1})));
    CHECK(!(Step{.kind = Kind::Clear, .pass = scene}.Continues({.kind = Kind::Draw, .pass = scene})));

    const std::vector<Step> steps{
        {.kind = Kind::Clear, .pass = shadow},
        {.pass = shadow, .shader = 0xA, .work = 100},
        {.kind = Kind::Barrier, .work = 3},
        {.pass = scene, .shader = 0xB, .work = 40},
        {.pass = scene, .shader = 0xC, .work = 2},
        {.kind = Kind::Between},
        {.kind = Kind::Barrier},
        {.pass = scene, .shader = 0xB, .work = 5},
        {.kind = Kind::Compute, .shader = 0xD},
        {.kind = Kind::Copy, .pass = {.width = 64, .height = 64, .num_colors = 1, .colors = {87}}},
    };
    // Clear 50, shadow 1000, barrier 500, scene 4000 + 2000, wait 300 + 200, scene 1000, compute
    // 950, copy 50.
    const std::vector<double> times{0, 50, 1050, 1550, 5550, 7550, 7850, 8050, 9050, 10000, 10050};
    const auto lines = Describe(steps, times);
    for (const auto& line : lines) std::puts(line.c_str());
    CHECK(lines.size() == 4);
    CHECK(lines[0] == "10.05 ms in 10 steps: draws 8.00 ms (147 in 4), compute 0.95 ms (1 in 1), "
                      "clears 0.05 ms (1 in 1), copies 0.05 ms (1 in 1), barriers 0.70 ms (4 in 2), "
                      "between lists 0.30 ms (1 in 1)");
    CHECK(lines[1].starts_with("passes: P1 7.00 ms (1.00 more before it) 47 in 3 1440x816 f26+28/d45 @1000 | "
                               "P2 1.00 ms (0.00 more before it) 100 in 1 2048x2048 /d45 @2000 | P3 0.95 ms"));
    CHECK(lines[2].starts_with("shaders: 000000000000000b 5.00 ms (1.00 more before it) 45 calls 1440x816"));
    CHECK(lines[3] == "in order: P2 1.00 P1 8.00 P3 0.95, the shorter ones 0.10");

    CHECK(Describe({}, {}).empty());
    CHECK(Describe(steps, std::span{times}.first(4)).empty());
    // A timestamp that goes back (a clock the GPU reset) counts as nothing.
    const std::vector<Step> one{{.pass = scene, .shader = 1}};
    const std::vector<double> back{100, 40};
    CHECK(Describe(one, back)[1].starts_with("passes: P1 0.00 ms"));
    CHECK(Describe(steps, times, 1)[1].find('|') == std::string::npos);
    std::puts("PASS");
}
