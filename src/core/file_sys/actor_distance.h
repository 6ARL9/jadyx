// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild keeps, for each kind of actor, the distance at which it appears: traverseDist
// in Actor/ActorInfo.product.sbyml. boot.cfg "actor_distance=" has the file served with those
// distances scaled. The game is not patched and no file is written: the RomFS it reads answers
// with other bytes there. Free of the VFS so it can be tested on its own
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

/// Percent of the game's own distance. 100 leaves a group alone.
struct Percents {
    u32 animals{100}; ///< and people
    u32 enemies{100}; ///< each one thinks and fights: the dearest
    u32 objects{100};

    [[nodiscard]] bool Any() const {
        return animals != 100 || enemies != 100 || objects != 100;
    }
    auto operator<=>(const Percents&) const = default;
};

inline constexpr u32 MIN_PERCENT = 100;
inline constexpr u32 MAX_PERCENT = 300;
enum class Kind : u8 { Other, Animal, Enemy, Object };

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

[[nodiscard]] inline u32 PercentFor(Kind kind, const Percents& percents) {
    switch (kind) {
    case Kind::Animal: return percents.animals;
    case Kind::Enemy: return percents.enemies;
    case Kind::Object: return percents.objects;
    case Kind::Other: break;
    }
    return 100;
}

/// "animals,enemies,objects" as boot.cfg has it: three percents of 100 to 300.
[[nodiscard]] inline std::optional<Percents> Parse(std::string_view text) {
    Percents percents;
    const std::array<u32*, 3> fields{&percents.animals, &percents.enemies, &percents.objects};
    for (std::size_t field = 0; field < fields.size(); ++field) {
        const char* const end = text.data() + text.size();
        const auto [stop, error] = std::from_chars(text.data(), end, *fields[field]);
        if (error != std::errc{} || *fields[field] < MIN_PERCENT || *fields[field] > MAX_PERCENT) {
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
    return text.empty() ? std::optional{percents} : std::nullopt;
}

struct ProfileStats {
    u32 actors{};
    u32 changed{};
    u32 with_far_model{};
    float nearest{};
    float farthest{};
    double sum{};
    std::string example; ///< the first actor of the profile
};
struct Stats {
    u32 actors{};
    u32 changed{};
    std::map<std::string, ProfileStats> profiles; ///< distances as the game has them
};

/// Scales traverseDist in an uncompressed ActorInfo (BYML, little endian). nullopt, with `byml`
/// untouched, when it is not one. An object with a far model (isHasFar) keeps its distance: another
/// actor, with its own distance and few triangles, already stands in for it further away.
[[nodiscard]] inline std::optional<Stats> Scale(std::vector<u8>& byml, const Percents& percents) {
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
    const std::size_t values = *actors_node + 4 + (std::size_t{*count} + 3) / 4 * 4;
    if (values > size) {
        return std::nullopt;
    }
    for (u32 actor = 0; actor < *count; ++actor) {
        if (byml[*actors_node + 4 + actor] != TYPE_HASH) {
            continue;
        }
        const u32 node = u32_at(values + std::size_t{actor} * 4);
        const auto fields = entries(node, TYPE_HASH);
        if (!fields) {
            return std::nullopt;
        }
        std::string_view name;
        std::string_view profile;
        std::optional<std::size_t> distance_at;
        bool far_model = false;
        for (u32 field = 0; field < *fields; ++field) {
            const std::size_t at = node + 4 + std::size_t{field} * 8;
            const u32 head = u32_at(at);
            const u32 key = head & 0xFFFFFF;
            if (key == *profile_key && head >> 24 == TYPE_STRING) {
                profile = text(strings, u32_at(at + 4));
            } else if (key == *name_key && head >> 24 == TYPE_STRING) {
                name = text(strings, u32_at(at + 4));
            } else if (key == *distance_key && head >> 24 == TYPE_FLOAT) {
                distance_at = at + 4;
            } else if (far_key && key == *far_key && head >> 24 == TYPE_BOOL) {
                far_model = u32_at(at + 4) != 0;
            }
        }
        if (!sound) {
            return std::nullopt;
        }
        ++stats.actors;
        if (profile.empty() || !distance_at) {
            continue;
        }
        float distance;
        std::memcpy(&distance, byml.data() + *distance_at, 4);
        ProfileStats& group = stats.profiles[std::string{profile}];
        if (group.actors++ == 0) {
            group.nearest = group.farthest = distance;
            group.example = name;
        }
        group.nearest = (std::min)(group.nearest, distance);
        group.farthest = (std::max)(group.farthest, distance);
        group.sum += distance;
        group.with_far_model += far_model ? 1 : 0;
        const Kind kind = KindOf(name, profile);
        if (kind == Kind::Object && far_model) {
            continue;
        }
        const u32 percent = PercentFor(kind, percents);
        const float farthest = FarthestOf(kind);
        // 0 and below are not distances; what is already past the farthest stays.
        if (percent == 100 || !std::isfinite(distance) || distance <= 0.0f ||
            distance >= farthest) {
            continue;
        }
        const float scaled =
            (std::min)(distance * static_cast<float>(percent) / 100.0f, farthest);
        writes.emplace_back(*distance_at, scaled);
        ++group.changed;
        ++stats.changed;
    }
    for (const auto& [at, value] : writes) {
        std::memcpy(byml.data() + at, &value, 4);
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
