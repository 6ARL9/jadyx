// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

#include "common/common_types.h"

/// Makes the sound last longer without changing its pitch, for the output to wait for a late picture
/// (Common::FrameLag): a piece of 5 to 20 ms of what was just played is played again, the one that
/// goes on most like the sound does, and faded into over 5 ms. A voice repeats a few of its
/// vibrations. Until then every sample goes through untouched.
namespace AudioCore::Sink {

template <std::size_t Channels>
class SoundStretch {
public:
    static constexpr u32 FADE = 240;          ///< 5 ms at 48 kHz
    static constexpr u32 SHORTEST = 240;      ///< The least a repeat adds,
    static constexpr u32 LONGEST = 960;       ///< and the most: 50 Hz still fits once.
    static constexpr u32 PAST = LONGEST;      ///< Samples kept behind the position.

    /// Fills `planes` (Channels planes, `stride` samples apart) with `frames` samples, repeating up
    /// to `longer` more if that is at least SHORTEST. `fetch(n)` puts the game's next n samples, at
    /// most `stride`, at the start of each plane. Returns how many samples were added.
    template <class Fetch>
    u32 Render(float* planes, u32 stride, u32 frames, u32 longer, Fetch&& fetch) {
        const auto need = [&](u32 samples) {
            while (end - position < samples) {
                const u32 count = std::min(samples - (end - position), stride);
                fetch(count);
                for (std::size_t channel = 0; channel < Channels; ++channel) {
                    auto& line = lines[channel];
                    line.resize(end);
                    line.insert(line.end(), planes + channel * stride,
                                planes + channel * stride + count);
                }
                end += count;
            }
        };
        u32 added = 0;
        if (longer >= SHORTEST && frames >= FADE && position >= PAST) {
            need(FADE);
            added = BestRepeat(std::min(longer, LONGEST));
        }
        if (added != 0) {
            for (std::size_t channel = 0; channel < Channels; ++channel) {
                const float* const on = lines[channel].data() + position;
                for (u32 i = 0; i < FADE; ++i) {
                    const float in = static_cast<float>(i + 1) / static_cast<float>(FADE + 1);
                    faded[channel][i] = on[i] + (on[static_cast<s64>(i) - added] - on[i]) * in;
                }
            }
            position = position + FADE - added;
        }
        const u32 start = added != 0 ? FADE : 0;
        need(frames - start);
        for (std::size_t channel = 0; channel < Channels; ++channel) {
            float* const out = planes + channel * stride;
            if (start != 0) std::copy_n(faded[channel].data(), start, out);
            std::copy_n(lines[channel].data() + position, frames - start, out + start);
        }
        position += frames - start;
        if (position > PAST) {
            const u32 drop = position - PAST;
            for (auto& line : lines) {
                line.erase(line.begin(), line.begin() + drop);
            }
            position -= drop;
            end -= drop;
        }
        return added;
    }

    /// Samples taken from the game and not played yet.
    [[nodiscard]] u32 Pending() const {
        return end - position;
    }

    void Reset() {
        for (auto& line : lines) line.clear();
        position = end = 0;
    }

private:
    /// How far back the sound that is to come sounds most like it has already: normalized
    /// correlation of the next FADE samples with those `back` earlier.
    [[nodiscard]] u32 BestRepeat(u32 most) {
        const u32 first = position - LONGEST;
        const u32 count = LONGEST + FADE;
        mono.resize(count);
        for (u32 i = 0; i < count; ++i) {
            float sum = 0.0F;
            for (const auto& line : lines) sum += line[first + i];
            mono[i] = sum;
        }
        const float* const next = mono.data() + LONGEST;
        float energy = 0.0F;
        for (u32 i = 0; i < FADE; i += 2) energy += next[i] * next[i];
        constexpr float SILENT = 1.0e-6F * FADE / 2;
        if (energy < SILENT) return most;
        const auto alike = [&](u32 back) {
            const float* const before = next - back;
            float same = 0.0F;
            float own = 0.0F;
            for (u32 i = 0; i < FADE; i += 2) {
                same += next[i] * before[i];
                own += before[i] * before[i];
            }
            // A little for the longer one: fewer repeats for the same wait.
            return same / std::sqrt(energy * own + SILENT * SILENT) +
                   0.05F * static_cast<float>(back) / static_cast<float>(LONGEST);
        };
        u32 best = most;
        float best_score = alike(most);
        for (u32 back = SHORTEST; back <= most; back += 4) {
            if (const float score = alike(back); score > best_score) {
                best_score = score;
                best = back;
            }
        }
        const u32 low = best > SHORTEST + 3 ? best - 3 : SHORTEST;
        const u32 high = std::min(best + 3, most);
        for (u32 back = low; back <= high; ++back) {
            if (const float score = alike(back); score > best_score) {
                best_score = score;
                best = back;
            }
        }
        return best;
    }

    std::array<std::vector<float>, Channels> lines; ///< The game's sound around the position.
    std::array<std::array<float, FADE>, Channels> faded{};
    std::vector<float> mono;
    u32 position{}; ///< In lines: the next sample to play.
    u32 end{};      ///< In lines: past the last sample taken from the game.
};

} // namespace AudioCore::Sink
