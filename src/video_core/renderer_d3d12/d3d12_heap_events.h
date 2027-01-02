// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>

#include "common/common_types.h"

namespace D3D12 {

/// The last blocks of GPU memory made and given back, for the log line of a GPU that stands still:
/// in Bayonetta 3 it stops for 0.2 to 0.4 s with no work of ours that long under way.
class HeapEvents {
public:
    using Clock = std::chrono::steady_clock;

    void Note(bool made, u64 bytes, Clock::time_point now = Clock::now()) {
        std::scoped_lock lock{mutex};
        events[next++ % events.size()] = {now, bytes, made};
    }

    /// What happened in the seconds before now, in MiB.
    [[nodiscard]] std::string Recent(double seconds, Clock::time_point now = Clock::now()) {
        std::scoped_lock lock{mutex};
        u64 made = 0;
        u64 made_bytes = 0;
        u64 freed = 0;
        u64 freed_bytes = 0;
        double last = seconds;
        for (const Event& event : events) {
            const double ago = std::chrono::duration<double>(now - event.when).count();
            if (event.bytes == 0 || ago > seconds) {
                continue;
            }
            (event.made ? made : freed) += 1;
            (event.made ? made_bytes : freed_bytes) += event.bytes;
            last = ago < last ? ago : last;
        }
        return "blocks of GPU memory in the " + std::to_string(seconds).substr(0, 3) +
               " s before: " + std::to_string(made) + " made (" +
               std::to_string(made_bytes >> 20) + " MiB), " + std::to_string(freed) +
               " given back (" + std::to_string(freed_bytes >> 20) + " MiB)" +
               (made + freed != 0
                    ? ", the last " + std::to_string(static_cast<int>(last * 1000.0)) + " ms ago"
                    : std::string{});
    }

private:
    struct Event {
        Clock::time_point when{};
        u64 bytes{};
        bool made{};
    };
    std::mutex mutex;
    std::array<Event, 128> events{};
    std::size_t next{};
};

inline HeapEvents heap_events;

} // namespace D3D12
