// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <locale>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/game_age.h"
#include "common/hex_util.h"
#include "common/swap.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_process_page_table.h"
#include "core/hle/kernel/svc_types.h"
#include "core/hle/service/hid/hid_server.h"
#include "core/hle/service/sm/sm.h"
#include "core/loader/run_speed.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "hid_core/resource_manager.h"
#include "hid_core/resources/npad/npad.h"

namespace Core::Memory {
namespace {
constexpr auto CHEAT_ENGINE_NS = std::chrono::nanoseconds{1000000000 / 12};
std::atomic<bool> cheat_restore{false};
std::atomic<bool> cheat_write_same{false};
std::atomic<u64> cheat_start_vsyncs{0};
} // Anonymous namespace

void SetCheatStart(u32 seconds) {
    cheat_start_vsyncs.store(u64{seconds} * 60, std::memory_order_relaxed);
}

void SetCheatWriteSame(bool enabled) {
    cheat_write_same.store(enabled, std::memory_order_relaxed);
}

void SetCheatRestore(bool enabled) {
    cheat_restore.store(enabled, std::memory_order_relaxed);
}

bool CheatRestore() {
    return cheat_restore.load(std::memory_order_relaxed);
}

void CheatWrites::BeforeWrite(VAddr address, const u8* current, const void* data, u64 size) {
    const auto* const written = static_cast<const u8*>(data);
    for (u64 i = 0; i < size; ++i) {
        const auto [it, inserted] = bytes.try_emplace(address + i, Byte{current[i], written[i]});
        if (!inserted) {
            it->second.written = written[i];
        } else if (bytes.size() > MAX_BYTES) {
            // Past the cap the write still happens; it just is not undone.
            bytes.erase(it);
            overflowed = true;
        }
    }
}

StandardVmCallbacks::StandardVmCallbacks(System& system_, const CheatProcessMetadata& metadata_,
                                         CheatWrites& writes_)
    : metadata{metadata_}, system{system_}, writes{writes_} {}

StandardVmCallbacks::~StandardVmCallbacks() = default;

Kernel::KProcess* StandardVmCallbacks::GetProcess() const {
    if (cached_process != nullptr && cached_process_id == metadata.process_id) {
        return cached_process;
    }

    auto process = system.Kernel().GetProcessByProcessId(metadata.process_id);
    cached_process = process.IsNull() ? nullptr : process.GetPointerUnsafe();
    cached_process_id = metadata.process_id;
    return cached_process;
}

void StandardVmCallbacks::MemoryReadUnsafe(VAddr address, void* data, u64 size) {
    auto* const process = this->GetProcess();

    // Return zero on invalid address
    if (process == nullptr || !IsAddressInRange(address) ||
        !process->GetMemory().IsValidVirtualAddress(address)) {
        std::memset(data, 0, size);
        return;
    }

    process->GetMemory().ReadBlock(address, data, size);
}

void StandardVmCallbacks::WriteRunSpeed(u32 percent) {
    // Of several cheats that ask for a speed the first one counts, or the code would change back and
    // forth at every tick.
    const u64 cheat = vm != nullptr ? vm->CurrentCheat() : 0;
    if (run_speed_cheat && *run_speed_cheat != cheat) {
        return;
    }
    const auto places = ::Loader::RunSpeed::Current::Get();
    if (!run_speed_cheat) {
        run_speed_cheat = cheat;
        LOG_INFO(CheatEngine, "Run speed: {} % {}", percent,
                 places ? "asked for" : "asked for, but this game's places are not known");
    }
    if (places) {
        for (const auto& [at, word] : ::Loader::RunSpeed::Words(*places, percent)) {
            MemoryWriteUnsafe(metadata.main_nso_extents.base + at, &word, sizeof(word));
        }
    }
}

void StandardVmCallbacks::MemoryWriteUnsafe(VAddr address, const void* data, u64 size) {
    if (address == metadata.main_nso_extents.base + ::Loader::RunSpeed::SWITCH && size == sizeof(u32)) {
        u32 percent;
        std::memcpy(&percent, data, sizeof(percent));
        WriteRunSpeed(percent);
        return;
    }
    auto* const process = this->GetProcess();

    // Skip invalid memory write address
    if (process == nullptr || !IsAddressInRange(address) ||
        !process->GetMemory().IsValidVirtualAddress(address)) {
        return;
    }

    if (size <= 8) {
        u8 current[8]{};
        const bool read = process->GetMemory().ReadBlock(address, current, size);
        const bool code = IsCodeAddress(address);
        if (read && CheatRestore() && !code && vm != nullptr) {
            values.Write(vm->CurrentCheat(), address, current, data, size,
                         IsMainData(address), player_list);
        }
        if (read && std::memcmp(current, data, size) == 0 &&
            !cheat_write_same.load(std::memory_order_relaxed)) {
            return;
        }
        if (CheatRestore() && code) {
            writes.BeforeWrite(address, current, data, size);
        }
    }
    if (process->GetMemory().WriteBlock(address, data, size)) {
        Core::InvalidateInstructionCacheRange(process, address, size);
    }
}

bool StandardVmCallbacks::IsCodeAddress(VAddr in) const {
    const auto inside = [in](const MemoryRegionExtents& extents) {
        return in >= extents.base && in < extents.base + extents.size;
    };
    // The code region holds the heap and alias regions on some layouts: those stay out.
    return (inside(metadata.main_nso_extents) || inside(metadata.aslr_extents)) &&
           !inside(metadata.heap_extents) && !inside(metadata.alias_extents) && !IsMainData(in);
}

bool StandardVmCallbacks::IsMainData(VAddr in) const {
    const auto& data = metadata.main_data_extents;
    return in >= data.base && in < data.base + data.size;
}

CheatWrites::Result StandardVmCallbacks::RestoreWrites() {
    auto* const process = this->GetProcess();
    if (process == nullptr) {
        return writes.Restore([](VAddr, u8* data, size_t size) { std::memset(data, 0, size); },
                              [](VAddr, const u8*, size_t) {});
    }
    return writes.Restore(
        [process](VAddr address, u8* data, size_t size) {
            process->GetMemory().ReadBlock(address, data, size);
        },
        [process](VAddr address, const u8* data, size_t size) {
            if (process->GetMemory().WriteBlock(address, data, size)) {
                Core::InvalidateInstructionCacheRange(process, address, size);
            }
        });
}

CheatValues::Result StandardVmCallbacks::TurnOffAllBut(const std::vector<CheatEntry>& next) {
    run_speed_cheat.reset();
    auto* const process = this->GetProcess();
    if (process == nullptr || values.Empty()) {
        return {};
    }
    std::vector<u64> on;
    for (const CheatEntry& cheat : next) {
        if (cheat.enabled) {
            on.push_back(DmntCheatVm::CheatId(cheat));
        }
    }
    auto& memory = process->GetMemory();
    return values.TurnOff(
        [&on](u64 cheat) { return std::ranges::find(on, cheat) != on.end(); },
        [&memory](VAddr address, u8* data, size_t size) {
            if (memory.IsValidVirtualAddress(address)) {
                memory.ReadBlock(address, data, size);
            }
        },
        [&memory](VAddr address, const u8* data, size_t size) {
            if (memory.IsValidVirtualAddress(address)) {
                memory.WriteBlock(address, data, size);
            }
        });
}

u64 StandardVmCallbacks::HidKeysDown() {
    const auto hid = system.ServiceManager().GetService<Service::HID::IHidServer>("hid");
    if (hid == nullptr) {
        LOG_WARNING(CheatEngine, "Attempted to read input state, but hid is not initialized!");
        return 0;
    }

    const auto applet_resource = hid->GetResourceManager();
    if (applet_resource == nullptr || applet_resource->GetNpad() == nullptr) {
        LOG_WARNING(CheatEngine,
                    "Attempted to read input state, but applet resource is not initialized!");
        return 0;
    }

    const auto press_state = applet_resource->GetNpad()->GetAndResetPressState();
    return static_cast<u64>(press_state & HID::NpadButton::All);
}

void StandardVmCallbacks::PauseProcess() {
    auto* const process = this->GetProcess();
    if (process != nullptr && !process->IsSuspended()) {
        process->SetActivity(system.Kernel(), Kernel::Svc::ProcessActivity::Paused);
    }
}

void StandardVmCallbacks::ResumeProcess() {
    auto* const process = this->GetProcess();
    if (process != nullptr && process->IsSuspended()) {
        process->SetActivity(system.Kernel(), Kernel::Svc::ProcessActivity::Runnable);
    }
}

void StandardVmCallbacks::DebugLog(u8 id, u64 value) {
    LOG_INFO(CheatEngine, "Cheat triggered DebugLog: ID '{:01X}' Value '{:016X}'", id, value);
}

void StandardVmCallbacks::CommandLog(std::string_view data) {
    LOG_DEBUG(CheatEngine, "[DmntCheatVm]: {}",
              data.back() == '\n' ? data.substr(0, data.size() - 1) : data);
}

bool StandardVmCallbacks::IsAddressInRange(VAddr in) const {
    if ((in < metadata.main_nso_extents.base ||
         in >= metadata.main_nso_extents.base + metadata.main_nso_extents.size) &&
        (in < metadata.heap_extents.base ||
         in >= metadata.heap_extents.base + metadata.heap_extents.size) &&
        (in < metadata.alias_extents.base ||
         in >= metadata.alias_extents.base + metadata.alias_extents.size) &&
        (in < metadata.aslr_extents.base ||
         in >= metadata.aslr_extents.base + metadata.aslr_extents.size)) {
        LOG_DEBUG(CheatEngine,
                  "Cheat attempting to access memory at invalid address={:016X}, if this "
                  "persists, "
                  "the cheat may be incorrect. However, this may be normal early in execution if "
                  "the game has not properly set up yet.",
                  in);
        return false; ///< Invalid addresses will hard crash
    }

    return true;
}

namespace {
std::unique_ptr<StandardVmCallbacks> MakeCallbacks(System& system, const CheatProcessMetadata& metadata,
                                                   CheatWrites& writes,
                                                   StandardVmCallbacks*& raw) {
    auto callbacks = std::make_unique<StandardVmCallbacks>(system, metadata, writes);
    raw = callbacks.get();
    return callbacks;
}
} // Anonymous namespace

CheatEngine::CheatEngine(System& system_, std::vector<CheatEntry> cheats_,
                         const std::array<u8, 0x20>& build_id_)
    : vm{MakeCallbacks(system_, metadata, writes, callbacks)},
      cheats(std::move(cheats_)), core_timing{system_.CoreTiming()}, system{system_} {
    metadata.main_nso_build_id = build_id_;
    callbacks->SetVm(vm);
}

CheatEngine::~CheatEngine() {
    if (event)
        core_timing.UnscheduleEvent(event);
    else
        LOG_ERROR(CheatEngine, "~CheatEngine before event was registered");
}

void CheatEngine::Initialize() {
    event = Core::Timing::CreateEvent(
        "CheatEngine::FrameCallback::" + Common::HexToString(metadata.main_nso_build_id),
        [this](s64 time, std::chrono::nanoseconds ns_late) -> std::optional<std::chrono::nanoseconds> {
            FrameCallback(ns_late);
            return std::nullopt;
        });
    core_timing.ScheduleLoopingEvent(CHEAT_ENGINE_NS, CHEAT_ENGINE_NS, event);

    metadata.process_id = system.ApplicationProcess()->GetProcessId();
    metadata.title_id = system.GetApplicationProcessProgramID();

    const auto& page_table = system.ApplicationProcess()->GetPageTable();
    metadata.heap_extents = {
        .base = GetInteger(page_table.GetHeapRegionStart()),
        .size = page_table.GetHeapRegionSize(),
    };
    metadata.aslr_extents = {
        .base = GetInteger(page_table.GetAliasCodeRegionStart()),
        .size = page_table.GetAliasCodeRegionSize(),
    };
    metadata.alias_extents = {
        .base = GetInteger(page_table.GetAliasRegionStart()),
        .size = page_table.GetAliasRegionSize(),
    };

    is_pending_reload.exchange(true);
}

void CheatEngine::SetMainMemoryParameters(VAddr main_region_begin, u64 main_region_size,
                                          u64 main_data_offset) {
    // The money of Bayonetta 3 is here, and a saved game loaded with the cheat on replaces it: a
    // value of the game's, as those in its heap, and not bytes of its code.
    metadata.main_data_extents = {
        .base = main_region_begin + main_data_offset,
        .size = main_region_size - (std::min)(main_region_size, main_data_offset),
    };
    metadata.main_nso_extents = {
        .base = main_region_begin,
        .size = main_region_size,
    };
}

void CheatEngine::Reload(std::vector<CheatEntry> reload_cheats) {
    {
        std::scoped_lock lock{cheats_mutex};
        cheats = std::move(reload_cheats);
    }
    player_changed_list.store(true);
    is_pending_reload.store(true);
}

void CheatEngine::FrameCallback(std::chrono::nanoseconds ns_late) {
    // Shutdown resumes core timing while it tears services down; the VM must not run then.
    if (system.IsShuttingDown()) {
        return;
    }
    if (Common::game_age_vsyncs.load(std::memory_order_relaxed) <
        cheat_start_vsyncs.load(std::memory_order_relaxed)) {
        return; // A list that changes meanwhile stays pending.
    }
    if (is_pending_reload.exchange(false)) {
        if (!writes.Empty()) {
            // The game's code gets its own bytes back before the new list runs; the cheats
            // still on write theirs again just below, in this same tick.
            const CheatWrites::Result result = callbacks->RestoreWrites();
            LOG_INFO(CheatEngine,
                     "Cheats changed: {} bytes of the game's code given back in {} places, {} "
                     "left as the game rewrote them{}",
                     result.restored, result.runs, result.changed,
                     result.overflowed ? "; some writes were past the limit and stay" : "");
        }
        callbacks->SetPlayerList(player_changed_list.load());
        std::scoped_lock lock{cheats_mutex};
        if (const CheatValues::Result result = callbacks->TurnOffAllBut(cheats);
            result.restored != 0 || result.left != 0) {
            LOG_INFO(CheatEngine,
                     "Cheats turned off: {} of the game's values given back, {} left as the game "
                     "has them now",
                     result.restored, result.left);
        }
        if (!vm.LoadProgram(cheats)) {
            LOG_ERROR(CheatEngine, "Enabled cheats need {} opcodes, more than the VM holds ({})",
                      EnabledOpcodeCount(cheats), DmntCheatVm::MaximumProgramOpcodeCount);
        }
        std::string names;
        for (const CheatEntry& cheat : cheats) {
            if (cheat.enabled && cheat.definition.num_opcodes != 0) {
                const auto& name = cheat.definition.readable_name;
                names += fmt::format("{}\"{}\"", names.empty() ? "" : ", ",
                                     std::string_view{name.data(), strnlen(name.data(), name.size())});
            }
        }
        LOG_INFO(CheatEngine, "Cheats running: {}", names.empty() ? "none" : names);
    }

    if (vm.GetProgramSize() == 0) {
        return;
    }

    vm.Execute(metadata);
    callbacks->EndTick();
}

} // namespace Core::Memory
