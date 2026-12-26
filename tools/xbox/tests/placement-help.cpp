// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Placement help on a game's memory made here: the height limit goes from the chosen kinds only,
// a town's sphere grows only when it alone holds something back and gives way again, distances
// follow the kind, and nothing is written while the game has not built its map.
// g++ -std=c++20 -I src tools/xbox/tests/placement-help.cpp && ./a.out
#include "core/placement_help.h"
#include <iostream>
#include <stdexcept>
using namespace Core::Placement;
namespace {
void Expect(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
struct Game {
    static constexpr u64 IMAGE = 0x80000000, HEAP = 0x2100000000;
    static constexpr u64 MANAGER = HEAP, OBJECTS = HEAP + 0x1000, AREAS = HEAP + 0x300000,
                         LIST = HEAP + 0x400000, GROUPS = HEAP + 0x2F0000, ACTOR = HEAP + 0x2F1000,
                         STATE = HEAP + 0x2F2000, DETAIL = HEAP + 0x2F3000;
    std::vector<u8> heap = std::vector<u8>(0x400000 + 20000 * Layout::OBJECT_BYTES);
    u64 manager{};
    u32 writes{};
    std::vector<std::string> log;
    template <typename T> T& Ref(u64 address) { return *reinterpret_cast<T*>(&heap[address - HEAP]); }
    GameMemory Access() {
        return {[this](u64 a, void* out, std::size_t n) {
                    if (a == IMAGE + Layout::MANAGER_POINTER) {
                        std::memcpy(out, &manager, n);
                        return true;
                    }
                    if (a == IMAGE + Layout::DETAIL_POINTER && manager != 0) {
                        const u64 detail = DETAIL;
                        std::memcpy(out, &detail, n);
                        return true;
                    }
                    if (a < HEAP || a + n > HEAP + heap.size()) return false;
                    std::memcpy(out, &heap[a - HEAP], n);
                    return true;
                },
                [this](u64 a, u32 value, u32 expected) {
                    if (a < HEAP || a + 4 > HEAP + heap.size() || Ref<u32>(a) != expected) return false;
                    ++writes;
                    Ref<u32>(a) = value;
                    return true;
                }};
    }
    u64 Kind(u32 i) { return OBJECTS + Layout::KINDS + u64{i} * Layout::KIND_BYTES; }
    void SetKind(u32 i, const char* name, f32 distance, u32 flags) {
        Ref<u32>(Kind(i)) = flags;
        Ref<f32>(Kind(i) + Layout::KIND_DISTANCE) = distance;
        std::strcpy(&Ref<char>(Kind(i) + Layout::KIND_NAME), name);
    }
    u64 Thing(u32 i) { return LIST + u64{i} * Layout::OBJECT_BYTES; }
    void SetThing(u32 i, u16 kind, Point at, f32 distance) {
        Ref<u16>(Thing(i) + Layout::OBJECT_KIND) = kind;
        Ref<Point>(Thing(i) + Layout::OBJECT_POSITION) = at;
        Ref<f32>(Thing(i) + Layout::OBJECT_DISTANCE) = distance;
    }
    void Player(Point at) {
        Ref<Point>(MANAGER + Layout::MANAGER_PLAYER) = at;
        Ref<Point>(AREAS + Layout::AREAS_PLAYER) = at;
    }
    f32& Radius(u32 town) { return Ref<Town>(AREAS + Layout::AREAS_TOWNS + town * sizeof(Town)).radius; }
    void Build() {
        manager = MANAGER;
        Ref<u64>(MANAGER + Layout::MANAGER_OBJECTS) = OBJECTS;
        Ref<u64>(OBJECTS + Layout::OBJECTS_AREAS) = AREAS;
        Ref<u64>(OBJECTS + Layout::OBJECTS_GROUPS) = GROUPS;
        Ref<Group>(GROUPS + 8 + 3 * sizeof(Group)) = Group{20000, 0, LIST, 9, 0, 0};
        for (u32 i = 0; i < 20000; ++i) Ref<u16>(Thing(i) + Layout::OBJECT_KIND) = 0xFFFF;
        for (u32 i = 0; i < 8; ++i) SetThing(i, 5, {3000.0f, 200.0f, 2000.0f + i}, 100.0f);
        SetKind(5, "TwnObj_Fence", 100.0f, Layout::LIMIT_HEIGHT | 3);
        SetKind(4000, "Animal_Cow_A", 215.0f, Layout::LIMIT_HEIGHT | 0x12);
        Ref<u32>(Kind(4000) + 4) = 0x8000E1;
        Ref<f32>(DETAIL + Layout::DETAIL_FACTOR) = 0.62f;
        SetThing(9000, 4000, {3609.0f, 282.0f, 2025.0f}, 150.0f);
        Ref<Town>(AREAS + Layout::AREAS_TOWNS) = {{3300.0f, 230.0f, 2100.0f}, 330.0f};
        Ref<s32>(AREAS + Layout::AREAS_ACTIVE_TOWN) = -1;
        Player({3770.0f, 357.0f, 2102.0f});
    }
    bool Said(const char* text) const {
        for (const auto& line : log) if (line.find(text) != std::string::npos) return true;
        return false;
    }
};
} // namespace
int main() try {
    Expect(Helper::Parse("Animal_,Enemy_")->size() == 2, "two names");
    Expect(!Helper::Parse("") && !Helper::Parse("Animal_,") && !Helper::Parse("An"), "bad texts");

    Game game;
    Helper helper{game.Access(), Game::IMAGE, *Helper::Parse("Animal_"),
                  [&](const std::string& text) { game.log.push_back(text); }};
    for (int i = 0; i < 50; ++i) helper.Tick();
    Expect(game.writes == 0 && game.log.empty(), "no map yet, nothing done");

    game.Build();
    for (int i = 0; i < 40; ++i) helper.Tick();
    Expect(game.Ref<u32>(game.Kind(4000)) == 0x12, "the height limit goes from an animal");
    Expect(game.Ref<u32>(game.Kind(5)) == (Layout::LIMIT_HEIGHT | 3), "and stays on the rest");
    Expect(game.Ref<f32>(game.Thing(9000) + Layout::OBJECT_DISTANCE) == 215.0f,
           "an object takes the distance of its kind");
    Expect(game.Said("its limit in height: taken away, by size: taken away") &&
               game.Said("1 lists of objects of the map: 9/20000"), "and it is said");
    Expect(game.Ref<u32>(game.Kind(4000) + 4) == 0x8000C1, "the limit by size goes too");
    Expect(game.Said("distances x 0.620"), "the factor of the distances");
    for (int i = 0; i < 40; ++i) helper.Tick();
    const f32 wide = game.Radius(0);
    Expect(wide > 480.0f && wide < 330.0f + 220.0f, "the town that holds it back is widened");
    Expect(game.Said("town 0 held back"), "that too");

    // The game creates it: said once, with where the player was.
    game.Ref<s32>(Game::AREAS + Layout::AREAS_ACTIVE_TOWN) = 0;
    game.Ref<u64>(game.Thing(9000) + Layout::OBJECT_ACTOR) = Game::ACTOR;
    game.Ref<u64>(Game::ACTOR + 0x558) = Game::STATE;
    game.Ref<u64>(Game::STATE + Layout::STATE_ACTOR) = Game::ACTOR;
    game.Ref<u32>(Game::STATE + Layout::STATE_TYPE) = 3;
    game.Ref<u32>(Game::STATE + 8) = 0xABCD0123;
    for (int i = 0; i < 60; ++i) helper.Tick();
    Expect(game.Said("Animal_Cow_A at 3609 282 2025 created: player 178 m across, 75 m above"),
           "how far away it was created");
    Expect(game.Said("1 within their distance, 1 created"), "the summary counts it");
    Expect(game.Said("Animal_Cow_A, 194 m away") && game.Said("state abcd0123"),
           "and the state it is drawn by");

    // The kind built again, limited again.
    game.Ref<u32>(game.Kind(4000)) |= Layout::LIMIT_HEIGHT;
    for (int i = 0; i < 25; ++i) helper.Tick();
    Expect(game.Ref<u32>(game.Kind(4000)) == 0x12, "taken away again");

    // Far away: the sphere is the game's own again, and nothing else is written.
    game.Player({5000.0f, 100.0f, 2100.0f});
    for (int i = 0; i < 5; ++i) helper.Tick();
    Expect(game.Radius(0) == 330.0f, "the town's own radius comes back");
    const u32 writes = game.writes;
    for (int i = 0; i < 600; ++i) helper.Tick();
    Expect(game.writes == writes, "and it rests");

    // The game goes back to its title: the pointers go, and come back elsewhere or empty.
    game.manager = 0;
    for (int i = 0; i < 20; ++i) helper.Tick();
    Expect(game.writes == writes, "no map, no writes");
    std::cout << "placement help: PASS (" << game.log.size() << " lines)\n";
    for (const auto& line : game.log) std::cout << "  " << line << '\n';
} catch (const std::exception& e) {
    std::cerr << "placement help: " << e.what() << '\n';
    return 1;
}
