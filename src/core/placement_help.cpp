// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>

#include "common/logging.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/memory.h"
#include "core/placement_help.h"
#include "core/placement_help_task.h"

namespace Core::Placement {
namespace {
std::mutex configured_mutex;
std::vector<std::string> configured;

/// The main program of Breath of the Wild 1.6.0, the one Layout is of.
constexpr std::array<u8, 16> GAME_BUILD{0x8E, 0x99, 0x78, 0xD5, 0x0B, 0xDD, 0x20, 0xB4,
                                        0xC8, 0x39, 0x5A, 0x10, 0x6C, 0x27, 0xFF, 0xDE};
} // Anonymous namespace

void Configure(std::vector<std::string> prefixes) {
    const std::scoped_lock lock{configured_mutex};
    configured = std::move(prefixes);
}

Task::Task(System& system, u64 image, std::vector<std::string> prefixes)
    : core_timing{system.CoreTiming()} {
    GameMemory memory{
        .read =
            [&system](u64 address, void* out, std::size_t bytes) {
                auto& process_memory = system.ApplicationMemory();
                return process_memory.IsValidVirtualAddressRange(address, bytes) &&
                       process_memory.ReadBlockUnsafe(address, out, bytes);
            },
        .replace =
            [&system](u64 address, u32 value, u32 expected) {
                return system.ApplicationMemory().WriteExclusive32(address, value, expected);
            },
    };
    helper = std::make_unique<Helper>(
        std::move(memory), image, std::move(prefixes),
        [](const std::string& text) { LOG_INFO(Core, "Placement: {}", text); });
    event = Timing::CreateEvent(
        "PlacementHelp",
        [this, &system](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            // Shutdown resumes the timing while it takes the services down.
            if (!system.IsShuttingDown()) {
                helper->Tick();
            }
            return std::nullopt;
        });
    constexpr std::chrono::milliseconds period{Helper::TICK_MS};
    core_timing.ScheduleLoopingEvent(period, period, event);
}

Task::~Task() {
    core_timing.UnscheduleEvent(event);
}

std::unique_ptr<Task> Start(System& system, const std::array<u8, 0x20>& build_id, u64 image) {
    std::vector<std::string> prefixes;
    {
        const std::scoped_lock lock{configured_mutex};
        prefixes = configured;
    }
    if (prefixes.empty() || image == 0) {
        return nullptr;
    }
    if (!std::equal(GAME_BUILD.begin(), GAME_BUILD.end(), build_id.begin())) {
        LOG_WARNING(Core, "Placement: this is not the version of the game it knows; left off");
        return nullptr;
    }
    return std::make_unique<Task>(system, image, std::move(prefixes));
}

} // namespace Core::Placement
