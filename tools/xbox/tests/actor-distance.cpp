// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Yaz0 there and back, the actor distances of a made-up ActorInfo and RomFS, and reads over the
// overlays that serve them.
// clang++ -std=c++20 -O2 -pthread -I src tools/xbox/tests/actor-distance.cpp && ./a.out

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>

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
    std::string profile;
    float distance;
    bool far_model;
};

/// {Actors: [{isHasFar, name, profile, traverseDist}...], Hashes: [...]}
std::vector<u8> MakeActorInfo(const std::vector<Actor>& actors) {
    std::vector<u8> out{'Y', 'B', 2, 0};
    out.resize(16);
    const std::vector<std::string> keys{"Actors", "Hashes",  "isHasFar",
                                        "name",   "profile", "traverseDist"};
    std::vector<std::string> strings;
    const auto string = [&strings](const std::string& text) {
        const auto found = std::find(strings.begin(), strings.end(), text);
        if (found != strings.end()) return static_cast<u32>(found - strings.begin());
        strings.push_back(text);
        return static_cast<u32>(strings.size() - 1);
    };
    for (std::size_t i = 0; i < actors.size(); ++i) {
        string("Actor_" + std::to_string(i * 7919 % 100003));
        string(actors[i].profile);
    }
    Put32(out, 4, AddStrings(out, keys));
    Put32(out, 8, AddStrings(out, strings));
    std::vector<u32> nodes;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        nodes.push_back(static_cast<u32>(out.size()));
        Add32(out, 0xC1 | 4 << 8);
        Add32(out, 2 | 0xD0U << 24), Add32(out, actors[i].far_model);
        const std::string name = "Actor_" + std::to_string(i * 7919 % 100003);
        Add32(out, 3 | 0xA0U << 24), Add32(out, string(name));
        Add32(out, 4 | 0xA0U << 24), Add32(out, string(actors[i].profile));
        u32 bits;
        std::memcpy(&bits, &actors[i].distance, 4);
        Add32(out, 5 | 0xD2U << 24), Add32(out, bits);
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

std::vector<float> Distances(std::vector<u8> byml, std::size_t count) {
    std::vector<float> found;
    // Each actor is 36 bytes here, its distance the last 4, and they come before the arrays.
    u32 root, list;
    std::memcpy(&root, byml.data() + 12, 4);
    std::memcpy(&list, byml.data() + root + 8, 4);
    for (std::size_t i = 0; i < count; ++i) {
        float value;
        std::memcpy(&value, byml.data() + list - (count - i) * 36 + 32, 4);
        found.push_back(value);
    }
    return found;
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

void TestScale() {
    const std::vector<Actor> actors{
        {"Prey", 80.0f, false},          {"Enemy", 100.0f, false},
        {"MapDynamicActive", 60, false}, {"MapConstPassive", 200.0f, true},
        {"Player", 300.0f, false},       {"NPC", 0.0f, false},
        {"Item", 400.0f, false},         {"WeaponBow", 40.0f, false},
        {"Prey", 1000.0f, false},        {"Dragon", 50.0f, false},
        {"Prey", -1.0f, false},
    };
    auto byml = MakeActorInfo(actors);
    const auto original = byml;
    const auto stats = Scale(byml, Percents{.animals = 200, .enemies = 120, .objects = 150});
    CHECK(stats && stats->actors == actors.size() && stats->changed == 5);
    const std::vector<float> wanted{160, 120, 90, 200, 300, 0, 600, 60, 1000, 50, -1};
    CHECK(Distances(byml, actors.size()) == wanted);
    CHECK(byml.size() == original.size());
    CHECK(stats->profiles.at("Prey").actors == 3 && stats->profiles.at("Prey").changed == 1);
    CHECK(stats->profiles.at("MapConstPassive").with_far_model == 1);
    CHECK(stats->profiles.at("Item").example.starts_with("Actor_"));
    CHECK(KindOf("Animal_Deer_A", "Unheard") == Kind::Animal);
    CHECK(KindOf("FldObj_Rock_A_01", "Unheard") == Kind::Object);
    CHECK(KindOf("Animal_X", "Dragon") == Kind::Other);
    CHECK(KindOf("Enemy_SiteBoss_Bow", "SiteBoss") == Kind::Other);
    CHECK(KindOf("", "") == Kind::Other);
    // Off: the same bytes. Damaged: refused, never read outside.
    auto same = original;
    CHECK(Scale(same, Percents{})->changed == 0 && same == original);
    std::mt19937 random{11};
    for (u32 round = 0; round < 20000; ++round) {
        auto damaged = original;
        damaged.resize(random() % 4 == 0 ? random() % (damaged.size() + 1) : damaged.size());
        for (u32 times = random() % 4; times != 0 && !damaged.empty(); --times) {
            damaged[random() % damaged.size()] = static_cast<u8>(random());
        }
        const auto before = damaged;
        if (!Scale(damaged, Percents{150, 150, 150})) CHECK(damaged == before);
    }
}

void TestParse() {
    CHECK(Parse("170,120,130") == Percents{170, 120, 130});
    CHECK(Parse("100,100,100") && !Parse("100,100,100")->Any());
    for (const char* bad : {"", "150", "150,150", "150,150,", "99,100,100", "100,301,100",
                            "150,150,150,", "150,150,150 ", "a,b,c", "150;150;150"}) {
        CHECK(!Parse(bad));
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

void Measure() {
    std::mt19937 random{5};
    const std::vector<std::string> profiles{"Prey", "Enemy", "MapDynamicActive", "MapConstPassive",
                                            "Item", "NPC",   "WeaponSmallSword", "Area"};
    std::vector<Actor> actors;
    for (u32 i = 0; i < 60000; ++i) {
        actors.push_back({profiles[random() % profiles.size()],
                          static_cast<float>(20 + random() % 40 * 10), random() % 5 == 0});
    }
    auto byml = MakeActorInfo(actors);
    const auto before = Yaz0::Compress(byml);
    CHECK(Scale(byml, Percents{170, 120, 130}));
    const auto start = std::chrono::steady_clock::now();
    const auto after = Yaz0::Compress(byml);
    const auto middle = std::chrono::steady_clock::now();
    CHECK(*Yaz0::Decompress(after) == byml);
    const auto end = std::chrono::steady_clock::now();
    const auto ms = [](auto a, auto b) {
        return static_cast<int>(std::chrono::duration<double, std::milli>(b - a).count());
    };
    std::printf("%zu bytes: %zu compressed before, %zu after; %d ms to compress, %d to read back\n",
                byml.size(), before.size(), after.size(), ms(start, middle), ms(middle, end));
}

} // Anonymous namespace

int main() {
    TestYaz0();
    TestScale();
    TestParse();
    TestRomFs(500);
    TestRomFs(777);
    TestRomFs(5000);
    Measure();
    std::puts("PASS");
}
