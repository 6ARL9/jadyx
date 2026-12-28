// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
namespace Timing {
class CoreTiming;
struct EventType;
} // namespace Timing
} // namespace Core

namespace Core::Placement {

class Helper;
class WakeDistance;
struct WakeRule;

/// boot.cfg "placement_help=Animal_,..." and "wake_distance=Enemy_:150,...", before the game starts;
/// none leaves the game alone.
void Configure(std::vector<std::string> prefixes, std::vector<WakeRule> wake);

/// Runs a Helper (placement_help.h) and a WakeDistance (wake_distance.h) in the timing thread while
/// the game does.
class Task {
public:
    Task(System& system, u64 image, std::vector<std::string> prefixes, std::vector<WakeRule> wake);
    ~Task();
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

private:
    Timing::CoreTiming& core_timing;
    std::unique_ptr<Helper> helper;     ///< null without its option
    std::unique_ptr<WakeDistance> wake; ///< null without its option
    std::shared_ptr<Timing::EventType> event;
};

/// For the program that just loaded; null unless configured and of the version it knows.
[[nodiscard]] std::unique_ptr<Task> Start(System& system, const std::array<u8, 0x20>& build_id,
                                          u64 image);

} // namespace Core::Placement
