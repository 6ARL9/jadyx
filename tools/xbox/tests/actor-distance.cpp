// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Yaz0 there and back, the actor distances of a made-up ActorInfo and RomFS, and reads over the
// overlays that serve them. With a file of lines "name profile distance size far" (0: none), what
// becomes of those actors.
// clang++ -std=c++20 -O2 -pthread -I src tools/xbox/tests/actor-distance.cpp && ./a.out [FILE]

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sstream>

#include "core/file_sys/actor_distance.h"

using namespace FileSys::ActorDistance;
namespace Yaz0 = Common::Yaz0;

#define CHECK(...)                                                                                 \
    do {                                                                                           \
        if (!(__VA_ARGS__)) {                                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                     \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

void Put32(std::vector<u8>& out, std::size_t at, u32 value) {
    std::memcpy(out.data() + at, &value, 4);
}
void Add32(std::vector<u8>& out, u32 value) {
    out.resize(out.size() + 4);
    Put32(out, out.size() - 4, value);
}
void Align4(std::vector<u8>& out) {
    out.resize((out.size() + 3) / 4 * 4);
}
u32 AddStrings(std::vector<u8>& out, const std::vector<std::string>& strings) {
    const u32 node = static_cast<u32>(out.size());
    Add32(out, 0xC2 | static_cast<u32>(strings.size()) << 8);
    u32 at = 4 + static_cast<u32>(strings.size() + 1) * 4;
    for (const std::string& text : strings) {
        Add32(out, at);
        at += static_cast<u32>(text.size()) + 1;
    }
    Add32(out, at);
    for (const std::string& text : strings) {
        out.insert(out.end(), text.begin(), text.end());
        out.push_back(0);
    }
    Align4(out);
    return node;
}

struct Actor {
    std::string name;
    std::string profile;
    float distance; ///< 0: the file has none
    bool far_model;
    float size{};
};

/// {Actors: [{boundingForTraverse, isHasFar, name, profile, traverseDist, zebra}...], Hashes: [...]}
std::vector<u8> MakeActorInfo(const std::vector<Actor>& actors) {
    std::vector<u8> out{'Y', 'B', 2, 0};
    out.resize(16);
    const std::vector<std::string> keys{"Actors",  "Hashes",       "boundingForTraverse", "isHasFar",
                                        "name",    "profile",      "traverseDist",        "zebra"};
    std::vector<std::string> strings;
    std::map<std::string, u32> numbers;
    const auto string = [&](const std::string& text) {
        const auto [at, added] = numbers.emplace(text, static_cast<u32>(strings.size()));
        if (added) strings.push_back(text);
        return at->second;
    };
    for (const Actor& actor : actors) string(actor.name), string(actor.profile);
    Put32(out, 4, AddStrings(out, keys));
    Put32(out, 8, AddStrings(out, strings));
    std::vector<u32> nodes;
    const auto add_float = [&out](u32 key, float value) {
        u32 bits;
        std::memcpy(&bits, &value, 4);
        Add32(out, key | 0xD2U << 24), Add32(out, bits);
    };
    for (std::size_t i = 0; i < actors.size(); ++i) {
        const Actor& actor = actors[i];
        nodes.push_back(static_cast<u32>(out.size()));
        const u32 fields = 4 + (actor.distance != 0) + (actor.size != 0);
        Add32(out, 0xC1 | fields << 8);
        if (actor.size != 0) add_float(2, actor.size);
        Add32(out, 3 | 0xD0U << 24), Add32(out, actor.far_model);
        Add32(out, 4 | 0xA0U << 24), Add32(out, string(actor.name));
        Add32(out, 5 | 0xA0U << 24), Add32(out, string(actor.profile));
        if (actor.distance != 0) add_float(6, actor.distance);
        Add32(out, 7 | 0xD1U << 24), Add32(out, static_cast<u32>(i));
    }
    const auto array = [&out](std::size_t count, u8 type) {
        const u32 node = static_cast<u32>(out.size());
        Add32(out, 0xC0 | static_cast<u32>(count) << 8);
        out.insert(out.end(), count, type);
        Align4(out);
        return node;
    };
    const u32 list = array(actors.size(), 0xC1);
    for (const u32 node : nodes) Add32(out, node);
    const u32 hashes = array(actors.size(), 0xD3);
    for (std::size_t i = 0; i < actors.size(); ++i) Add32(out, static_cast<u32>(i) * 2654435761U);
    Put32(out, 12, static_cast<u32>(out.size()));
    Add32(out, 0xC1 | 2 << 8);
    Add32(out, 0 | 0xC0U << 24), Add32(out, list);
    Add32(out, 1 | 0xC0U << 24), Add32(out, hashes);
    return out;
}

/// Every actor back from the file, with each field checked for order and the last one for the
/// actor it belongs to.
std::vector<Actor> ReadActorInfo(const std::vector<u8>& byml) {
    const auto u32_at = [&byml](std::size_t at) {
        CHECK(at % 4 == 0 && at + 4 <= byml.size());
        u32 value;
        std::memcpy(&value, byml.data() + at, 4);
        return value;
    };
    const auto text = [&](u32 index) {
        const u32 table = u32_at(8);
        CHECK(index < u32_at(table) >> 8);
        return std::string{reinterpret_cast<const char*>(byml.data()) + table +
                           u32_at(table + 4 + std::size_t{index} * 4)};
    };
    const u32 list = u32_at(u32_at(12) + 8);
    const u32 count = u32_at(list) >> 8;
    std::vector<Actor> actors;
    for (u32 i = 0; i < count; ++i) {
        const u32 node = u32_at(list + 4 + (std::size_t{count} + 3) / 4 * 4 + std::size_t{i} * 4);
        CHECK((u32_at(node) & 0xFF) == 0xC1);
        Actor actor{};
        u32 last = 0, owner = ~0U;
        for (u32 field = 0; field < u32_at(node) >> 8; ++field) {
            const u32 head = u32_at(node + 4 + std::size_t{field} * 8);
            const u32 bits = u32_at(node + 8 + std::size_t{field} * 8);
            CHECK((head & 0xFFFFFF) > last);
            last = head & 0xFFFFFF;
            float number;
            std::memcpy(&number, &bits, 4);
            if (last == 2) actor.size = number;
            if (last == 3) actor.far_model = bits != 0;
            if (last == 4) actor.name = text(bits);
            if (last == 5) actor.profile = text(bits);
            if (last == 6) {
                CHECK(head >> 24 == 0xD2);
                actor.distance = number;
            }
            if (last == 7) owner = bits;
        }
        CHECK(owner == i);
        actors.push_back(actor);
    }
    return actors;
}

/// Actor/ActorInfo.product.sbyml among other files and directories.
std::vector<u8> MakeRomFs(const std::vector<u8>& actor_info) {
    std::vector<u8> directories, files;
    const auto add64 = [](std::vector<u8>& out, u64 value) {
        out.resize(out.size() + 8);
        std::memcpy(out.data() + out.size() - 8, &value, 8);
    };
    const auto name = [](std::vector<u8>& out, const std::string& text) {
        Add32(out, 0);
        Add32(out, static_cast<u32>(text.size()));
        out.insert(out.end(), text.begin(), text.end());
        Align4(out);
    };
    const auto directory = [&](u32 sibling, u32 child, u32 file, const std::string& text) {
        const u32 at = static_cast<u32>(directories.size());
        Add32(directories, 0), Add32(directories, sibling), Add32(directories, child);
        Add32(directories, file), name(directories, text);
        return at;
    };
    const auto file = [&](u32 sibling, u64 offset, u64 size, const std::string& text) {
        const u32 at = static_cast<u32>(files.size());
        Add32(files, 0), Add32(files, sibling), add64(files, offset), add64(files, size);
        name(files, text);
        return at;
    };
    constexpr u32 NONE = 0xFFFFFFFF;
    const u32 other = file(NONE, 0, 64, "ActorInfo.product.sbyml"); // in another directory
    const u32 second = file(NONE, 64, actor_info.size(), "ActorInfo.product.sbyml");
    const u32 first = file(second, 0, 64, "AnimSeq.sbyml");
    directory(NONE, 0x18, NONE, ""); // the root
    const u32 effect = directory(0x18 + 0x18 + 8, NONE, other, "Effect");
    const u32 actor = directory(NONE, NONE, first, "Actor");
    CHECK(effect == 0x18 && actor == 0x18 + 0x18 + 8);
    std::vector<u8> out;
    add64(out, 0x50);
    const u64 directory_at = 0x200 + 64 + actor_info.size() + 5;
    add64(out, 0), add64(out, 0), add64(out, directory_at), add64(out, directories.size());
    add64(out, 0), add64(out, 0), add64(out, directory_at + directories.size());
    add64(out, files.size()), add64(out, 0x200);
    out.resize(0x200 + 64, 0xAB);
    out.insert(out.end(), actor_info.begin(), actor_info.end());
    out.resize(directory_at, 0xCD);
    out.insert(out.end(), directories.begin(), directories.end());
    out.insert(out.end(), files.begin(), files.end());
    return out;
}

void TestYaz0() {
    std::mt19937 random{7};
    for (u32 round = 0; round < 400; ++round) {
        std::vector<u8> data(random() % 9000);
        const u32 letters = 1 + random() % (round % 3 == 0 ? 256 : 5);
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = i > 300 && random() % 8 != 0 ? data[i - 1 - random() % 300]
                                                   : static_cast<u8>(random() % letters);
        }
        const auto packed = Yaz0::Compress(data, 64, 1 + round % 5);
        const auto back = Yaz0::Decompress(packed);
        CHECK(back && *back == data);
        // Cut or damaged streams are refused or decode to the promised size, never run past it.
        if (packed.size() > 20) {
            CHECK(!Yaz0::Decompress(std::span{packed}.first(packed.size() - 1)));
            auto damaged = packed;
            damaged[16 + random() % (damaged.size() - 16)] ^= static_cast<u8>(1 + random() % 255);
            if (const auto other = Yaz0::Decompress(damaged)) CHECK(other->size() == data.size());
        }
    }
    const std::vector<u8> zeros(100000);
    CHECK(Yaz0::Compress(zeros).size() < 100000 / 273 * 4);
    CHECK(*Yaz0::Decompress(Yaz0::Compress(zeros)) == zeros);
}

constexpr Settings ONLY_PERCENTS{.percents{200, 120, 150}, .first_pixels{}};

void TestScale() {
    const std::vector<Actor> actors{
        {"a", "Prey", 80.0f, false},          {"b", "Enemy", 100.0f, false},
        {"c", "MapDynamicActive", 60, false}, {"d", "MapConstPassive", 200.0f, true},
        {"e", "Player", 300.0f, false},       {"f", "NPC", 0.0f, false},
        {"g", "Item", 400.0f, false},         {"h", "WeaponBow", 40.0f, false},
        {"i", "Prey", 1000.0f, false},        {"j", "Dragon", 50.0f, false},
        {"k", "Prey", -1.0f, false},
    };
    auto byml = MakeActorInfo(actors);
    const auto original = byml;
    const auto stats = Scale(byml, ONLY_PERCENTS);
    CHECK(stats && stats->actors == actors.size() && stats->changed == 5 && stats->given == 0);
    const std::vector<float> wanted{160, 120, 90, 200, 300, 0, 600, 60, 1000, 50, -1};
    const auto read = ReadActorInfo(byml);
    for (std::size_t i = 0; i < wanted.size(); ++i) CHECK(read[i].distance == wanted[i]);
    CHECK(byml.size() == original.size());
    CHECK(stats->profiles.at("Prey").actors == 3 && stats->profiles.at("Prey").changed == 1);
    CHECK(stats->profiles.at("MapConstPassive").with_far_model == 1);
    CHECK(stats->profiles.at("Item").example == "g");
    CHECK(KindOf("Animal_Deer_A", "Unheard") == Kind::Animal);
    CHECK(KindOf("FldObj_Rock_A_01", "Unheard") == Kind::Object);
    CHECK(KindOf("Animal_X", "Dragon") == Kind::Other);
    CHECK(KindOf("Enemy_SiteBoss_Bow", "SiteBoss") == Kind::Other);
    CHECK(KindOf("", "") == Kind::Other);
    // Off: the same bytes. Damaged: refused, never read outside.
    auto same = original;
    CHECK(Scale(same, Settings{})->changed == 0 && same == original);
}

constexpr Settings SIZES{.percents{170, 115, 120}, .first_pixels{10, 12, 16}};

void TestSizes() {
    const std::vector<Actor> actors{
        {"Animal_Boar_A", "Prey", 80, false, 1.55f},            // 80 is tall: 180
        {"Animal_Fox_A", "Prey", 0, false, 0.93f},              // none: at least 150
        {"Animal_Fish_A", "CapturedActor", 0, false, 0.57f},    // left alone
        {"Animal_Elk_A", "Prey", 80, false, 4.75f},             // the most for its kind
        {"Enemy_Bokoblin_Junior", "Enemy", 150, false, 2.26f},  // 218
        {"Enemy_Golem_WeakPoint", "Enemy", 0, false, 2.8f},     // part of another
        {"FldObj_EnemyLookout_C_07", "MapConstPassive", 300, false, 3.3f},
        {"Obj_TreeApple_A_L_01", "MapDynamicPassive", 150, false, 11.6f}, // only the percent
        {"Obj_Plant_HopBush_A_01", "MapDynamicPassive", 100, false, 2.66f},
        {"Obj_FlowerFluff_A_01", "MapDynamicPassive", 0, false, 1.2f}, // the game gives it 64
        {"Obj_RockSnow_A_02", "MapDynamicPassive", 0, false, 3.0f},
        {"FldObj_CliffWhiteWall_B_09_Far", "MapConstPassive", 0, false, 67.7f},
        {"FldObj_RockBeach_A_L_01", "MapConstPassive", 570, true, 17.0f},
        {"Npc_Road_001", "NPC", 0, false, 1.8f},
        {"Area_X", "Area", 0, false, 1.8f},
        {"Animal_LittleBird_B", "Prey", 0, false, 0.3f},              // 56, a third more
        {"Obj_BigRock_A", "MapConstPassive", 0, false, 6.2f},         // 112, no more than twice
        {"Obj_TreeConiferous_A_01", "MapConstPassive", 0, false, 9.0f}, // left alone
        {"Enemy_Chuchu_Middle", "Enemy", 0, false, 3.9f},             // 154: its size asks for more
    };
    const std::vector<float> wanted{179.49f, 150,    0,      300, 218.08f, 0, 500, 180,
                                    192.52f, 86.85f, 217.1f, 0,   570,     208.4f, 0,
                                    72.8f,   224,    0,      260};
    auto byml = MakeActorInfo(actors);
    const std::size_t before = byml.size();
    const auto stats = Scale(byml, SIZES);
    CHECK(stats && stats->changed == 6 && stats->given == 7);
    const auto read = ReadActorInfo(byml);
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        if (std::abs(read[i].distance - wanted[i]) > 0.1f) {
            std::printf("%s: %f\n", read[i].name.c_str(), read[i].distance);
        }
        CHECK(std::abs(read[i].distance - wanted[i]) <= 0.1f);
        CHECK(read[i].name == actors[i].name && read[i].profile == actors[i].profile);
        CHECK(read[i].size == actors[i].size && read[i].far_model == actors[i].far_model);
    }
    CHECK(byml.size() <= before + 7 * 60 + 4);
}

void TestGameDistance() {
    CHECK(GameDistance("Animal_A", 0.2f) == 56.0f && GameDistance("Animal_A", 1.9f) == 64.0f);
    CHECK(std::abs(GameDistance("Obj_NPC_A", 2.0f) - 50.4f) < 0.01f);
    CHECK(GameDistance("Obj_A", 14.0f) == 280.0f && GameDistance("Obj_A", 900.0f) == 280.0f);
    CHECK(GameDistance("Enemy_A", 0.0f) == 80.0f && GameDistance("Enemy_A", 29.0f) == 1600.0f);
    // Whatever the size, never shorter than the game's own.
    for (const Kind kind : {Kind::Animal, Kind::Enemy, Kind::Object}) {
        for (u32 size = 1; size < 700; ++size) {
            for (const char* const name : {"Obj_A", "Enemy_A"}) {
                const float metres = static_cast<float>(size) / 10.0f;
                const auto given = MissingDistance(kind, name, "Item", metres, SIZES);
                CHECK(!given || (*given > GameDistance(name, metres) &&
                                 *given <= FarthestOf(kind)));
            }
        }
    }
}

/// Many actors at random: nothing but distances changes, and none gets shorter.
void TestMoves() {
    std::mt19937 random{23};
    const std::array<const char*, 6> profiles{"Prey", "Enemy", "NPC", "Item", "Area", "GelEnemy"};
    for (u32 round = 0; round < 200; ++round) {
        std::vector<Actor> actors(random() % 400);
        for (std::size_t i = 0; i < actors.size(); ++i) {
            actors[i] = {"Obj_" + std::to_string(i), profiles[random() % profiles.size()],
                         random() % 2 != 0 ? static_cast<float>(random() % 600) : 0.0f,
                         random() % 4 == 0, static_cast<float>(random() % 60) / 10.0f};
        }
        auto byml = MakeActorInfo(actors);
        const std::size_t before = byml.size();
        const auto stats = Scale(byml, SIZES);
        CHECK(stats);
        const auto read = ReadActorInfo(byml);
        CHECK(read.size() == actors.size());
        u32 given = 0, changed = 0;
        for (std::size_t i = 0; i < actors.size(); ++i) {
            CHECK(read[i].name == actors[i].name && read[i].profile == actors[i].profile &&
                  read[i].size == actors[i].size && read[i].far_model == actors[i].far_model);
            CHECK(read[i].distance >= actors[i].distance);
            given += actors[i].distance == 0 && read[i].distance != 0;
            changed += actors[i].distance != 0 && read[i].distance != actors[i].distance;
        }
        CHECK(given == stats->given && changed == stats->changed);
        CHECK(byml.size() <= before + 4 + 60 * std::size_t{given});
    }
}

void TestDamaged() {
    const std::vector<Actor> actors{
        {"Animal_A", "Prey", 80, false, 1.5f}, {"Animal_B", "Prey", 0, false, 1.5f},
        {"Animal_C", "Prey", 0, false, 2.5f},  {"Enemy_D", "Enemy", 150, true, 2.0f},
        {"Obj_E", "Item", 0, false, 3.5f},
    };
    const auto original = MakeActorInfo(actors);
    std::mt19937 random{11};
    for (u32 round = 0; round < 60000; ++round) {
        auto damaged = original;
        damaged.resize(random() % 4 == 0 ? random() % (damaged.size() + 1) : damaged.size());
        for (u32 times = random() % 4; times != 0 && !damaged.empty(); --times) {
            damaged[random() % damaged.size()] = static_cast<u8>(random());
        }
        const auto before = damaged;
        if (!Scale(damaged, SIZES)) CHECK(damaged == before);
    }
}

void TestParse() {
    CHECK(Parse("170,120,130", 100, 300) == PerKind{170, 120, 130});
    CHECK(Parse("10,12,16", MIN_PIXELS, MAX_PIXELS) == PerKind{10, 12, 16});
    CHECK(!Settings{}.Any() && ONLY_PERCENTS.Any() && SIZES.Any());
    CHECK((Settings{.percents{100, 100, 100}, .first_pixels{10, 10, 10}}).Any());
    for (const char* bad : {"", "150", "150,150", "150,150,", "99,100,100", "100,301,100",
                            "150,150,150,", "150,150,150 ", "a,b,c", "150;150;150"}) {
        CHECK(!Parse(bad, 100, 300));
    }
}

void TestRomFs(std::size_t new_size) {
    std::vector<u8> stored(777);
    for (std::size_t i = 0; i < stored.size(); ++i) stored[i] = static_cast<u8>(i * 31);
    const auto romfs = MakeRomFs(stored);
    const auto reader = [](const std::vector<u8>& bytes) {
        return [&bytes](void* out, std::size_t length, u64 offset) -> std::size_t {
            if (offset >= bytes.size()) return 0;
            length = (std::min)(length, bytes.size() - static_cast<std::size_t>(offset));
            std::memcpy(out, bytes.data() + offset, length);
            return length;
        };
    };
    const auto file = FindFile(reader(romfs), "Actor", "ActorInfo.product.sbyml");
    CHECK(file && file->offset == 0x200 + 64 && file->size == stored.size());
    CHECK(!FindFile(reader(romfs), "Actor", "Missing.sbyml"));
    CHECK(!FindFile(reader(romfs), "Missing", "ActorInfo.product.sbyml"));
    std::vector<u8> replacement(new_size);
    for (std::size_t i = 0; i < new_size; ++i) replacement[i] = static_cast<u8>(i * 7 + 1);
    const auto overlays = Replace(*file, romfs.size(), replacement);
    // What the game would see, put together from reads of every size.
    std::vector<u8> seen = romfs;
    if (overlays.size() == 2) seen.resize(overlays[1].offset + overlays[1].bytes.size());
    std::vector<u8> whole = seen;
    Apply(overlays, whole.data(), whole.size(), 0);
    std::mt19937 random{3};
    for (std::size_t at = 0; at < seen.size();) {
        const std::size_t length = (std::min)(seen.size() - at, std::size_t{1 + random() % 400});
        Apply(overlays, seen.data() + at, length, at);
        at += length;
    }
    CHECK(seen == whole);
    const auto moved = FindFile(reader(seen), "Actor", "ActorInfo.product.sbyml");
    CHECK(moved && moved->size == (std::max)(new_size, new_size <= 777 ? stored.size() : 0));
    CHECK(std::equal(replacement.begin(), replacement.end(), seen.begin() + moved->offset));
    // The other files are untouched.
    CHECK(std::equal(romfs.begin(), romfs.begin() + file->offset, seen.begin()));
}

void Measure(const char* path) {
    std::vector<Actor> actors;
    if (path) {
        std::ifstream file{path};
        for (std::string line; std::getline(file, line);) {
            Actor actor;
            std::istringstream fields{line};
            fields >> actor.name >> actor.profile >> actor.distance >> actor.size >>
                actor.far_model;
            CHECK(fields);
            actors.push_back(actor);
        }
    } else {
        std::mt19937 random{5};
        const std::vector<std::string> profiles{"Prey", "Enemy", "MapDynamicActive", "Item",
                                                "NPC",  "Area",  "WeaponSmallSword"};
        for (u32 i = 0; i < 60000; ++i) {
            actors.push_back({"Actor_" + std::to_string(i * 7919 % 100003),
                              profiles[random() % profiles.size()],
                              static_cast<float>(20 + random() % 40 * 10), random() % 5 == 0,
                              static_cast<float>(random() % 50) / 7.0f});
        }
    }
    auto byml = MakeActorInfo(actors);
    const std::size_t size_before = byml.size();
    const auto before = Yaz0::Compress(byml);
    const auto stats = Scale(byml, SIZES);
    CHECK(stats);
    const auto start = std::chrono::steady_clock::now();
    const auto after = Yaz0::Compress(byml);
    const auto middle = std::chrono::steady_clock::now();
    CHECK(*Yaz0::Decompress(after) == byml);
    const auto end = std::chrono::steady_clock::now();
    const auto ms = [](auto a, auto b) {
        return static_cast<int>(std::chrono::duration<double, std::milli>(b - a).count());
    };
    const auto read = ReadActorInfo(byml);
    if (path) {
        for (std::size_t i = 0; i < actors.size(); ++i) {
            if (read[i].distance != actors[i].distance) {
                std::printf("%s %s %g -> %g (%g m)\n", actors[i].name.c_str(),
                            actors[i].profile.c_str(), actors[i].distance, read[i].distance,
                            actors[i].size);
            }
        }
    }
    std::printf("%u actors, %u changed, %u given; %zu -> %zu bytes, compressed %zu -> %zu; %d ms to "
                "compress, %d to read back\n",
                stats->actors, stats->changed, stats->given, size_before, byml.size(),
                before.size(), after.size(), ms(start, middle), ms(middle, end));
}

} // Anonymous namespace

int main(int argc, char** argv) {
    TestYaz0();
    TestScale();
    TestSizes();
    TestGameDistance();
    TestMoves();
    TestDamaged();
    TestParse();
    TestRomFs(500);
    TestRomFs(777);
    TestRomFs(5000);
    Measure(argc > 1 ? argv[1] : nullptr);
    std::puts("PASS");
}
