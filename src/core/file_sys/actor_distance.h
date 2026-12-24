// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild keeps, for each kind of actor, the distance at which it appears: traverseDist
// in Actor/ActorInfo.product.sbyml. Half of the actors have none (most small animals, people,
// things on the ground), and the game works one out from their size. boot.cfg "actor_distance=" has
// the file served with those distances scaled, and "actor_first_px=" with none so short that an
// actor shows up already large on the screen. The game is not patched and no file is written: the
// RomFS it reads answers with other bytes there. Free of the VFS so it can be tested on its own
// (tools/xbox/tests/actor-distance.cpp).

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <compare>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "common/yaz0.h"

namespace FileSys::ActorDistance {

enum class Kind : u8 { Other, Animal, Enemy, Object };

/// One number for each kind but Other, as boot.cfg has them: "animals,enemies,objects".
struct PerKind {
    u32 animals{};
    u32 enemies{};
    u32 objects{};

    [[nodiscard]] constexpr u32 Of(Kind kind, u32 other) const {
        switch (kind) {
        case Kind::Animal: return animals; // and people
        case Kind::Enemy: return enemies; // each one thinks and fights: the dearest
        case Kind::Object: return objects;
        case Kind::Other: break;
        }
        return other;
    }
    auto operator<=>(const PerKind&) const = default;
};

struct Settings {
    /// Percent of the game's own distance. 100 leaves a group alone.
    PerKind percents{100, 100, 100};
    /// How tall an actor may be when it first shows, in lines of a 1080p picture. 0: any size.
    PerKind first_pixels{};

    [[nodiscard]] bool Any() const {
        return percents != PerKind{100, 100, 100} || first_pixels != PerKind{};
    }
    auto operator<=>(const Settings&) const = default;
};

inline constexpr u32 MIN_PERCENT = 100;
inline constexpr u32 MAX_PERCENT = 300;
inline constexpr u32 MIN_PIXELS = 6;
inline constexpr u32 MAX_PIXELS = 200;

/// What an actor is, by its name's prefix or its profile (ActorLink's). Bosses, dragons, areas,
/// tags, the player and anything unknown are Other, which keeps its distance.
[[nodiscard]] inline Kind KindOf(std::string_view name, std::string_view profile) {
    constexpr std::array<std::string_view, 10> LEFT_ALONE{
        "Player", "PlayerItem", "Dragon",   "LastBoss", "SiteBoss",
        "Area",   "Tag",        "EventTag", "System",   "Camera"};
    constexpr std::array<std::string_view, 4> ANIMALS{"Prey", "Swarm", "Horse", "NPC"};
    constexpr std::array<std::string_view, 5> ENEMIES{"Enemy", "GelEnemy", "GiantEnemy",
                                                      "Guardian", "AirOcto"};
    constexpr std::array<std::string_view, 7> OBJECTS{
        "Item",           "TBox",           "MapDynamicActive", "MapDynamicPassive",
        "MapConstActive", "MapConstPassive", "HorseObject"};
    constexpr std::array<std::string_view, 6> OBJECT_NAMES{"Item_", "Weapon_", "TBox_",
                                                           "Obj_",  "FldObj_", "TwnObj_"};
    const auto among = [profile](const auto& names) {
        return std::find(names.begin(), names.end(), profile) != names.end();
    };
    const auto starts = [name](std::string_view prefix) { return name.starts_with(prefix); };
    if (among(LEFT_ALONE)) return Kind::Other;
    if (among(ENEMIES)) return Kind::Enemy;
    if (among(ANIMALS) || starts("Animal_") || starts("Npc_")) return Kind::Animal;
    if (among(OBJECTS) || profile.starts_with("Weapon") ||
        std::any_of(OBJECT_NAMES.begin(), OBJECT_NAMES.end(), starts)) {
        return Kind::Object;
    }
    return Kind::Other;
}

/// Nothing is pushed past this: the game loads the map in sections of 1000 around the player, so
/// an actor further away is not there to be shown. Closer for those that think.
[[nodiscard]] constexpr float FarthestOf(Kind kind) {
    return kind == Kind::Object ? 900.0f : 500.0f;
}

/// Lines of a 1080p picture that something one metre tall takes one metre away, with the game's
/// usual camera (50 degrees from top to bottom).
inline constexpr float LINES_AT_ONE_METRE = 1158.0f;

/// The distance the size of an actor asks for, 0 when it asks for nothing. Trees do not: the game
/// draws distant ones apart from their actors, and there are too many.
[[nodiscard]] inline float DistanceForSize(Kind kind, std::string_view name, float size,
                                           const Settings& settings) {
    const u32 pixels = settings.first_pixels.Of(kind, 0);
    if (pixels == 0 || !std::isfinite(size) || size <= 0.0f ||
        name.find("Tree") != std::string_view::npos) {
        return 0.0f;
    }
    // An enemy camp's lookouts are made of parts with distances from 150 to 500, seen from afar
    // because the rock next to them is: they were put together piece by piece on the way.
    if (name.find("EnemyLookout") != std::string_view::npos) {
        return 500.0f;
    }
    const float most = kind == Kind::Enemy ? 260.0f : 300.0f;
    return (std::min)(size * LINES_AT_ONE_METRE / static_cast<float>(pixels), most);
}

/// The distance to write for an actor that has one, or nullopt to leave it. Never a shorter one.
[[nodiscard]] inline std::optional<float> NewDistance(Kind kind, std::string_view name,
                                                      float distance, float size, bool far_model,
                                                      const Settings& settings) {
    const float farthest = FarthestOf(kind);
    // 0 and below are not distances; what is already past the farthest stays. An object with a far
    // model (isHasFar) keeps its distance too: another actor, with its own distance and few
    // triangles, already stands in for it further away.
    if (kind == Kind::Other || (kind == Kind::Object && far_model) || !std::isfinite(distance) ||
        distance <= 0.0f || distance >= farthest) {
        return std::nullopt;
    }
    const float scaled = distance * static_cast<float>(settings.percents.Of(kind, 100)) / 100.0f;
    const float wanted = (std::min)(
        (std::max)(scaled, DistanceForSize(kind, name, size, settings)), farthest);
    return wanted > distance ? std::optional{wanted} : std::nullopt;
}

/// The distance the game itself gives an actor without one: by its size in whole metres, from a
/// table for enemies and another for the rest, which it shortens (1.6.0, main+0x1572DA0 with the
/// tables at +0x270DFC0 and +0x270E038).
[[nodiscard]] inline float GameDistance(std::string_view name, float size) {
    constexpr std::array<float, 30> ENEMIES{
        80.0f,  100.0f, 130.0f, 154.0f, 169.0f, 184.0f,  215.0f,  246.0f,  277.0f,  308.0f,
        354.0f, 400.0f, 446.0f, 492.0f, 539.0f, 600.0f,  650.0f,  700.0f,  750.0f,  800.0f,
        850.0f, 900.0f, 950.0f, 1000.0f, 1050.0f, 1100.0f, 1300.0f, 1400.0f, 1500.0f, 1600.0f};
    constexpr std::array<float, 15> OTHERS{70.0f,  80.0f,  90.0f,  100.0f, 110.0f,
                                           120.0f, 140.0f, 160.0f, 180.0f, 200.0f,
                                           230.0f, 260.0f, 290.0f, 320.0f, 350.0f};
    const auto of = [size](const auto& table) {
        const float last = static_cast<float>(table.size() - 1);
        return table[static_cast<std::size_t>(size > 0.0f ? (std::min)(size, last) : 0.0f)];
    };
    if (name.find("Enemy") != std::string_view::npos) {
        return of(ENEMIES);
    }
    return of(OTHERS) * (name.find("NPC") != std::string_view::npos ? 0.8f * 0.7f : 0.8f);
}

/// The same for an actor without one: what the game would give it, scaled, or what its size asks
/// for. Never shorter than the game's.
[[nodiscard]] inline std::optional<float> MissingDistance(Kind kind, std::string_view name,
                                                          std::string_view profile, float size,
                                                          const Settings& settings) {
    constexpr float LEAST = 150.0f; // for those that move
    constexpr float SMALL = 0.5f;   // metres: a few lines tall at any of these distances
    constexpr float LARGE = 3.8f;
    if (kind == Kind::Other || !std::isfinite(size) || size <= 0.0f ||
        profile == "CapturedActor" || profile == "Bullet" ||
        name.find("Tree") != std::string_view::npos || // as in DistanceForSize
        name.find("WeakPoint") != std::string_view::npos ||
        name.find("Demo") != std::string_view::npos || name.starts_with("Armor") ||
        name.ends_with("_Far")) {
        return std::nullopt;
    }
    const float own = GameDistance(name, size);
    if (own >= FarthestOf(kind)) {
        return std::nullopt;
    }
    const u32 percent = settings.percents.Of(kind, 100);
    if (size < SMALL) {
        const float wanted = own * static_cast<float>((std::min)(percent, 130u)) / 100.0f;
        return wanted > own ? std::optional{wanted} : std::nullopt;
    }
    float wanted = DistanceForSize(kind, name, size, settings);
    if (wanted != 0.0f && kind != Kind::Object && size <= LARGE) {
        wanted = (std::max)(wanted, LEAST);
    }
    if (kind == Kind::Object) {
        // Large things are many, and cost the most to draw.
        wanted = (std::min)(wanted, own * (size > LARGE ? 2.0f : 3.0f));
    }
    wanted = (std::max)(wanted, own * static_cast<float>(percent) / 100.0f);
    wanted = (std::min)(wanted, FarthestOf(kind));
    return wanted > own ? std::optional{wanted} : std::nullopt;
}

/// "animals,enemies,objects" as boot.cfg has it: three numbers from least to most.
[[nodiscard]] inline std::optional<PerKind> Parse(std::string_view text, u32 least, u32 most) {
    PerKind values;
    const std::array<u32*, 3> fields{&values.animals, &values.enemies, &values.objects};
    for (std::size_t field = 0; field < fields.size(); ++field) {
        const char* const end = text.data() + text.size();
        const auto [stop, error] = std::from_chars(text.data(), end, *fields[field]);
        if (error != std::errc{} || *fields[field] < least || *fields[field] > most) {
            return std::nullopt;
        }
        text.remove_prefix(static_cast<std::size_t>(stop - text.data()));
        if (field + 1 < fields.size()) {
            if (!text.starts_with(',')) {
                return std::nullopt;
            }
            text.remove_prefix(1);
        }
    }
    return text.empty() ? std::optional{values} : std::nullopt;
}

struct ProfileStats {
    u32 actors{};
    u32 with_distance{};
    u32 changed{};
    u32 given{}; ///< a distance where there was none
    u32 with_far_model{};
    float nearest{};
    float farthest{};
    double sum{};
    std::string example; ///< the first actor of the profile
};
struct Stats {
    u32 actors{};
    u32 changed{};
    u32 given{};
    std::map<std::string, ProfileStats> profiles; ///< distances as the game has them
};

/// Changes traverseDist in an uncompressed ActorInfo (BYML, little endian), and adds it to actors
/// without one. nullopt, with `byml` untouched, when it is not one.
[[nodiscard]] inline std::optional<Stats> Scale(std::vector<u8>& byml, const Settings& settings) {
    constexpr u8 TYPE_STRING = 0xA0;
    constexpr u8 TYPE_ARRAY = 0xC0;
    constexpr u8 TYPE_HASH = 0xC1;
    constexpr u8 TYPE_STRINGS = 0xC2;
    constexpr u8 TYPE_BOOL = 0xD0;
    constexpr u8 TYPE_FLOAT = 0xD2;
    const std::size_t size = byml.size();
    bool sound = true;
    const auto u32_at = [&](std::size_t at) -> u32 {
        if (at > size || size - at < 4) {
            sound = false;
            return 0;
        }
        u32 value;
        std::memcpy(&value, byml.data() + at, 4);
        return value;
    };
    if (size < 16 || byml[0] != 'Y' || byml[1] != 'B') {
        return std::nullopt;
    }
    const u32 keys = u32_at(4);
    const u32 strings = u32_at(8);
    const u32 root = u32_at(12);
    // A container starts with its type and how many entries it has.
    const auto entries = [&](std::size_t node, u8 type) -> std::optional<u32> {
        const u32 head = u32_at(node);
        if (!sound || (head & 0xFF) != type) {
            return std::nullopt;
        }
        return head >> 8;
    };
    const auto text = [&](std::size_t table, u32 index) -> std::string_view {
        const auto count = entries(table, TYPE_STRINGS);
        if (!count || index >= *count) {
            return {};
        }
        const std::size_t at = table + u32_at(table + 4 + std::size_t{index} * 4);
        const std::size_t end = table + u32_at(table + 8 + std::size_t{index} * 4);
        if (!sound || end > size || at >= end) {
            return {};
        }
        return {reinterpret_cast<const char*>(byml.data() + at), end - at - 1};
    };
    const auto key_index = [&](std::string_view name) -> std::optional<u32> {
        const auto count = entries(keys, TYPE_STRINGS);
        for (u32 index = 0; count && index < *count; ++index) {
            if (text(keys, index) == name) {
                return index;
            }
        }
        return std::nullopt;
    };
    const auto actors_key = key_index("Actors");
    const auto name_key = key_index("name");
    const auto profile_key = key_index("profile");
    const auto distance_key = key_index("traverseDist");
    const auto far_key = key_index("isHasFar");
    const auto size_key = key_index("boundingForTraverse");
    const auto root_entries = entries(root, TYPE_HASH);
    if (!actors_key || !name_key || !profile_key || !distance_key || !root_entries) {
        return std::nullopt;
    }
    std::optional<u32> actors_node;
    for (u32 entry = 0; entry < *root_entries; ++entry) {
        const std::size_t at = root + 4 + std::size_t{entry} * 8;
        const u32 head = u32_at(at);
        if ((head & 0xFFFFFF) == *actors_key && head >> 24 == TYPE_ARRAY) {
            actors_node = u32_at(at + 4);
        }
    }
    const auto count = actors_node ? entries(*actors_node, TYPE_ARRAY) : std::nullopt;
    if (!sound || !count) {
        return std::nullopt;
    }
    Stats stats;
    std::vector<std::pair<std::size_t, float>> writes;
    struct Addition {
        u32 node;
        u32 fields;
        std::size_t slot; ///< where the list of actors names the node
        float distance;
    };
    std::vector<Addition> additions;
    const std::size_t values = *actors_node + 4 + (std::size_t{*count} + 3) / 4 * 4;
    if (values > size) {
        return std::nullopt;
    }
    for (u32 actor = 0; actor < *count; ++actor) {
        if (byml[*actors_node + 4 + actor] != TYPE_HASH) {
            continue;
        }
        const std::size_t slot = values + std::size_t{actor} * 4;
        const u32 node = u32_at(slot);
        const auto fields = entries(node, TYPE_HASH);
        if (!fields) {
            return std::nullopt;
        }
        std::string_view name;
        std::string_view profile;
        std::optional<std::size_t> distance_at;
        float actor_size = 0.0f;
        bool far_model = false;
        bool in_order = true;
        u32 last_key = 0;
        for (u32 field = 0; field < *fields; ++field) {
            const std::size_t at = node + 4 + std::size_t{field} * 8;
            const u32 head = u32_at(at);
            const u32 key = head & 0xFFFFFF;
            in_order = in_order && (field == 0 || key > last_key);
            last_key = key;
            if (key == *profile_key && head >> 24 == TYPE_STRING) {
                profile = text(strings, u32_at(at + 4));
            } else if (key == *name_key && head >> 24 == TYPE_STRING) {
                name = text(strings, u32_at(at + 4));
            } else if (key == *distance_key) {
                if (head >> 24 != TYPE_FLOAT) {
                    return std::nullopt;
                }
                distance_at = at + 4;
            } else if (far_key && key == *far_key && head >> 24 == TYPE_BOOL) {
                far_model = u32_at(at + 4) != 0;
            } else if (size_key && key == *size_key && head >> 24 == TYPE_FLOAT) {
                const u32 bits = u32_at(at + 4);
                std::memcpy(&actor_size, &bits, 4);
            }
        }
        if (!sound) {
            return std::nullopt;
        }
        ++stats.actors;
        if (profile.empty()) {
            continue;
        }
        const Kind kind = KindOf(name, profile);
        ProfileStats& group = stats.profiles[std::string{profile}];
        if (group.actors++ == 0) {
            group.example = name;
        }
        group.with_far_model += far_model ? 1 : 0;
        if (!distance_at) {
            const auto wanted = MissingDistance(kind, name, profile, actor_size, settings);
            // The game finds a field by halves, so they must stay in order.
            if (wanted && in_order && !far_model) {
                additions.push_back({node, *fields, slot, *wanted});
                ++group.given;
                ++stats.given;
            }
            continue;
        }
        float distance;
        std::memcpy(&distance, byml.data() + *distance_at, 4);
        if (group.with_distance++ == 0) {
            group.nearest = group.farthest = distance;
        }
        group.nearest = (std::min)(group.nearest, distance);
        group.farthest = (std::max)(group.farthest, distance);
        group.sum += distance;
        if (const auto wanted =
                NewDistance(kind, name, distance, actor_size, far_model, settings)) {
            writes.emplace_back(*distance_at, *wanted);
            ++group.changed;
            ++stats.changed;
        }
    }
    for (const auto& [at, value] : writes) {
        std::memcpy(byml.data() + at, &value, 4);
    }
    // Each actor has a node of its own, as it has a name. If not, moving one would lose the other.
    std::vector<u32> nodes;
    for (const Addition& addition : additions) {
        nodes.push_back(addition.node);
    }
    std::sort(nodes.begin(), nodes.end());
    if (std::adjacent_find(nodes.begin(), nodes.end()) != nodes.end()) {
        additions.clear();
        stats.given = 0;
    }
    // A node with one more field does not fit where it was: it goes where an earlier one left room,
    // or after the end.
    struct Room {
        std::size_t at;
        std::size_t bytes;
    };
    std::vector<Room> rooms;
    std::vector<u8> grown;
    for (const Addition& addition : additions) {
        const std::size_t old_bytes = 4 + std::size_t{addition.fields} * 8;
        const std::size_t bytes = old_bytes + 8;
        grown.resize(bytes);
        const u32 head = u32{TYPE_HASH} | (addition.fields + 1) << 8;
        std::memcpy(grown.data(), &head, 4);
        std::size_t out = 4;
        const u32 field_head = *distance_key | u32{TYPE_FLOAT} << 24;
        bool placed = false;
        const auto place = [&] {
            std::memcpy(grown.data() + out, &field_head, 4);
            std::memcpy(grown.data() + out + 4, &addition.distance, 4);
            out += 8;
            placed = true;
        };
        for (u32 field = 0; field < addition.fields; ++field) {
            const u8* const from = byml.data() + addition.node + 4 + std::size_t{field} * 8;
            u32 key;
            std::memcpy(&key, from, 4);
            if (!placed && (key & 0xFFFFFF) > *distance_key) {
                place();
            }
            std::memcpy(grown.data() + out, from, 8);
            out += 8;
        }
        if (!placed) {
            place();
        }
        std::size_t target = (byml.size() + 3) / 4 * 4;
        const auto room = std::find_if(rooms.begin(), rooms.end(),
                                       [bytes](const Room& free) { return free.bytes >= bytes; });
        if (room != rooms.end()) {
            target = room->at;
            room->at += bytes;
            room->bytes -= bytes;
        } else {
            byml.resize(target + bytes);
        }
        std::memcpy(byml.data() + target, grown.data(), bytes);
        const u32 offset = static_cast<u32>(target);
        std::memcpy(byml.data() + addition.slot, &offset, 4);
        // The room it leaves, joined to the one next to it if there is one.
        const auto next_to = std::find_if(rooms.begin(), rooms.end(), [&](const Room& free) {
            return free.at + free.bytes == addition.node || addition.node + old_bytes == free.at;
        });
        if (next_to != rooms.end()) {
            next_to->at = (std::min<std::size_t>)(next_to->at, addition.node);
            next_to->bytes += old_bytes;
        } else {
            rooms.push_back({addition.node, old_bytes});
        }
    }
    return stats;
}

/// Where a file of a RomFS is: its bytes, and its entry in the file table.
struct FileLocation {
    u64 offset;
    u64 size;
    u64 entry_offset; ///< of the u64 offset (relative to the file data) and the u64 size
    u64 data_start;

    bool operator==(const FileLocation&) const = default;
};

/// read(void* out, size_t bytes, u64 offset) returns the bytes read. Follows the tables entry by
/// entry: they take megabytes, and the file is in one of the first directories.
template <typename Read>
[[nodiscard]] std::optional<FileLocation> FindFile(Read&& read, std::string_view directory,
                                                   std::string_view name) {
    constexpr u32 NONE = 0xFFFFFFFF;
    constexpr u32 MOST_ENTRIES = 65536; ///< a damaged table must not loop for ever
    struct Header {
        u64 header_size;
        u64 directory_hash_offset, directory_hash_size;
        u64 directory_meta_offset, directory_meta_size;
        u64 file_hash_offset, file_hash_size;
        u64 file_meta_offset, file_meta_size;
        u64 data_offset;
    } header{};
    if (read(&header, sizeof(header), u64{0}) != sizeof(header) || header.header_size != 0x50) {
        return std::nullopt;
    }
    struct Directory {
        u32 parent, sibling, child_directory, child_file, hash, name_length;
    };
    struct File {
        u32 parent, sibling;
        u64 offset, size;
        u32 hash, name_length;
    };
    static_assert(sizeof(Directory) == 0x18 && sizeof(File) == 0x20);
    const auto named = [&](u64 at, u32 length, std::string_view wanted) {
        if (length != wanted.size()) {
            return false;
        }
        std::string text(length, '\0');
        return read(text.data(), text.size(), at) == text.size() && text == wanted;
    };
    Directory entry{};
    if (read(&entry, sizeof(entry), header.directory_meta_offset) != sizeof(entry)) {
        return std::nullopt;
    }
    u32 at = entry.child_directory;
    u32 first_file = NONE;
    for (u32 seen = 0; at != NONE && seen < MOST_ENTRIES; ++seen, at = entry.sibling) {
        const u64 where = header.directory_meta_offset + at;
        if (at >= header.directory_meta_size ||
            read(&entry, sizeof(entry), where) != sizeof(entry)) {
            return std::nullopt;
        }
        if (named(where + sizeof(entry), entry.name_length, directory)) {
            first_file = entry.child_file;
            break;
        }
    }
    File file{};
    at = first_file;
    for (u32 seen = 0; at != NONE && seen < MOST_ENTRIES; ++seen, at = file.sibling) {
        const u64 where = header.file_meta_offset + at;
        if (at >= header.file_meta_size || read(&file, sizeof(file), where) != sizeof(file)) {
            return std::nullopt;
        }
        if (named(where + sizeof(file), file.name_length, name)) {
            return FileLocation{.offset = header.data_offset + file.offset,
                                .size = file.size,
                                .entry_offset = where + 8,
                                .data_start = header.data_offset};
        }
    }
    return std::nullopt;
}

/// Bytes a file answers with in place of its own, from `offset` on.
struct Overlay {
    u64 offset;
    std::vector<u8> bytes;
};

/// The overlays that put `replacement` in the place of a file: over its own bytes when it fits,
/// else after the end of the RomFS, with the file table telling so.
[[nodiscard]] inline std::vector<Overlay> Replace(const FileLocation& file, u64 romfs_size,
                                                  std::vector<u8> replacement) {
    std::vector<Overlay> overlays;
    if (replacement.size() <= file.size) {
        replacement.resize(file.size); // The game keeps the size it knows; Yaz0 ends before it.
        overlays.push_back({file.offset, std::move(replacement)});
        return overlays;
    }
    const u64 end = (romfs_size + 0xFFF) / 0x1000 * 0x1000;
    std::vector<u8> entry(16);
    const u64 offset = end - file.data_start;
    const u64 size = replacement.size();
    std::memcpy(entry.data(), &offset, 8);
    std::memcpy(entry.data() + 8, &size, 8);
    overlays.push_back({file.entry_offset, std::move(entry)});
    overlays.push_back({end, std::move(replacement)});
    return overlays;
}

/// Copies into out, which holds the bytes at `offset` of the file, what the overlays have there.
inline void Apply(std::span<const Overlay> overlays, u8* out, std::size_t length, u64 offset) {
    for (const Overlay& overlay : overlays) {
        const u64 from = (std::max)(offset, overlay.offset);
        const u64 to = (std::min)(offset + length, overlay.offset + overlay.bytes.size());
        if (from < to) {
            std::memcpy(out + (from - offset), overlay.bytes.data() + (from - overlay.offset),
                        static_cast<std::size_t>(to - from));
        }
    }
}

} // namespace FileSys::ActorDistance
