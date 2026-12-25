// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Wall -Wextra -I src tools/xbox/tests/sound-stretch.cpp

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <vector>

#include "audio_core/sink/sound_stretch.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr u32 STRIDE = 480;
using Stretch = AudioCore::Sink::SoundStretch<2>;

struct Player {
    Stretch stretch;
    std::vector<float> planes = std::vector<float>(2 * STRIDE);
    std::function<float(u64)> game;
    u64 taken = 0;
    std::vector<float> heard;

    u32 Period(u32 frames, u32 longer) {
        const u32 added = stretch.Render(planes.data(), STRIDE, frames, longer, [&](u32 count) {
            CHECK(count != 0 && count <= STRIDE);
            std::fill(planes.begin(), planes.end(), -9.0F); // the output clears them too
            for (u32 i = 0; i < count; ++i, ++taken) {
                planes[i] = game(taken);
                planes[STRIDE + i] = -0.5F * game(taken);
            }
        });
        for (u32 i = 0; i < frames; ++i) {
            CHECK(std::abs(planes[STRIDE + i] + 0.5F * planes[i]) < 1e-5F);
            heard.push_back(planes[i]);
        }
        return added;
    }
};

double Pitch(const std::vector<float>& sound, size_t from, size_t to) {
    int crossings = 0;
    for (size_t i = from + 1; i < to; ++i) crossings += sound[i - 1] < 0 && sound[i] >= 0;
    return crossings * 48000.0 / static_cast<double>(to - from);
}

} // namespace

int main() {
    std::mt19937 random{7};
    {
        // Nothing asked: the very same samples, whatever the period, none kept back.
        Player player;
        player.game = [](u64 i) { return std::sin(0.031F * static_cast<float>(i % 100000)); };
        for (int k = 0; k < 400; ++k) {
            CHECK(player.Period(1 + random() % STRIDE, k % 3 ? 0 : Stretch::SHORTEST - 1) == 0);
            CHECK(player.stretch.Pending() == 0);
        }
        CHECK(player.heard.size() == player.taken);
        for (size_t i = 0; i < player.heard.size(); ++i) CHECK(player.heard[i] == player.game(i));
    }
    for (const double hertz : {70.0, 110.0, 185.0, 420.0, 1500.0}) {
        // A voice: its pitch and level stay, and no step is larger than the voice's own.
        Player player;
        const double w = 2 * 3.14159265358979 * hertz / 48000;
        player.game = [w](u64 i) {
            const double at = w * static_cast<double>(i);
            return static_cast<float>(0.5 * std::sin(at) + 0.2 * std::sin(2 * at + 1));
        };
        u64 added = 0;
        int repeats = 0;
        for (int k = 0; k < 500; ++k) {
            const u32 now = player.Period(STRIDE, k % 2 ? 960 : 0);
            CHECK(now == 0 || (now >= Stretch::SHORTEST && now <= Stretch::LONGEST));
            added += now;
            repeats += now != 0;
        }
        CHECK(player.heard.size() == 500 * STRIDE);
        CHECK(player.taken - player.stretch.Pending() + added == player.heard.size());
        const double slower = static_cast<double>(added) / static_cast<double>(player.heard.size());
        double own = 0, step = 0;
        for (size_t i = 1; i < 48000; ++i)
            own = std::max(own, std::abs(double(player.game(i)) - player.game(i - 1)));
        for (size_t i = 1; i < player.heard.size(); ++i)
            step = std::max(step, std::abs(double(player.heard[i]) - player.heard[i - 1]));
        const double pitch = Pitch(player.heard, 4800, player.heard.size());
        std::printf("%4.0f Hz: %d repeats, %2.0f %% longer, heard at %.1f Hz, largest step %.3f of "
                    "its own\n", hertz, repeats, slower * 100, pitch, step / own);
        CHECK(slower > 0.25 && std::abs(pitch / hertz - 1) < 0.02 && step < own * 1.15);
    }
    {
        // Noise and silence: any piece does, and nothing grows louder.
        Player player;
        std::vector<float> noise(48000 * 6);
        for (size_t i = 0; i < noise.size(); ++i)
            noise[i] = i / 24000 % 2 ? 0.0F : static_cast<float>(random() % 2001) / 1000.0F - 1.0F;
        player.game = [&](u64 i) { return noise[i % noise.size()]; };
        u64 added = 0;
        for (int k = 0; k < 400; ++k) added += player.Period(STRIDE, 100 + random() % 1200);
        CHECK(added > 400 * STRIDE / 4);
        for (const float value : player.heard) CHECK(std::abs(value) <= 1.0001F);
    }
    std::puts("PASS");
    return 0;
}
