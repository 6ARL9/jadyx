// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The waking distance on a map made here: only the actors of the kinds asked for change, once each,
// whatever the game does with them meanwhile, and nothing is written anywhere else.
// g++ -std=c++20 -I src tools/xbox/tests/wake-distance.cpp && ./a.out
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <iostream>
#include <random>
#include <set>
#include <string_view>
#include "core/wake_distance.h"
using namespace Core::Placement;
namespace {
struct Game {
    static constexpr u64 IMAGE = 0x80000000, HEAP = 0x2100000000;
    static constexpr u64 MANAGER = HEAP, KINDS = HEAP + 0x1000, GROUPS = HEAP + 0x800;
    static constexpr u64 PLACES = KINDS + 0x1000 + Layout::KINDS + u64{Layout::NUM_KINDS} * Layout::KIND_BYTES;
    static constexpr u32 NUM_PLACES = 9000; // more than are read at once
    static constexpr u64 ACTORS = PLACES + u64{NUM_PLACES} * Layout::OBJECT_BYTES;
    static constexpr u32 NUM_ACTORS = 64;
    static constexpr u64 ACTOR_BYTES = 0x900;
    std::vector<u8> heap = std::vector<u8>(ACTORS - HEAP + NUM_ACTORS * ACTOR_BYTES);
    bool loaded{};
    std::set<u64> written;
    template <typename T> T& Ref(u64 address) { return *reinterpret_cast<T*>(&heap.at(address - HEAP)); }
    Game() {
        Ref<u64>(MANAGER + Layout::MANAGER_OBJECTS) = KINDS;
        Ref<Point>(MANAGER + Layout::MANAGER_PLAYER) = {100, 0, 100};
        Ref<u64>(KINDS + Layout::OBJECTS_GROUPS) = GROUPS;
        // Two lists over the same array, and one that is not there.
        Ref<Group>(GROUPS + 8) = {4000, 0, PLACES, 4000, 0, 0};
        Ref<Group>(GROUPS + 8 + sizeof(Group)) = {static_cast<s32>(NUM_PLACES - 4000), 0, PLACES + 4000 * Layout::OBJECT_BYTES, 1, 0, 0};
        Ref<Group>(GROUPS + 8 + 2 * sizeof(Group)) = {-1, 0, 0, 0, 0, 0};
        for (u32 i = 0; i < NUM_PLACES; ++i) Ref<u16>(Place(i) + Layout::OBJECT_KIND) = 0xFFFF;
    }
    u64 Place(u32 i) { return PLACES + u64{i} * Layout::OBJECT_BYTES; }
    u64 Actor(u32 i) { return ACTORS + u64{i} * ACTOR_BYTES; }
    void Kind(u32 i, const char* name) {
        std::strcpy(&Ref<char>(KINDS + Layout::KINDS + u64{i} * Layout::KIND_BYTES + Layout::KIND_NAME), name);
    }
    void Put(u32 place, u16 kind, f32 x) {
        Ref<u16>(Place(place) + Layout::OBJECT_KIND) = kind;
        Ref<Point>(Place(place) + Layout::OBJECT_POSITION) = {x, 5, 100};
    }
    void Create(u32 place, u32 actor, f32 metres, f32 scale = 0.5f) {
        Ref<u64>(Actor(actor) + 0x7C8) = Place(place);
        Squared(actor) = metres * metres;
        Ref<f32>(Actor(actor) + 0x714) = scale;
        Ref<u64>(Place(place) + Layout::OBJECT_ACTOR) = Actor(actor);
    }
    f32& Squared(u32 actor) { return Ref<f32>(Actor(actor) + 0x424); }
    GameMemory Access() {
        return {[this](u64 a, void* out, std::size_t n) {
                    if (a == IMAGE + Layout::MANAGER_POINTER) {
                        const u64 manager = loaded ? MANAGER : 0;
                        std::memcpy(out, &manager, n);
                        return true;
                    }
                    if (a < HEAP || a + n > HEAP + heap.size()) return false;
                    std::memcpy(out, &heap[a - HEAP], n);
                    return true;
                },
                [this](u64 a, u32 value, u32 expected) {
                    if (a < HEAP || a + 4 > HEAP + heap.size() || Ref<u32>(a) != expected) return false;
                    written.insert(a);
                    Ref<u32>(a) = value;
                    return true;
                }};
    }
};
void Some(WakeDistance& wake, u32 ticks = 120) {
    for (u32 i = 0; i < ticks; ++i) wake.Tick();
}
bool Is(f32 squared, f32 metres) { return std::abs(std::sqrt(squared) - metres) < 0.01f; }
} // namespace
int main() {
    using Rules = std::vector<WakeRule>;
    assert((WakeDistance::Parse("Enemy_:150,Animal_:120") == Rules{{"Enemy_", 150}, {"Animal_", 120}}));
    for (const char* bad : {"", "Enemy_", "Enemy_:", "Enemy_:99", "Enemy_:301", "Enemy_:150,", ",Enemy_:150",
                            "Ene:150", "Enemy_:15x", "Enemy_:150 ", "Enemy_:150;Animal_:150"})
        assert(!WakeDistance::Parse(bad));
    Game game;
    std::vector<std::string> log;
    WakeDistance wake{game.Access(), Game::IMAGE, *WakeDistance::Parse("Enemy_:125,Animal_:150"),
                      [&](const std::string& line) { log.push_back(line); }};
    Some(wake);
    assert(game.written.empty()); // no map yet
    game.loaded = true;
    Some(wake);
    assert(game.written.empty());
    game.Kind(7, "Enemy_Bokoblin_Junior");
    game.Kind(8, "Animal_Sheep_A");
    game.Kind(9, "Weapon_Sword_001");
    game.Kind(5999, "Enemy_Dragon_Fire");
    game.Put(3, 7, 150);
    game.Put(5000, 8, 60);
    game.Put(8999, 9, 100);
    game.Put(10, 5999, 90);
    game.Put(11, 7, 100 + 900); // far away
    Some(wake);
    assert(game.written.empty()); // nothing is created
    game.Create(3, 0, 100);
    game.Create(5000, 1, 80, 0.6f);
    game.Create(8999, 2, 60);
    game.Create(10, 3, 500);
    game.Create(11, 4, 100);
    Some(wake, 2);
    assert(Is(game.Squared(0), 125) && Is(game.Squared(1), 120)); // within two tenths of a second
    assert(Is(game.Squared(2), 60) && Is(game.Squared(3), 500) && Is(game.Squared(4), 100));
    Some(wake);
    assert(Is(game.Squared(0), 125) && Is(game.Squared(1), 120) && game.written.size() == 2);
    const auto said = [&](std::string_view text) { return std::count(log.begin(), log.end(), text); };
    assert(said("Enemy_Bokoblin_Junior wakes at 50 m (100 x 0.50), now 62") == 1);
    assert(said("Animal_Sheep_A wakes at 48 m (80 x 0.60), now 72") == 1);
    // The actor goes and another takes its memory, with the same number: that one is new.
    game.Ref<u64>(game.Place(3) + Layout::OBJECT_ACTOR) = 0;
    game.Squared(0) = 7.0f;
    Some(wake, 3);
    assert(game.Squared(0) == 7.0f);
    game.Create(3, 0, 100);
    Some(wake, 3);
    assert(Is(game.Squared(0), 125));
    // The game writes its own number again: it counts, and is not made larger twice.
    game.Squared(1) = 80 * 80;
    Some(wake, 3);
    assert(Is(game.Squared(1), 120));
    // Up to the most, and never less than the game's.
    game.Create(5000, 1, 190);
    Some(wake, 3);
    assert(Is(game.Squared(1), WakeDistance::MOST_M));
    // An actor that is not of that place, or no memory at all.
    game.Create(5000, 1, 80);
    game.Ref<u64>(game.Actor(1) + 0x7C8) = game.Place(17);
    Some(wake, 3);
    assert(Is(game.Squared(1), 80));
    game.Ref<u64>(game.Place(5000) + Layout::OBJECT_ACTOR) = 0x7000000000;
    Some(wake, 3);
    // The player walks to the far one, which was created long ago.
    game.Ref<Point>(Game::MANAGER + Layout::MANAGER_PLAYER) = {990, 0, 100};
    Some(wake);
    assert(Is(game.Squared(4), 125));

    // A map where anything happens: never a write but to a creature's distance, never one beyond what
    // was asked for.
    std::mt19937 random{5};
    std::array<f32, Game::NUM_ACTORS> own{};
    std::array<s32, Game::NUM_ACTORS> at{};
    at.fill(-1);
    game.written.clear();
    game.Ref<Point>(Game::MANAGER + Layout::MANAGER_PLAYER) = {100, 0, 100};
    for (u32 i = 0; i < Game::NUM_PLACES; ++i) {
        game.Ref<u64>(game.Place(i) + Layout::OBJECT_ACTOR) = 0;
        game.Put(i, random() % 3 == 0 ? static_cast<u16>(7 + random() % 3) : 0xFFFF, static_cast<f32>(random() % 500));
    }
    for (u32 step = 0; step < 4000; ++step) {
        const u32 actor = random() % Game::NUM_ACTORS;
        if (at[actor] >= 0) {
            game.Ref<u64>(game.Place(at[actor]) + Layout::OBJECT_ACTOR) = 0;
            at[actor] = -1;
        }
        const u32 place = random() % Game::NUM_PLACES;
        if (game.Ref<u64>(game.Place(place) + Layout::OBJECT_ACTOR) == 0) {
            own[actor] = 20.0f + static_cast<f32>(random() % 100);
            game.Create(place, actor, own[actor]);
            at[actor] = static_cast<s32>(place);
        }
        wake.Tick();
        for (u32 i = 0; i < Game::NUM_ACTORS; ++i) {
            if (at[i] < 0) continue;
            const f32 metres = std::sqrt(game.Squared(i));
            const u16 kind = game.Ref<u16>(game.Place(at[i]) + Layout::OBJECT_KIND);
            const f32 times = kind == 7 ? 1.25f : kind == 8 ? 1.5f : 1.0f;
            assert(std::abs(metres - own[i]) < 0.01f || std::abs(metres - own[i] * times) < 0.01f);
        }
    }
    for (const u64 a : game.written) assert(a >= Game::ACTORS && (a - Game::ACTORS) % Game::ACTOR_BYTES == 0x424);
    assert(game.written.size() > 20);
    Some(wake, 100000);
    assert(log.size() < 260);
    std::puts("wake-distance PASS");
}
