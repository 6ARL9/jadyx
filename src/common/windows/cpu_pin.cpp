// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <charconv>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "common/host_stalls.h"
#include "common/windows/cpu_pin.h"

namespace Common::Windows {

namespace {

struct Core {
    BYTE index{};
    /// CPU set ids in logical processor order: the first is the core's primary thread.
    std::vector<ULONG> sets;
};

struct Plan {
    std::vector<Core> cores;
    /// The second logical processor of every core that has one.
    std::vector<ULONG> siblings;
};

struct MapPlace {
    int core{};
    int logical{-1}; ///< -1: every logical processor of the core.
};

struct MapEntry {
    std::string name;
    std::vector<MapPlace> places; ///< "core.logical+core.logical": the thread may run on any.
};

struct NamedThread {
    std::string name;
    std::string where; ///< The CPU sets it was placed on, or "any".
    DWORD id{};
    HANDLE handle{};
    std::uint64_t last_ns{};
    std::uint64_t last_kernel_ns{};
};

std::atomic<CpuPin> g_pin{CpuPin::Off};
std::mutex g_placed_mutex;
std::string g_placed;
std::vector<MapEntry> g_map; ///< Under g_placed_mutex.
std::mutex g_named_mutex;
std::vector<NamedThread> g_named; ///< Under g_named_mutex; handles stay open for the app's life.
bool g_named_sampled{};          ///< Under g_named_mutex.
bool g_default_applied{};        ///< Under g_placed_mutex: SetProcessDefaultCpuSets holds a set.

std::uint64_t ThreadCpuNs(HANDLE thread, std::uint64_t* kernel_ns = nullptr) {
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
        return 0;
    }
    const auto ticks = [](const FILETIME& time) {
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    if (kernel_ns != nullptr) {
        *kernel_ns = ticks(kernel) * 100;
    }
    return (ticks(kernel) + ticks(user)) * 100;
}

/// Keeps a handle to the calling thread so NamedThreadCpuReport can read its CPU time.
/// A thread named again keeps its entry with the new name.
void RegisterNamedThread(const char* name, std::string where) {
    const DWORD id = GetCurrentThreadId();
    {
        std::scoped_lock lk{g_named_mutex};
        for (NamedThread& thread : g_named) {
            // An exited thread's id can come back on a new thread.
            if (thread.id == id && WaitForSingleObject(thread.handle, 0) == WAIT_TIMEOUT) {
                thread.name = name;
                thread.where = std::move(where);
                return;
            }
        }
    }
    HANDLE handle{};
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                         THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION | SYNCHRONIZE,
                         FALSE, 0)) {
        return;
    }
    std::scoped_lock lk{g_named_mutex};
    std::uint64_t kernel_ns = 0;
    const std::uint64_t cpu_ns = ThreadCpuNs(handle, &kernel_ns);
    g_named.push_back({name, std::move(where), id, handle, cpu_ns, kernel_ns});
}

bool ParseIndex(std::string_view text, int& value) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value >= 0 &&
           value < 64;
}

/// The physical cores of the logical processors allocated to this process (all of them when the
/// system allocated none in particular), ordered by core.
Plan BuildPlan() {
    Plan plan;
    ULONG length{};
    GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
    std::vector<std::byte> buffer(length);
    if (length == 0 ||
        !GetSystemCpuSetInformation(reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data()),
                                    length, &length, GetCurrentProcess(), 0)) {
        return plan;
    }
    struct Set {
        ULONG id;
        BYTE core;
        BYTE logical;
        bool ours;
    };
    std::vector<Set> sets;
    for (ULONG offset = 0; offset < length;) {
        const auto& info =
            *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
        offset += info.Size;
        if (info.Type != CpuSetInformation) {
            continue;
        }
        sets.push_back({info.CpuSet.Id, info.CpuSet.CoreIndex,
                        info.CpuSet.LogicalProcessorIndex,
                        info.CpuSet.AllocatedToTargetProcess != 0});
    }
    if (std::any_of(sets.begin(), sets.end(), [](const Set& set) { return set.ours; })) {
        std::erase_if(sets, [](const Set& set) { return !set.ours; });
    }
    std::sort(sets.begin(), sets.end(), [](const Set& a, const Set& b) {
        return a.core != b.core ? a.core < b.core : a.logical < b.logical;
    });
    for (const Set& set : sets) {
        if (plan.cores.empty() || plan.cores.back().index != set.core) {
            plan.cores.push_back({set.core, {}});
        }
        plan.cores.back().sets.push_back(set.id);
    }
    for (const Core& core : plan.cores) {
        if (core.sets.size() > 1) {
            plan.siblings.push_back(core.sets[1]);
        }
    }
    return plan;
}

const Plan& GetPlan() {
    static const Plan plan = BuildPlan();
    return plan;
}

/// The guest core a thread name stands for, or -1.
int GuestCore(const char* name) {
    constexpr const char prefix[] = "CPUCore_";
    if (std::strncmp(name, prefix, sizeof(prefix) - 1) == 0) {
        return std::atoi(name + sizeof(prefix) - 1);
    }
    return std::strcmp(name, "CPUThread") == 0 ? 0 : -1;
}

std::string ListSets(const std::vector<ULONG>& sets) {
    std::string list;
    for (const ULONG id : sets) {
        list += (list.empty() ? "" : "+") + std::to_string(id);
    }
    return list;
}

/// The CPU sets of a map entry's places. Places the app does not have are left out; none left
/// leaves the thread floating.
std::vector<ULONG> PlaceSets(const Plan& plan, const std::vector<MapPlace>& places) {
    std::vector<ULONG> sets;
    const auto add = [&sets](ULONG id) {
        if (std::find(sets.begin(), sets.end(), id) == sets.end()) {
            sets.push_back(id);
        }
    };
    for (const MapPlace& place : places) {
        if (static_cast<std::size_t>(place.core) >= plan.cores.size()) {
            continue;
        }
        const Core& core = plan.cores[static_cast<std::size_t>(place.core)];
        if (place.logical < 0) {
            for (const ULONG id : core.sets) {
                add(id);
            }
        } else if (static_cast<std::size_t>(place.logical) < core.sets.size()) {
            add(core.sets[static_cast<std::size_t>(place.logical)]);
        }
    }
    return sets;
}

/// The CPU sets the map gives a thread name: the longest matching name wins. The "*" entry is
/// not a name: it places every thread without a place of its own (DefaultSets).
std::vector<ULONG> MapSets(const Plan& plan, const char* name) {
    const MapEntry* best{};
    const std::string_view thread{name};
    for (const MapEntry& entry : g_map) {
        if (entry.name != "*" && thread.starts_with(entry.name) &&
            (!best || entry.name.size() > best->name.size())) {
            best = &entry;
        }
    }
    if (!best) {
        return {};
    }
    return PlaceSets(plan, best->places);
}

/// Where the map's "*" entry puts the threads it names no place for, the system's and the
/// runtime's included: a core left out of it runs only the threads the map puts there.
std::vector<ULONG> DefaultSets(const Plan& plan) {
    for (const MapEntry& entry : g_map) {
        if (entry.name == "*") {
            return PlaceSets(plan, entry.places);
        }
    }
    return {};
}

/// Applies (or clears) the process default CPU sets under the current CpuPin and map.
void ApplyProcessDefault() {
    std::vector<ULONG> sets;
    if (g_pin.load(std::memory_order_relaxed) == CpuPin::Map) {
        const Plan& plan = GetPlan();
        if (plan.cores.size() >= 2) {
            std::scoped_lock lk{g_placed_mutex};
            sets = DefaultSets(plan);
        }
    }
    std::scoped_lock lk{g_placed_mutex};
    if (sets.empty() && !g_default_applied) {
        return;
    }
    const bool applied = SetProcessDefaultCpuSets(GetCurrentProcess(),
                                                  sets.empty() ? nullptr : sets.data(),
                                                  static_cast<ULONG>(sets.size())) != 0;
    g_default_applied = applied && !sets.empty();
    g_placed += std::string(" *") + (applied ? "=" : "!=") +
                (sets.empty() ? std::string("any") : ListSets(sets));
}

} // namespace

void SetCpuPin(CpuPin pin) {
    bool no_map{};
    if (pin == CpuPin::Map) {
        std::scoped_lock lk{g_placed_mutex};
        no_map = g_map.empty();
    }
    if (no_map) {
        // The default: no boot.cfg key gave a map.
        SetCpuPinMap(CpuPinDefault);
    }
    g_pin.store(pin, std::memory_order_relaxed);
    ApplyProcessDefault();
}

bool SetCpuPinMap(std::string_view map) {
    std::vector<MapEntry> entries;
    while (!map.empty()) {
        const auto comma = map.find_first_of(",;");
        const std::string_view item = map.substr(0, comma);
        map = comma == std::string_view::npos ? std::string_view{} : map.substr(comma + 1);
        const auto equals = item.find('=');
        if (equals == 0 || equals == std::string_view::npos) {
            return false;
        }
        MapEntry entry{std::string(item.substr(0, equals)), {}};
        std::string_view places = item.substr(equals + 1);
        do {
            const auto plus = places.find('+');
            const std::string_view text = places.substr(0, plus);
            places = plus == std::string_view::npos ? std::string_view{} : places.substr(plus + 1);
            MapPlace place;
            const auto dot = text.find('.');
            if (!ParseIndex(text.substr(0, dot), place.core) ||
                (dot != std::string_view::npos &&
                 !ParseIndex(text.substr(dot + 1), place.logical))) {
                return false;
            }
            entry.places.push_back(place);
        } while (!places.empty());
        entries.push_back(std::move(entry));
    }
    if (entries.empty()) {
        return false;
    }
    std::scoped_lock lk{g_placed_mutex};
    g_map = std::move(entries);
    return true;
}

namespace {

/// The CPU sets the thread called `name` goes on under the current CpuPin; empty, it floats.
std::vector<ULONG> SetsFor(const char* name) {
    const CpuPin pin = g_pin.load(std::memory_order_relaxed);
    if (pin == CpuPin::Off) {
        return {};
    }
    const Plan& plan = GetPlan();
    if (plan.cores.size() < 2) {
        return {};
    }
    // Split needs a second logical processor on every core for the other threads.
    const bool split = pin == CpuPin::Split && plan.siblings.size() == plan.cores.size();
    if (pin == CpuPin::Map) {
        std::scoped_lock lk{g_placed_mutex};
        return MapSets(plan, name);
    }
    if (const int guest = GuestCore(name); guest >= 0) {
        const Core& core = plan.cores[static_cast<std::size_t>(guest) % plan.cores.size()];
        return split ? std::vector<ULONG>{core.sets[0]} : core.sets;
    }
    return split ? plan.siblings : std::vector<ULONG>{};
}

/// Places the calling thread; returns the CPU sets it now runs on, or "any".
std::string PlaceCurrentThread(const char* name) {
    const std::string any = "any";
    const std::vector<ULONG> sets = SetsFor(name);
    if (sets.empty()) {
        return any;
    }
    const bool placed =
        SetThreadSelectedCpuSets(GetCurrentThread(), sets.data(), static_cast<ULONG>(sets.size())) != 0;
    std::scoped_lock lk{g_placed_mutex};
    g_placed += std::string(" ") + name + (placed ? "=" : "!=") + ListSets(sets);
    return placed ? ListSets(sets) : any;
}

} // namespace

void PinCurrentThread(const char* name) {
    if (name == nullptr) {
        return;
    }
    RegisterNamedThread(name, PlaceCurrentThread(name));
}

std::size_t RepinNamedThreads() {
    std::size_t moved = 0;
    std::string placed;
    {
        std::scoped_lock lk{g_named_mutex};
        for (NamedThread& thread : g_named) {
            if (WaitForSingleObject(thread.handle, 0) != WAIT_TIMEOUT) {
                continue; // Exited.
            }
            const std::vector<ULONG> sets = SetsFor(thread.name.c_str());
            const std::string where = sets.empty() ? "any" : ListSets(sets);
            if (where == thread.where) {
                continue;
            }
            // No sets clears the thread's own choice: it floats again.
            if (SetThreadSelectedCpuSets(thread.handle, sets.empty() ? nullptr : sets.data(),
                                         static_cast<ULONG>(sets.size())) == 0) {
                placed += " " + thread.name + "!=" + where;
                continue;
            }
            thread.where = where;
            placed += " " + thread.name + "=" + where;
            ++moved;
        }
    }
    {
        std::scoped_lock lk{g_placed_mutex};
        g_placed += " | moved:" + (placed.empty() ? std::string(" none") : placed);
    }
    ApplyProcessDefault();
    return moved;
}

std::string NamedThreadCpuReport(std::size_t limit) {
    struct Use {
        std::uint64_t ns;
        std::uint64_t kernel_ns;
        const NamedThread* thread;
    };
    std::scoped_lock lk{g_named_mutex};
    std::vector<Use> uses;
    for (NamedThread& thread : g_named) {
        std::uint64_t kernel = 0;
        const std::uint64_t now = ThreadCpuNs(thread.handle, &kernel);
        uses.push_back({now >= thread.last_ns ? now - thread.last_ns : 0,
                        kernel >= thread.last_kernel_ns ? kernel - thread.last_kernel_ns : 0,
                        &thread});
        thread.last_ns = now;
        thread.last_kernel_ns = kernel;
    }
    const bool first = !g_named_sampled;
    g_named_sampled = true;
    if (first) {
        return {};
    }
    std::sort(uses.begin(), uses.end(), [](const Use& a, const Use& b) { return a.ns > b.ns; });
    std::string report;
    for (std::size_t i = 0; i < uses.size() && i < limit; ++i) {
        // Kernel time: page faults and system calls (GetThreadTimes counts in clock ticks).
        const std::uint64_t kernel_ms = uses[i].kernel_ns / 1'000'000;
        report += (report.empty() ? "" : ", ") + uses[i].thread->name + " " +
                  std::to_string(uses[i].ns / 1'000'000) + " ms" +
                  (kernel_ms != 0 ? " (kernel " + std::to_string(kernel_ms) + ")" : "") + "@" +
                  uses[i].thread->where;
    }
    return report;
}

int MappedGuestCore() {
    std::scoped_lock lk{g_placed_mutex};
    for (const MapEntry& entry : g_map) {
        if (entry.name.starts_with("CPUCore_")) {
            return GuestCore(entry.name.c_str());
        }
    }
    return -1;
}

bool MoveMappedGuestCore(int core) {
    if (g_pin.load(std::memory_order_relaxed) != CpuPin::Map || core < 0) {
        return false;
    }
    {
        std::scoped_lock lk{g_placed_mutex};
        const auto own = std::find_if(g_map.begin(), g_map.end(), [](const MapEntry& entry) {
            return entry.name.starts_with("CPUCore_");
        });
        if (own == g_map.end()) {
            return false;
        }
        const std::string name = "CPUCore_" + std::to_string(core);
        if (own->name == name) {
            return false;
        }
        for (MapEntry& entry : g_map) {
            if (entry.name == name) {
                entry.name = own->name;
            }
        }
        own->name = name;
    }
    RepinNamedThreads();
    return true;
}

namespace {

struct Follow {
    static constexpr std::uint64_t WINDOW_US = 5'000'000;
    static constexpr int WINDOWS_TO_MOVE = 3;
    static constexpr int HOLD_WINDOWS = 6;
    /// The busiest core must run this much more of the time than the one placed now.
    static constexpr double MARGIN = 0.08;
    /// And at least this much: below it no core limits the frame.
    static constexpr double FLOOR = 0.5;

    std::mutex mutex;
    std::uint64_t last_us{};
    std::array<std::uint64_t, Common::HostStalls::NUM_CORES> last_idle{};
    std::array<double, Common::HostStalls::NUM_CORES> average{};
    bool primed{};
    int candidate{-1};
    int streak{};
    int hold{};
    std::uint64_t moves{};
    std::uint64_t windows{};
};

std::atomic<bool> g_follow{false};
Follow g_follow_state;

} // namespace

void SetCpuPinFollow(bool follow) {
    // Each game starts over: a library session runs several in one process.
    std::scoped_lock lk{g_follow_state.mutex};
    g_follow_state.last_us = 0;
    g_follow_state.average = {};
    g_follow_state.primed = false;
    g_follow_state.candidate = -1;
    g_follow_state.streak = 0;
    g_follow_state.hold = 0;
    g_follow_state.moves = 0;
    g_follow_state.windows = 0;
    g_follow.store(follow, std::memory_order_relaxed);
}

std::string FollowBusiestGuestCore() {
    if (!g_follow.load(std::memory_order_relaxed) ||
        g_pin.load(std::memory_order_relaxed) != CpuPin::Map) {
        return {};
    }
    Follow& state = g_follow_state;
    const std::uint64_t now = Common::HostStalls::NowUs();
    std::unique_lock lk{state.mutex, std::try_to_lock};
    if (!lk.owns_lock() || (state.last_us != 0 && now - state.last_us < Follow::WINDOW_US)) {
        return {};
    }
    constexpr std::size_t CORES = Common::HostStalls::NUM_CORES;
    std::array<std::uint64_t, CORES> idle{};
    for (std::size_t core = 0; core < CORES; ++core) {
        idle[core] = Common::HostStalls::IdleUs(core, now);
    }
    if (state.last_us == 0) {
        state.last_us = now;
        state.last_idle = idle;
        return {};
    }
    const double span = static_cast<double>(now - state.last_us);
    std::array<double, CORES> busy{};
    for (std::size_t core = 0; core < CORES; ++core) {
        const std::uint64_t idled =
            idle[core] >= state.last_idle[core] ? idle[core] - state.last_idle[core] : 0;
        busy[core] = std::clamp(1.0 - static_cast<double>(idled) / span, 0.0, 1.0);
        state.average[core] = state.primed ? 0.5 * state.average[core] + 0.5 * busy[core]
                                           : busy[core];
    }
    state.primed = true;
    state.last_us = now;
    state.last_idle = idle;
    ++state.windows;

    const int holder = MappedGuestCore();
    std::size_t best = 0;
    for (std::size_t core = 1; core < CORES; ++core) {
        if (state.average[core] > state.average[best]) {
            best = core;
        }
    }
    std::string moved;
    if (state.hold > 0) {
        --state.hold;
        state.streak = 0;
    } else if (holder >= 0 && static_cast<int>(best) != holder &&
               state.average[best] >= Follow::FLOOR &&
               state.average[best] >=
                   state.average[static_cast<std::size_t>(holder) % CORES] + Follow::MARGIN) {
        state.streak = state.candidate == static_cast<int>(best) ? state.streak + 1 : 1;
        state.candidate = static_cast<int>(best);
        if (state.streak >= Follow::WINDOWS_TO_MOVE &&
            MoveMappedGuestCore(static_cast<int>(best))) {
            ++state.moves;
            state.streak = 0;
            state.hold = Follow::HOLD_WINDOWS;
            moved = " | moved: guest core " + std::to_string(best) + " gets the place of core " +
                    std::to_string(holder);
        }
    } else {
        state.streak = 0;
        state.candidate = -1;
    }
    if (moved.empty() && state.windows % 6 != 1) {
        return {};
    }
    std::string line = "core follow: emulated cores busy";
    for (std::size_t core = 0; core < CORES; ++core) {
        line += " " + std::to_string(core) + "=" +
                std::to_string(static_cast<int>(busy[core] * 100.0 + 0.5)) + "%";
    }
    line += " (averaged";
    for (std::size_t core = 0; core < CORES; ++core) {
        line += " " + std::to_string(static_cast<int>(state.average[core] * 100.0 + 0.5)) + "%";
    }
    line += "), own place: guest core " + std::to_string(MappedGuestCore()) + ", " +
            std::to_string(state.moves) + " moves" + moved;
    return line;
}

std::string CpuPinReport() {
    const CpuPin pin = g_pin.load(std::memory_order_relaxed);
    if (pin == CpuPin::Off) {
        return "off";
    }
    const Plan& plan = GetPlan();
    std::string report = pin == CpuPin::Split ? "split;" : pin == CpuPin::Map ? "map;" : "cores;";
    for (const Core& core : plan.cores) {
        report += " c" + std::to_string(core.index) + "=" + ListSets(core.sets);
    }
    std::scoped_lock lk{g_placed_mutex};
    return report + "; placed:" + (g_placed.empty() ? std::string(" none") : g_placed);
}

std::vector<std::vector<unsigned long>> AppCoreCpuSets() {
    std::vector<std::vector<unsigned long>> cores;
    for (const Core& core : GetPlan().cores) {
        cores.emplace_back(core.sets.begin(), core.sets.end());
    }
    return cores;
}

} // namespace Common::Windows
