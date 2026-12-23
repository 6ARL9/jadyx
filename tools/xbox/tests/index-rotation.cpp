// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Triangle lists and strips with their last vertex first, checked against a plain reading of the
// guest's rules. clang++ -std=c++20 -I src tools/xbox/tests/index-rotation.cpp && ./a.out

#include <array>
#include <cstdio>
#include <cstdlib>
#include <random>

#include "video_core/renderer_d3d12/d3d12_index_rotation.h"

#define CHECK(...)                                                                                 \
    do {                                                                                           \
        if (!(__VA_ARGS__)) {                                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                     \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

using Indices = std::vector<std::uint32_t>;
using Triangle = std::array<std::uint32_t, 3>;

namespace {

/// The guest's triangles, each in its winding, and the vertex its flat inputs come from.
std::vector<std::pair<Triangle, std::uint32_t>> Guest(const Indices& in, bool strip,
                                                      std::optional<std::uint32_t> cut) {
    std::vector<std::pair<Triangle, std::uint32_t>> out;
    Indices run;
    const auto flush = [&] {
        for (std::size_t i = 0; i + 3 <= run.size(); i += strip ? 1 : 3) {
            Triangle t{run[i], run[i + 1], run[i + 2]};
            const std::uint32_t last = t[2];
            if (strip && i % 2 != 0) std::swap(t[0], t[1]);
            out.push_back({t, last});
        }
        run.clear();
    };
    for (const std::uint32_t index : in) {
        if (cut && index == *cut) flush();
        else run.push_back(index);
    }
    flush();
    return out;
}

void Compare(const Indices& in, bool strip, std::optional<std::uint32_t> cut) {
    const auto wanted = Guest(in, strip, cut);
    Indices got = in;
    Indices scratch{7, 7, 7};
    if (strip) D3D12::StripToRotatedTriangles(got, cut, scratch);
    else D3D12::RotateTriangles(got, cut);
    CHECK(got.size() == wanted.size() * 3);
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        const auto& [t, last] = wanted[i];
        CHECK(got[i * 3] == last);
        // One of the three turns of the same triangle.
        bool same = false;
        for (int turn = 0; turn < 3; ++turn) {
            same |= got[i * 3] == t[turn] && got[i * 3 + 1] == t[(turn + 1) % 3] &&
                    got[i * 3 + 2] == t[(turn + 2) % 3];
        }
        CHECK(same);
    }
}

} // Anonymous namespace

int main() {
    Indices fan{0, 1, 2, 0, 2, 3};
    D3D12::RotateTriangles(fan);
    CHECK(fan == Indices{2, 0, 1, 3, 0, 2});
    Indices strip{4, 5, 6, 7}, scratch;
    D3D12::StripToRotatedTriangles(strip, std::nullopt, scratch);
    CHECK(strip == Indices{6, 4, 5, 7, 6, 5});
    std::mt19937 random{1};
    for (int round = 0; round < 20000; ++round) {
        Indices in(random() % 40);
        for (auto& index : in) index = random() % 12 == 0 ? 0xFFFF : random() % 50;
        Compare(in, round % 2 != 0, round % 3 != 0 ? std::optional<std::uint32_t>{0xFFFF}
                                                   : std::nullopt);
    }
    std::puts("PASS");
}
