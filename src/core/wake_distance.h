// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild creates its creatures from some way away, asleep: they are not drawn and do
// nothing until the player is nearer. Each actor carries the square of that distance (mDispDistanceSq
// in the public reconstruction of the game, zeldaret/botw), set as it is created to the one its place
// in the map is created at; the rule that wakes it compares it with the horizontal distance to the
// player, divided by a scale of the actor's that is usually below 1: animals created at 80 m wake at
// 40 to 55. The rule that puts it back to sleep starts from the same number.
// boot.cfg "wake_distance=Enemy_:125,Animal_:125" makes that number so many percent of the game's for
// the actors of the map whose kind's name starts so. Nothing else of the game changes. Version 1.6.0
// only. (0.4.5.90 and 91 changed another number, one of the kind, which the log then showed is zero for
// all of them.)
// Free of the emulator so it can be tested on its own (tools/xbox/tests/wake-distance.cpp).

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "core/placement_help.h"

namespace Core::Placement {

struct WakeRule {
    std::string start; ///< of the kinds' names
    u32 percent{};
    bool operator==(const WakeRule&) const = default;
};

class WakeDistance {
public:
    static constexpr u32 LEAST_PERCENT = 100;
    static constexpr u32 MOST_PERCENT = 300;
    /// The number never becomes more than this.
    static constexpr f32 MOST_M = 200.0f;

    WakeDistance(GameMemory memory_, u64 image_, std::vector<WakeRule> rules_,
                 std::function<void(const std::string&)> log_)
        : memory{std::move(memory_)}, image{image_}, rules{std::move(rules_)},
          log{std::move(log_)} {}

    /// "Enemy_:150,Animal_:150"; nothing for a text that is not all of that form.
    [[nodiscard]] static std::optional<std::vector<WakeRule>> Parse(std::string_view text) {
        std::vector<WakeRule> found;
        while (true) {
            const std::string_view one = text.substr(0, text.find(','));
            const std::size_t colon = one.find(':');
            u32 percent{};
            if (colon == std::string_view::npos || colon < 4) {
                return std::nullopt; // shorter starts would take in half of the table
            }
            const char* const end = one.data() + one.size();
            const auto result = std::from_chars(one.data() + colon + 1, end, percent);
            if (result.ec != std::errc{} || result.ptr != end || percent < LEAST_PERCENT ||
                percent > MOST_PERCENT) {
                return std::nullopt;
            }
            found.push_back({std::string{one.substr(0, colon)}, percent});
            if (one.size() == text.size()) {
                return found;
            }
            text.remove_prefix(one.size() + 1);
        }
    }

    /// Every Helper::TICK_MS of the game's time.
    void Tick() {
        ++now;
        u64 manager{};
        u64 found{};
        if (!Get(image + Layout::MANAGER_POINTER, manager) || !Plausible(manager) ||
            !Get(manager + Layout::MANAGER_OBJECTS, found) || !Plausible(found) ||
            !Get(manager + Layout::MANAGER_PLAYER, player) || !player.Sane()) {
            return;
        }
        if (found != objects) {
            objects = found;
            kinds.clear();
            things.clear();
            lists.clear();
            next_kind = 0;
            next_scan = 0;
        }
        ReadKinds();
        ReadObjects();
        for (auto& [address, thing] : things) {
            Look(address, thing);
        }
        if (now - summary_at >= SUMMARY_TICKS && summaries < LOG_SUMMARIES) {
            summary_at = now;
            ++summaries;
            const auto created = std::count_if(things.begin(), things.end(), [](const auto& one) {
                return one.second.actor != 0;
            });
            log("waking distances: " + std::to_string(kinds.size()) + " kinds of ours, " +
                std::to_string(things.size()) + " near the player, " + std::to_string(created) +
                " created, " + std::to_string(changed) + " changed so far, " +
                std::to_string(refused) + " refused, " +
                std::to_string(std::exchange(strangers, 0)) + " times an actor of another place");
        }
    }

private:
    struct Kind {
        std::string name;
        u32 percent;
        bool logged{};
    };
    /// A place of the map something is created at.
    struct Thing {
        u16 kind{};
        u32 scan{};    ///< the last one it was in
        u64 actor{};   ///< 0: not created
        u32 bits{};    ///< the number as we left it
        f32 own{};     ///< the game's
    };
    struct List {
        u64 begin;
        u32 size;
        u32 next{};
    };

    static constexpr u32 KINDS_PER_TICK = 200;
    static constexpr u32 OBJECTS_PER_TICK = 4096;
    static constexpr u32 MOST_OBJECTS = 200000;
    static constexpr u32 SCAN_TICKS = 40; ///< at least so long between two looks at the whole map
    static constexpr f32 NEAR_M = 260.0f;
    static constexpr u32 LOG_KINDS = 160;
    static constexpr u32 SUMMARY_TICKS = 600; ///< a minute
    static constexpr u32 LOG_SUMMARIES = 60;

    /// Of an actor.
    static constexpr u64 ACTOR_DISTANCE_SQUARED = 0x424;
    static constexpr u64 ACTOR_SCALE = 0x714; ///< the distance to it is divided by this
    static constexpr u64 ACTOR_PLACE = 0x7C8; ///< its object of the map

    [[nodiscard]] static bool Plausible(u64 address) {
        return address >= 0x8000000 && address < (u64{1} << 39) && address % 8 == 0;
    }
    template <typename T>
    [[nodiscard]] bool Get(u64 address, T& out) const {
        return memory.read(address, &out, sizeof(T));
    }
    template <typename T>
    [[nodiscard]] static T At(const u8* bytes) {
        T value;
        std::memcpy(&value, bytes, sizeof(T));
        return value;
    }
    [[nodiscard]] static u32 Bits(f32 value) {
        return At<u32>(reinterpret_cast<const u8*>(&value));
    }

    /// The table of kinds, a part of it each time: new ones appear as the map loads.
    void ReadKinds() {
        const u32 count = (std::min)(KINDS_PER_TICK, Layout::NUM_KINDS - next_kind);
        buffer.resize(std::size_t{count} * Layout::KIND_BYTES);
        if (memory.read(objects + Layout::KINDS + u64{next_kind} * Layout::KIND_BYTES, buffer.data(),
                        buffer.size())) {
            for (u32 i = 0; i < count; ++i) {
                const char* const text = reinterpret_cast<const char*>(
                    buffer.data() + std::size_t{i} * Layout::KIND_BYTES + Layout::KIND_NAME);
                const std::string_view name{text, ::strnlen(text, Layout::KIND_NAME_BYTES)};
                const auto rule = std::find_if(rules.begin(), rules.end(), [&](const WakeRule& one) {
                    return name.starts_with(one.start);
                });
                const u16 index = static_cast<u16>(next_kind + i);
                if (rule == rules.end()) {
                    kinds.erase(index);
                } else if (const auto it = kinds.find(index);
                           it == kinds.end() || it->second.name != name) {
                    kinds.insert_or_assign(index, Kind{std::string{name}, rule->percent});
                }
            }
        }
        next_kind = next_kind + count == Layout::NUM_KINDS ? 0 : next_kind + count;
    }

    /// The objects of the map are in a few long arrays; the ones around the player change as it moves.
    void ReadObjects() {
        if (lists.empty()) {
            if (now < next_scan || kinds.empty()) {
                return;
            }
            next_scan = now + SCAN_TICKS;
            u64 groups{};
            std::array<Group, Layout::NUM_GROUPS> all{};
            if (!Get(objects + Layout::OBJECTS_GROUPS, groups) || !Plausible(groups) ||
                !Get(groups + 8, all)) {
                return;
            }
            for (const Group& group : all) {
                if (Plausible(group.objects) && group.capacity > 0 &&
                    group.capacity <= static_cast<s32>(MOST_OBJECTS)) {
                    lists.push_back({.begin = group.objects, .size = static_cast<u32>(group.capacity)});
                }
            }
            ++scan;
            return;
        }
        List& list = lists.back();
        const u32 count = (std::min)(OBJECTS_PER_TICK, list.size - list.next);
        buffer.resize(std::size_t{count} * Layout::OBJECT_BYTES);
        const u64 begin = list.begin + u64{list.next} * Layout::OBJECT_BYTES;
        if (memory.read(begin, buffer.data(), buffer.size())) {
            for (u32 i = 0; i < count; ++i) {
                const u8* const object = buffer.data() + std::size_t{i} * Layout::OBJECT_BYTES;
                const u16 kind = At<u16>(object + Layout::OBJECT_KIND);
                const Point position = At<Point>(object + Layout::OBJECT_POSITION);
                if (kind < Layout::NUM_KINDS && position.Sane() && Across(position, player) <= NEAR_M &&
                    kinds.contains(kind)) {
                    Thing& thing = things[begin + u64{i} * Layout::OBJECT_BYTES];
                    if (thing.kind != kind) {
                        thing = {};
                    }
                    thing.kind = kind;
                    thing.scan = scan;
                }
            }
        }
        list.next += count;
        if (list.next < list.size) {
            return;
        }
        lists.pop_back();
        if (lists.empty()) {
            std::erase_if(things, [this](const auto& one) { return one.second.scan != scan; });
        }
    }

    void Look(u64 address, Thing& thing) {
        u16 index{};
        u64 actor{};
        const auto kind = kinds.find(thing.kind);
        if (kind == kinds.end() || !Get(address + Layout::OBJECT_KIND, index) || index != thing.kind ||
            !Get(address + Layout::OBJECT_ACTOR, actor) || !Plausible(actor)) {
            thing.actor = 0;
            return;
        }
        // It says whose it is: nothing else is written to.
        u64 place{};
        f32 squared{};
        if (!Get(actor + ACTOR_PLACE, place) || place != address ||
            !Get(actor + ACTOR_DISTANCE_SQUARED, squared)) {
            thing.actor = 0;
            ++strangers;
            return;
        }
        if (thing.actor != actor) {
            thing.actor = actor;
            thing.bits = 0;
        }
        if (thing.bits != Bits(squared)) {
            // One the game just wrote: as it creates the actor, or anew.
            if (!(squared >= 1.0f && squared < MOST_M * MOST_M)) {
                return;
            }
            const f32 times = static_cast<f32>(kind->second.percent) / 100.0f;
            const f32 wanted = (std::min)(squared * times * times, MOST_M * MOST_M);
            if (!memory.replace(actor + ACTOR_DISTANCE_SQUARED, Bits(wanted), Bits(squared))) {
                ++refused;
                return;
            }
            thing.own = squared;
            thing.bits = Bits(wanted);
            ++changed;
        }
        f32 scale{};
        if (!kind->second.logged && logged < LOG_KINDS && Get(actor + ACTOR_SCALE, scale) &&
            scale > 0.01f && scale < 100.0f) {
            // The game works its scale out as it first asks whether to wake it.
            kind->second.logged = true;
            ++logged;
            char line[Layout::KIND_NAME_BYTES + 96];
            const f32 own = std::sqrt(thing.own);
            const f32 now_m = std::sqrt(At<f32>(reinterpret_cast<const u8*>(&thing.bits)));
            std::snprintf(line, sizeof(line), "%s wakes at %.0f m (%.0f x %.2f), now %.0f",
                          kind->second.name.c_str(), own * scale, own, scale, now_m * scale);
            log(line);
        }
    }

    GameMemory memory;
    u64 image;
    std::vector<WakeRule> rules;
    std::function<void(const std::string&)> log;
    std::vector<u8> buffer;

    u64 objects{};
    Point player{};
    u32 now{};
    u32 next_kind{};
    u32 next_scan{};
    u32 scan{};
    std::map<u16, Kind> kinds;
    std::map<u64, Thing> things;
    std::vector<List> lists;
    u32 changed{};
    u32 refused{};
    u32 strangers{}; ///< since the last summary
    u32 logged{};
    u32 summary_at{};
    u32 summaries{};
};

} // namespace Core::Placement
