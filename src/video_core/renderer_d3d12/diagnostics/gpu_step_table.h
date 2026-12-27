// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Diagnostics (boot.cfg "gpu_steps="): what one frame of a game costs the GPU, step by step. A step
// is a run of the same kind of work: draws to the same images with the same pixel shader, copies,
// clears, barriers... The time of each is that between the timestamp written before it and the one
// before the next. Free of Direct3D so it can be tested on its own
// (tools/xbox/tests/gpu-step-table.cpp).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace D3D12::GpuSteps {

enum class Kind : u8 { Draw, Compute, Clear, Copy, Resolve, Barrier, Between };
constexpr std::size_t NUM_KINDS = 7;
constexpr std::array<const char*, NUM_KINDS> KIND_NAMES{
    "draws", "compute", "clears", "copies", "resolves", "barriers", "between lists"};

/// Where a step writes. Formats are DXGI's numbers.
struct Pass {
    u32 width{};
    u32 height{};
    u32 num_colors{};
    std::array<u32, 8> colors{};
    u32 depth{};
    u32 samples{1};
    u64 image{}; ///< the guest address of the first color image, or of the depth one
    bool operator==(const Pass&) const = default;
};

struct Step {
    Kind kind{};
    Pass pass{};
    u64 shader{}; ///< pixel or compute shader
    u32 work{1};  ///< calls in it

    [[nodiscard]] bool Continues(const Step& next) const {
        return kind == next.kind && shader == next.shader && pass == next.pass;
    }
};

/// The lines of the log for a frame. `times`: microseconds, one before each step and one after the
/// last of them.
[[nodiscard]] inline std::vector<std::string> Describe(std::span<const Step> steps,
                                                       std::span<const double> times,
                                                       std::size_t most = 24) {
    if (steps.empty() || times.size() != steps.size() + 1) {
        return {};
    }
    const auto text = [](const char* format, auto... values) {
        char line[256];
        std::snprintf(line, sizeof(line), format, values...);
        return std::string{line};
    };
    const auto name = [&](const Step& step) {
        std::string out = step.kind == Kind::Draw ? "" : std::string{KIND_NAMES[std::size_t(step.kind)]} + " ";
        if (step.pass.width != 0) {
            out += text("%ux%u ", step.pass.width, step.pass.height);
        }
        for (u32 i = 0; i < step.pass.num_colors && i < step.pass.colors.size(); ++i) {
            out += text(i == 0 ? "f%u" : "+%u", step.pass.colors[i]);
        }
        if (step.pass.depth != 0) {
            out += text("/d%u", step.pass.depth);
        }
        if (step.pass.samples > 1) {
            out += text(" x%u", step.pass.samples);
        }
        if (step.pass.image != 0) {
            out += text(" @%llx", static_cast<unsigned long long>(step.pass.image));
        }
        return out;
    };

    struct Sum {
        const Step* step;
        double time{};
        double barriers{}; ///< of those right before it
        u64 work{};
        u64 runs{};
    };
    std::array<Sum, NUM_KINDS> kinds{};
    std::vector<Sum> passes;
    std::vector<Sum> shaders;
    std::vector<std::pair<std::size_t, double>> order; ///< pass, time with its barriers
    double waited = 0.0;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const Step& step = steps[i];
        const double time = (std::max)(times[i + 1] - times[i], 0.0);
        Sum& kind = kinds[std::size_t(step.kind)];
        kind.time += time;
        kind.work += step.work;
        ++kind.runs;
        if (step.kind == Kind::Barrier || step.kind == Kind::Between) {
            waited += time;
            continue;
        }
        const auto add = [&](std::vector<Sum>& sums, auto&& same) {
            auto sum = std::find_if(sums.begin(), sums.end(), same);
            if (sum == sums.end()) {
                sum = sums.insert(sums.end(), Sum{.step = &step});
            }
            sum->time += time;
            sum->barriers += waited;
            sum->work += step.work;
            ++sum->runs;
            return static_cast<std::size_t>(sum - sums.begin());
        };
        const std::size_t pass = add(passes, [&](const Sum& sum) {
            return sum.step->kind == step.kind && sum.step->pass == step.pass;
        });
        if (step.shader != 0) {
            add(shaders, [&](const Sum& sum) {
                return sum.step->shader == step.shader && sum.step->pass == step.pass;
            });
        }
        if (!order.empty() && order.back().first == pass) {
            order.back().second += time + waited;
        } else {
            order.emplace_back(pass, time + waited);
        }
        waited = 0.0;
    }

    std::vector<std::string> lines;
    std::string line = text("%.2f ms in %zu steps:", (times.back() - times.front()) / 1000.0, steps.size());
    for (std::size_t kind = 0; kind < NUM_KINDS; ++kind) {
        if (kinds[kind].runs != 0) {
            line += text(" %s %.2f ms (%llu in %llu),", KIND_NAMES[kind], kinds[kind].time / 1000.0,
                         static_cast<unsigned long long>(kinds[kind].work),
                         static_cast<unsigned long long>(kinds[kind].runs));
        }
    }
    line.pop_back();
    lines.push_back(std::move(line));

    const auto cost = [](const Sum& sum) { return sum.time + sum.barriers; };
    std::vector<std::size_t> ranked(passes.size());
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        ranked[i] = i;
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [&](std::size_t a, std::size_t b) { return cost(passes[a]) > cost(passes[b]); });
    std::vector<std::size_t> number(passes.size());
    line = "passes:";
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        const Sum& sum = passes[ranked[i]];
        number[ranked[i]] = i + 1;
        if (i < most) {
            line += text("%s P%zu %.2f ms (%.2f more before it) %llu in %llu ", i == 0 ? "" : " |", i + 1,
                         sum.time / 1000.0, sum.barriers / 1000.0,
                         static_cast<unsigned long long>(sum.work),
                         static_cast<unsigned long long>(sum.runs));
            line += name(*sum.step);
        }
    }
    lines.push_back(std::move(line));

    std::stable_sort(shaders.begin(), shaders.end(),
                     [&](const Sum& a, const Sum& b) { return cost(a) > cost(b); });
    line = "shaders:";
    for (std::size_t i = 0; i < shaders.size() && i < most; ++i) {
        const Sum& sum = shaders[i];
        line += text("%s %016llx %.2f ms (%.2f more before it) %llu calls ", i == 0 ? "" : " |",
                     static_cast<unsigned long long>(sum.step->shader), sum.time / 1000.0,
                     sum.barriers / 1000.0, static_cast<unsigned long long>(sum.work));
        line += name(*sum.step);
    }
    lines.push_back(std::move(line));

    constexpr double WORTH_NAMING = 100.0; // microseconds
    line = "in order:";
    double rest = 0.0;
    for (const auto& [pass, time] : order) {
        if (time < WORTH_NAMING) {
            rest += time;
        } else {
            line += text(" P%zu %.2f", number[pass], time / 1000.0);
        }
    }
    line += text(", the shorter ones %.2f", rest / 1000.0);
    lines.push_back(std::move(line));
    return lines;
}

} // namespace D3D12::GpuSteps
