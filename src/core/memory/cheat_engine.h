// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include "common/common_types.h"
#include "core/memory/cheat_text.h"
#include "core/memory/cheat_values.h"
#include "core/memory/dmnt_cheat_types.h"
#include "core/memory/dmnt_cheat_vm.h"

namespace Core {
class System;
}

namespace Kernel {
class KProcess;
}

namespace Core::Timing {
class CoreTiming;
struct EventType;
} // namespace Core::Timing

namespace Core::Memory {

/// boot.cfg "cheat_restore=1": what the cheats wrote into the game's code (its modules: the main
/// one and the others in the code region) goes back to the game's own bytes when the cheat list
/// changes, where the game has not changed them since. A cheat turned off stops writing but
/// leaves its last values in memory; a patched instruction or a setting the game reads (a frame
/// rate cap, a resolution) stays in effect until the game itself writes it. The cheats still on
/// write their bytes again in the same tick. What they wrote into the heap (health, money, the
/// weapon in hand) goes back when the cheat that wrote it is turned off (CheatValues).
void SetCheatRestore(bool enabled);

/// boot.cfg "cheat_write_same=1": write what the cheats ask for even where memory holds it already,
/// as the console does. The list runs 12 times a second and a patched instruction is the same every
/// time, but each write into the game's code stops every core and throws its translation away:
/// three cheats of Tears of the Kingdom made that 100-200 times a second, for good. By default only
/// the writes that change something are done.
void SetCheatWriteSame(bool enabled);

/// Seconds after the game's first frame the cheats begin to write (0: with the process, as the
/// console's own cheat manager does). A cheat follows pointers from the game's data, and while a
/// game sets itself up they lead anywhere: in Breath of the Wild one left on wrote its 999999 over
/// an object's table of functions 7 seconds in, and the game never drew a frame again.
void SetCheatStart(u32 seconds);
[[nodiscard]] bool CheatRestore();

/// The game's own bytes under what the cheats wrote. Timing thread only (the VM's).
class CheatWrites {
public:
    /// Bytes kept at most; later writes are not undone.
    static constexpr size_t MAX_BYTES = 64 * 1024;

    /// Before the VM writes size bytes at address: keeps the bytes there now the first time.
    void BeforeWrite(VAddr address, const u8* current, const void* data, u64 size);

    struct Result {
        u64 restored{}; ///< bytes given back to the game
        u64 changed{};  ///< bytes the game wrote since: left as they are
        u64 runs{};     ///< places (contiguous runs) restored
        bool overflowed{};
    };
    /// Writes the game's bytes back where memory still holds what the cheats wrote, through
    /// write(address, data, size); read(address, data, size) reads memory. Forgets them all.
    template <typename Read, typename Write>
    Result Restore(Read&& read, Write&& write);

    [[nodiscard]] bool Empty() const noexcept {
        return bytes.empty();
    }

private:
    struct Byte {
        u8 original;
        u8 written;
    };
    std::map<VAddr, Byte> bytes;
    bool overflowed{};
};

template <typename Read, typename Write>
CheatWrites::Result CheatWrites::Restore(Read&& read, Write&& write) {
    Result result{.overflowed = overflowed};
    auto it = bytes.begin();
    while (it != bytes.end()) {
        // One run of consecutive addresses at a time: read once, write once.
        const VAddr start = it->first;
        std::vector<Byte> run;
        for (VAddr next = start; it != bytes.end() && it->first == next; ++it, ++next) {
            run.push_back(it->second);
        }
        std::vector<u8> now(run.size());
        read(start, now.data(), now.size());
        std::vector<u8> back = now;
        bool any = false;
        for (size_t i = 0; i < run.size(); ++i) {
            if (now[i] == run[i].written) {
                back[i] = run[i].original;
                any |= back[i] != now[i];
                ++result.restored;
            } else {
                ++result.changed;
            }
        }
        if (any) {
            write(start, back.data(), back.size());
            ++result.runs;
        }
    }
    bytes.clear();
    overflowed = false;
    return result;
}

class StandardVmCallbacks : public DmntCheatVm::Callbacks {
public:
    StandardVmCallbacks(System& system_, const CheatProcessMetadata& metadata_,
                        CheatWrites& writes_);
    ~StandardVmCallbacks() override;

    void MemoryReadUnsafe(VAddr address, void* data, u64 size) override;
    void MemoryWriteUnsafe(VAddr address, const void* data, u64 size) override;
    u64 HidKeysDown() override;
    void PauseProcess() override;
    void ResumeProcess() override;
    void DebugLog(u8 id, u64 value) override;
    void CommandLog(std::string_view data) override;

    /// Gives the game's code back its own bytes (cheat_restore); see CheatWrites::Restore.
    CheatWrites::Result RestoreWrites();
    /// The list the VM runs next: what the cheats not in it wrote into the heap goes back.
    CheatValues::Result TurnOffAllBut(const std::vector<CheatEntry>& next);

    /// The list that runs from now on is one the player made in the running game.
    void SetPlayerList(bool from_player) {
        player_list = from_player;
    }

    /// The VM whose callbacks these are: it knows which cheat is writing.
    void SetVm(const DmntCheatVm& vm_) {
        vm = &vm_;
    }
    void EndTick() {
        values.EndTick();
    }

private:
    /// What a cheat that writes to Loader::RunSpeed::SWITCH does.
    void WriteRunSpeed(u32 percent);
    bool IsAddressInRange(VAddr address) const;
    /// The game's code: its main module and the code region the others are in.
    bool IsCodeAddress(VAddr address) const;
    bool IsMainData(VAddr address) const;

    Kernel::KProcess* GetProcess() const;

    const CheatProcessMetadata& metadata;
    Core::System& system;
    CheatWrites& writes;
    CheatValues values;
    const DmntCheatVm* vm{};
    bool player_list{}; ///< the list running is one the player made, not the one of the boot
    std::optional<u64> run_speed_cheat; ///< the one whose speed counts, until the list changes
    mutable Kernel::KProcess* cached_process{};
    mutable u64 cached_process_id{};
};

// Class that encapsulates a CheatList and manages its interaction with memory and CoreTiming
class CheatEngine final {
public:
    CheatEngine(System& system_, std::vector<CheatEntry> cheats_,
                const std::array<u8, 0x20>& build_id_);
    ~CheatEngine();

    void Initialize();
    /// main_data_offset: where the program's data begins, after its code and constants.
    void SetMainMemoryParameters(VAddr main_region_begin, u64 main_region_size,
                                 u64 main_data_offset);

    /// Replaces the cheat list; the VM loads it on its next tick. Safe from any thread.
    void Reload(std::vector<CheatEntry> reload_cheats);

private:
    void FrameCallback(std::chrono::nanoseconds ns_late);

    CheatWrites writes; ///< Before vm: its callbacks keep a reference.
    StandardVmCallbacks* callbacks{};
    DmntCheatVm vm;
    CheatProcessMetadata metadata;

    std::mutex cheats_mutex; ///< Guards `cheats` between Reload and the timing thread.
    std::vector<CheatEntry> cheats;
    std::atomic_bool is_pending_reload{false};
    std::atomic_bool player_changed_list{false}; ///< in the running game, so past its start

    std::shared_ptr<Core::Timing::EventType> event;
    Core::Timing::CoreTiming& core_timing;
    Core::System& system;
};

} // namespace Core::Memory
