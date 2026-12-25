// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild creates the things of its map in a thread of its own, and a distance is not
// the only thing it asks: some kinds are also left out while the player is much higher or lower
// than them, and those of a town while the player is outside the town's sphere. Gliding down from
// a cliff, the animals of a meadow then show up a few steps away. boot.cfg "placement_help=Animal_"
// keeps the distance as the only rule for the kinds whose name starts so: the flag of the height
// limit is taken away, and a town's sphere is widened when it alone holds back one that is near
// enough. What each one waited for goes to the log. The names of the fields are those of the
// public reconstruction of the game (zeldaret/botw); the layout was checked against the 1.6.0 code.
// Free of the emulator so it can be tested on its own (tools/xbox/tests/placement-help.cpp).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstddef>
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

namespace Core::Placement {

/// Offsets in the game's image and in its objects, version 1.6.0.
namespace Layout {
constexpr u64 MANAGER_POINTER = 0x2D1FD78; ///< in the image: PlacementMgr*
constexpr u64 MANAGER_CAMERA = 0x170;
constexpr u64 MANAGER_PLAYER = 0x17C;
constexpr u64 MANAGER_OBJECTS = 0x1F0; ///< PreActorMgr*

constexpr u64 OBJECTS_AREAS = 0xE0; ///< PlacementAreaMgr*
constexpr u64 OBJECTS_GROUPS = 0xE8;
constexpr u64 KINDS = 0x538; ///< PreActorInfo[6000]
constexpr u32 NUM_KINDS = 6000;
constexpr u32 KIND_BYTES = 416;
constexpr u32 KIND_DISTANCE = 216;
constexpr u32 KIND_NAME = 348;
constexpr u32 KIND_NAME_BYTES = 64;
constexpr u32 LIMIT_HEIGHT = 1u << 27; ///< in the first word of the flags

constexpr u32 OBJECT_BYTES = 112;
constexpr u32 OBJECT_KIND = 4;
constexpr u32 OBJECT_FLAGS = 6;
constexpr u32 OBJECT_ACTOR = 0x38;
constexpr u32 OBJECT_POSITION = 0x5C;
constexpr u32 OBJECT_DISTANCE = 0x68;

constexpr u64 AREAS_TOWNS = 0x29AA4;
constexpr u32 NUM_TOWNS = 26;
constexpr u64 AREAS_PLAYER = 0x29C44;
constexpr u64 AREAS_ACTIVE_TOWN = 0x29C54;
} // namespace Layout

struct Point {
    f32 x, y, z;

    [[nodiscard]] bool Sane() const {
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && std::abs(x) < 20000.0f &&
               std::abs(y) < 5000.0f && std::abs(z) < 20000.0f;
    }
};
static_assert(sizeof(Point) == 12);

[[nodiscard]] inline f32 Across(const Point& a, const Point& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}
[[nodiscard]] inline f32 Apart(const Point& a, const Point& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

struct Town {
    Point centre;
    f32 radius;
};
static_assert(sizeof(Town) == 16);

/// The game's memory. Both answer false where nothing is mapped or, for the write, when the word
/// no longer held `expected`.
struct GameMemory {
    std::function<bool(u64 address, void* out, std::size_t bytes)> read;
    std::function<bool(u64 address, u32 value, u32 expected)> replace;
};

class Helper {
public:
    static constexpr u32 TICK_MS = 100;

    Helper(GameMemory memory_, u64 image_, std::vector<std::string> prefixes_,
           std::function<void(const std::string&)> log_)
        : memory{std::move(memory_)}, image{image_}, prefixes{std::move(prefixes_)},
          log{std::move(log_)} {}

    /// "Animal_,Enemy_": the starts of names; nothing for a text with an empty one.
    [[nodiscard]] static std::optional<std::vector<std::string>> Parse(std::string_view text) {
        std::vector<std::string> names;
        while (true) {
            const std::size_t comma = (std::min)(text.find(','), text.size());
            if (comma < 4) {
                return std::nullopt; // shorter ones would take in half of the map
            }
            names.emplace_back(text.substr(0, comma));
            if (comma == text.size()) {
                return names;
            }
            text.remove_prefix(comma + 1);
        }
    }

    /// Every TICK_MS of the game's time.
    void Tick() {
        now_ms += TICK_MS;
        u64 manager{};
        u64 found{};
        if (!Get(image + Layout::MANAGER_POINTER, manager) || !Plausible(manager) ||
            !Get(manager + Layout::MANAGER_OBJECTS, found) || !Plausible(found)) {
            return;
        }
        if (found != objects) {
            objects = found;
            kinds.clear();
            things.clear();
            lists.clear();
            next_kind = 0;
            Rescan();
        }
        if (!Get(manager + Layout::MANAGER_PLAYER, player) || !player.Sane()) {
            return;
        }
        ReadKinds();
        ReadObjects();
        ReadTowns();
        Follow();
        Summarize();
    }

private:
    struct Kind {
        std::string name;
        f32 distance;
        std::array<u32, 2> flags; ///< as the game had them
    };
    struct Thing {
        u16 kind;
        Point position;
        f32 distance;
        bool created;
        bool seen_missing; ///< not created at some point while followed
        u32 near_ms;       ///< within its distance without being created
    };
    struct List {
        u64 begin;
        u32 next{};
        u32 blank{}; ///< places in a row that hold nothing
        bool done{};
    };

    static constexpr u32 KINDS_PER_TICK = 300;
    static constexpr u32 OBJECTS_PER_TICK = 4096;
    static constexpr u32 BLANK_END = 32768;
    static constexpr f32 FOLLOW_M = 450.0f;
    static constexpr u32 LOG_KINDS = 96;
    static constexpr u32 LOG_EVENTS = 500;
    static constexpr u32 LOG_SUMMARIES = 240;
    static constexpr u32 TOWN_WAIT_MS = 2000;
    static constexpr f32 TOWN_MOST_M = 220.0f; ///< a sphere grows by at most this
    static constexpr f32 TOWN_MARGIN_M = 12.0f;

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
    bool ReplaceFloat(u64 address, f32 value, f32 expected) const {
        return memory.replace(address, At<u32>(reinterpret_cast<const u8*>(&value)),
                              At<u32>(reinterpret_cast<const u8*>(&expected)));
    }
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    void Say(const char* format, ...) const {
        char text[640];
        va_list arguments;
        va_start(arguments, format);
        std::vsnprintf(text, sizeof(text), format, arguments);
        va_end(arguments);
        log(text);
    }

    void Rescan() {
        lists.clear();
        look_for_lists = true;
        scan_place = player;
        scan_ms = now_ms;
    }

    /// The table of kinds, a part of it each time: new ones appear as the map loads.
    void ReadKinds() {
        const u32 count = (std::min)(KINDS_PER_TICK, Layout::NUM_KINDS - next_kind);
        buffer.resize(std::size_t{count} * Layout::KIND_BYTES);
        const u64 begin = objects + Layout::KINDS + u64{next_kind} * Layout::KIND_BYTES;
        if (memory.read(begin, buffer.data(), buffer.size())) {
            for (u32 i = 0; i < count; ++i) {
                ReadKind(static_cast<u16>(next_kind + i), begin + u64{i} * Layout::KIND_BYTES,
                         buffer.data() + std::size_t{i} * Layout::KIND_BYTES);
            }
        }
        next_kind += count;
        if (next_kind == Layout::NUM_KINDS) {
            next_kind = 0;
        }
    }

    void ReadKind(u16 index, u64 address, const u8* bytes) {
        const char* const text = reinterpret_cast<const char*>(bytes + Layout::KIND_NAME);
        const std::string_view name{text, ::strnlen(text, Layout::KIND_NAME_BYTES)};
        const bool ours = std::any_of(prefixes.begin(), prefixes.end(),
                                      [&](const std::string& p) { return name.starts_with(p); });
        if (!ours) {
            kinds.erase(index);
            return;
        }
        const std::array<u32, 2> flags{At<u32>(bytes), At<u32>(bytes + 4)};
        const f32 distance = At<f32>(bytes + Layout::KIND_DISTANCE);
        auto [it, added] = kinds.try_emplace(index, Kind{std::string{name}, distance, flags});
        if (!added && it->second.name != name) {
            it->second = Kind{std::string{name}, distance, flags};
            added = true;
        }
        it->second.distance = distance;
        const bool limited = (flags[0] & Layout::LIMIT_HEIGHT) != 0;
        const bool taken =
            limited && memory.replace(address, flags[0] & ~Layout::LIMIT_HEIGHT, flags[0]);
        if (added && logged_kinds < LOG_KINDS) {
            ++logged_kinds;
            Say("%s: shows up at %.0f m, flags %08x %08x, %s", it->second.name.c_str(), distance,
                flags[0], flags[1],
                taken     ? "its limit in height taken away"
                : limited ? "its limit in height could not be taken away"
                          : "no limit in height");
        }
    }

    [[nodiscard]] static bool Empty(const u8* object) {
        return At<u16>(object + Layout::OBJECT_KIND) == 0xFFFF;
    }
    [[nodiscard]] static bool Valid(const u8* object) {
        const f32 distance = At<f32>(object + Layout::OBJECT_DISTANCE);
        const Point position = At<Point>(object + Layout::OBJECT_POSITION);
        return At<u16>(object + Layout::OBJECT_KIND) < Layout::NUM_KINDS && position.Sane() &&
               std::isfinite(distance) && distance >= 0.0f && distance <= 50000.0f;
    }

    /// The objects are in a few long arrays whose pointers stand at the start of their manager.
    void FindLists() {
        std::array<u64, (Layout::KINDS - Layout::OBJECTS_GROUPS) / 8> words{};
        if (!Get(objects + Layout::OBJECTS_GROUPS, words)) {
            return;
        }
        constexpr u32 SAMPLE = 64;
        buffer.resize(std::size_t{SAMPLE} * Layout::OBJECT_BYTES);
        for (const u64 word : words) {
            if (!Plausible(word) ||
                std::any_of(lists.begin(), lists.end(),
                            [&](const List& list) { return list.begin == word; }) ||
                !memory.read(word, buffer.data(), buffer.size())) {
                continue;
            }
            u32 valid = 0;
            u32 empty = 0;
            for (u32 i = 0; i < SAMPLE; ++i) {
                const u8* const object = buffer.data() + std::size_t{i} * Layout::OBJECT_BYTES;
                valid += !Empty(object) && Valid(object) ? 1 : 0;
                empty += Empty(object) ? 1 : 0;
            }
            if (valid >= 4 && valid + empty == SAMPLE) {
                lists.push_back({.begin = word});
            }
        }
        look_for_lists = false;
        if (lists.size() != logged_lists) {
            logged_lists = lists.size();
            Say("%zu lists of objects of the map found", lists.size());
        }
        if (lists.empty() && !logged_words) {
            logged_words = true;
            std::string text;
            for (std::size_t i = 0; i < words.size() && text.size() < 1200; ++i) {
                char number[24];
                std::snprintf(number, sizeof(number), "%llx ",
                              static_cast<unsigned long long>(words[i]));
                text += number;
            }
            log("no lists of objects of the map found; their manager holds " + text);
        }
    }

    void ReadObjects() {
        // Kinds come first: an object only says the number of its own. The map around the player
        // loads as it moves, so the lists are read again after a while or some way.
        if (kinds.empty()) {
            return;
        }
        const bool all_read =
            std::all_of(lists.begin(), lists.end(), [](const List& list) { return list.done; });
        if (all_read && !look_for_lists &&
            (now_ms - scan_ms >= 30000 ||
             (now_ms - scan_ms >= 8000 && Across(player, scan_place) > 60.0f))) {
            Rescan();
        }
        if (look_for_lists) {
            FindLists();
        }
        for (List& list : lists) {
            if (!list.done) {
                ReadList(list);
                return;
            }
        }
    }

    void ReadList(List& list) {
        buffer.resize(std::size_t{OBJECTS_PER_TICK} * Layout::OBJECT_BYTES);
        const u64 begin = list.begin + u64{list.next} * Layout::OBJECT_BYTES;
        if (!memory.read(begin, buffer.data(), buffer.size())) {
            list.done = true;
            return;
        }
        for (u32 i = 0; i < OBJECTS_PER_TICK; ++i) {
            const u8* const object = buffer.data() + std::size_t{i} * Layout::OBJECT_BYTES;
            if (Empty(object) || !Valid(object)) {
                if (++list.blank >= BLANK_END) {
                    list.done = true;
                    return;
                }
                continue;
            }
            list.blank = 0;
            const u16 kind = At<u16>(object + Layout::OBJECT_KIND);
            const Point position = At<Point>(object + Layout::OBJECT_POSITION);
            if (Across(position, player) > FOLLOW_M || !kinds.contains(kind)) {
                continue;
            }
            const u64 address = begin + u64{i} * Layout::OBJECT_BYTES;
            const bool created = At<u64>(object + Layout::OBJECT_ACTOR) != 0;
            things.try_emplace(address, Thing{.kind = kind,
                                              .position = position,
                                              .distance = At<f32>(object + Layout::OBJECT_DISTANCE),
                                              .created = created,
                                              .seen_missing = !created,
                                              .near_ms = 0});
        }
        list.next += OBJECTS_PER_TICK;
    }

    void ReadTowns() {
        towns_known = false;
        u64 areas{};
        Point seen{};
        if (!Get(objects + Layout::OBJECTS_AREAS, areas) || !Plausible(areas) ||
            !Get(areas + Layout::AREAS_PLAYER, seen) || !seen.Sane() ||
            Apart(seen, player) > 60.0f || !Get(areas + Layout::AREAS_TOWNS, towns) ||
            !Get(areas + Layout::AREAS_ACTIVE_TOWN, active_town)) {
            return;
        }
        towns_known = std::all_of(towns.begin(), towns.end(), [](const Town& town) {
            return town.centre.Sane() && std::isfinite(town.radius) && town.radius >= 0.0f &&
                   town.radius < 5000.0f;
        });
        towns_address = areas + Layout::AREAS_TOWNS;
        if (!towns_known) {
            return;
        }
        for (u32 i = 0; i < Layout::NUM_TOWNS; ++i) {
            const Town& town = towns[i];
            if (town.radius > 0.0f && !logged_towns[i]) {
                logged_towns[i] = true;
                Say("town %u: centre %.0f %.0f %.0f, radius %.0f m", i, town.centre.x,
                    town.centre.y, town.centre.z, town.radius);
            }
            // Back to the game's own once the player is well away from it.
            if (own_radius[i] > 0.0f && town.radius > own_radius[i] &&
                Apart(player, town.centre) > town.radius + 40.0f &&
                ReplaceFloat(RadiusAddress(i), own_radius[i], town.radius)) {
                own_radius[i] = 0.0f;
            }
        }
    }

    [[nodiscard]] u64 RadiusAddress(u32 town) const {
        return towns_address + u64{town} * sizeof(Town) + offsetof(Town, radius);
    }
    [[nodiscard]] s32 TownOf(const Point& place) const {
        if (towns_known) {
            for (u32 i = 0; i < Layout::NUM_TOWNS; ++i) {
                if (towns[i].radius > 0.0f && Apart(place, towns[i].centre) < towns[i].radius) {
                    return static_cast<s32>(i);
                }
            }
        }
        return -1;
    }

    /// The state of the known ones around the player, and what still holds one back.
    void Follow() {
        missing = Missing{};
        for (auto it = things.begin(); it != things.end();) {
            const u64 address = it->first;
            Thing& thing = it->second;
            const auto kind = kinds.find(thing.kind);
            const f32 apart = Apart(thing.position, player);
            std::array<u8, Layout::OBJECT_BYTES> object{};
            if (kind == kinds.end() || apart > FOLLOW_M * 1.4f || !Get(address, object) ||
                Empty(object.data()) || At<u16>(object.data() + Layout::OBJECT_KIND) != thing.kind) {
                it = things.erase(it);
                continue;
            }
            thing.position = At<Point>(object.data() + Layout::OBJECT_POSITION);
            thing.distance = At<f32>(object.data() + Layout::OBJECT_DISTANCE);
            if (thing.distance > 0.0f && kind->second.distance > thing.distance + 1.0f &&
                ReplaceFloat(address + Layout::OBJECT_DISTANCE, kind->second.distance,
                             thing.distance)) {
                thing.distance = kind->second.distance;
            }
            const bool created = At<u64>(object.data() + Layout::OBJECT_ACTOR) != 0;
            const bool near_enough = apart <= thing.distance;
            if (created != thing.created) {
                thing.created = created;
                if (logged_events < LOG_EVENTS) {
                    ++logged_events;
                    Say("%s at %.0f %.0f %.0f %s: player %.0f m across, %.0f m %s, %.1f s within "
                        "its %.0f m",
                        kind->second.name.c_str(), thing.position.x, thing.position.y,
                        thing.position.z, created ? "created" : "gone",
                        Across(thing.position, player), std::abs(player.y - thing.position.y),
                        player.y >= thing.position.y ? "above" : "below", thing.near_ms / 1000.0,
                        thing.distance);
                }
                if (!created) {
                    thing.near_ms = 0;
                }
            }
            if (near_enough) {
                ++missing.near_enough;
                missing.created += created ? 1 : 0;
            }
            if (!created && near_enough) {
                thing.near_ms += TICK_MS;
                if (missing.apart < 0.0f || apart < missing.apart) {
                    missing.apart = apart;
                    missing.thing = thing;
                    missing.name = kind->second.name;
                    missing.kind_flags = kind->second.flags;
                    missing.state = At<u32>(object.data());
                    missing.flags = At<u16>(object.data() + Layout::OBJECT_FLAGS);
                    missing.bytes_8 = At<u32>(object.data() + 8);
                    missing.last_word = At<u32>(object.data() + 0x6C);
                }
                WidenTown(thing);
            } else if (!near_enough) {
                thing.near_ms = 0;
            }
            ++it;
        }
    }

    /// One near enough that has waited for two seconds in a town the player is not in.
    void WidenTown(const Thing& thing) {
        const s32 town = TownOf(thing.position);
        if (thing.near_ms < TOWN_WAIT_MS || town < 0 || town == active_town) {
            return;
        }
        Town& there = towns[static_cast<std::size_t>(town)];
        f32& own = own_radius[static_cast<std::size_t>(town)];
        const f32 base = own > 0.0f ? own : there.radius;
        const f32 needed = Apart(player, there.centre) + TOWN_MARGIN_M;
        if (needed <= there.radius || needed > base + TOWN_MOST_M ||
            !ReplaceFloat(RadiusAddress(static_cast<u32>(town)), needed, there.radius)) {
            return;
        }
        if (logged_events < LOG_EVENTS) {
            ++logged_events;
            Say("town %d held back what is %.0f m away: radius %.0f m, now %.0f", town,
                Apart(player, thing.position), base, needed);
        }
        own = base;
        there.radius = needed;
    }

    void Summarize() {
        if (now_ms - summary_ms < 5000 || logged_summaries >= LOG_SUMMARIES ||
            (missing.near_enough == 0 && last_near == 0)) {
            return;
        }
        summary_ms = now_ms;
        ++logged_summaries;
        last_near = missing.near_enough;
        std::string text;
        if (missing.apart >= 0.0f) {
            const Thing& thing = missing.thing;
            char part[420];
            std::snprintf(part, sizeof(part),
                          "; nearest without its actor: %s, %.0f m across, %.0f m %s, for %.1f s, "
                          "its distance %.0f m, town %d, state %08x flags %04x %08x %08x, kind "
                          "%08x %08x",
                          missing.name.c_str(), Across(thing.position, player),
                          std::abs(player.y - thing.position.y),
                          player.y >= thing.position.y ? "below" : "above", thing.near_ms / 1000.0,
                          thing.distance, TownOf(thing.position), missing.state, missing.flags,
                          missing.bytes_8, missing.last_word, missing.kind_flags[0],
                          missing.kind_flags[1]);
            text = part;
        }
        Say("player %.0f %.0f %.0f, town %d: %zu known around, %u within their distance, %u "
            "created%s",
            player.x, player.y, player.z, towns_known ? active_town : -2, things.size(),
            missing.near_enough, missing.created, text.c_str());
    }

    struct Missing {
        u32 near_enough{};
        u32 created{};
        f32 apart{-1.0f};
        Thing thing{};
        std::string name;
        std::array<u32, 2> kind_flags{};
        u32 state{};
        u16 flags{};
        u32 bytes_8{};
        u32 last_word{};
    };

    GameMemory memory;
    u64 image;
    std::vector<std::string> prefixes;
    std::function<void(const std::string&)> log;

    u64 now_ms{};
    u64 objects{};
    Point player{};
    std::map<u16, Kind> kinds;
    u32 next_kind{};
    std::vector<List> lists;
    bool look_for_lists{};
    Point scan_place{};
    u64 scan_ms{};
    std::map<u64, Thing> things;
    std::vector<u8> buffer;

    std::array<Town, Layout::NUM_TOWNS> towns{};
    std::array<f32, Layout::NUM_TOWNS> own_radius{}; ///< of the widened ones
    u64 towns_address{};
    s32 active_town{-1};
    bool towns_known{};

    Missing missing;
    u64 summary_ms{};
    u32 last_near{};
    u32 logged_kinds{};
    u32 logged_events{};
    u32 logged_summaries{};
    std::size_t logged_lists{};
    bool logged_words{};
    std::array<bool, Layout::NUM_TOWNS> logged_towns{};
};

} // namespace Core::Placement
