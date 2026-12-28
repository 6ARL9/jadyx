// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The waking distance on a game's table made here: only the kinds asked for change, once each, the
// game's own value counts again when it fills the table anew, and nothing is written elsewhere.
// g++ -std=c++20 -I src tools/xbox/tests/wake-distance.cpp && ./a.out
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <iostream>
#include <string_view>
#include "core/wake_distance.h"
using namespace Core::Placement;
namespace {
struct Game {
    static constexpr u64 IMAGE = 0x80000000, HEAP = 0x2100000000;
    static constexpr u64 MANAGER = HEAP, OBJECTS = HEAP + 0x1000;
    std::vector<u8> heap = std::vector<u8>(0x1000 + Layout::KINDS + Layout::NUM_KINDS * Layout::KIND_BYTES);
    bool loaded{};
    u32 writes{};
    template <typename T> T& Ref(u64 address) { return *reinterpret_cast<T*>(&heap.at(address - HEAP)); }
    u64 Kind(u32 i) { return OBJECTS + Layout::KINDS + u64{i} * Layout::KIND_BYTES; }
    f32& Wakes(u32 i) { return Ref<f32>(Kind(i) + 256); }
    void Set(u32 i, const char* name, f32 wakes) {
        Wakes(i) = wakes;
        Ref<f32>(Kind(i) + Layout::KIND_DISTANCE) = 200.0f;
        std::strcpy(&Ref<char>(Kind(i) + Layout::KIND_NAME), name);
    }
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
                    ++writes;
                    Ref<u32>(a) = value;
                    return true;
                }};
    }
};
void Round(WakeDistance& wake) {
    for (u32 i = 0; i < 40; ++i) wake.Tick();
}
} // namespace
int main() {
    using Rules = std::vector<WakeRule>;
    assert((WakeDistance::Parse("Enemy_:150,Animal_:120") == Rules{{"Enemy_", 150}, {"Animal_", 120}}));
    for (const char* bad : {"", "Enemy_", "Enemy_:", "Enemy_:99", "Enemy_:301", "Enemy_:150,", ",Enemy_:150",
                            "Ene:150", "Enemy_:15x", "Enemy_:150 ", "Enemy_:150;Animal_:150"})
        assert(!WakeDistance::Parse(bad));
    Game game;
    game.Ref<u64>(Game::MANAGER + Layout::MANAGER_OBJECTS) = Game::OBJECTS;
    game.Set(0, "Enemy_Bokoblin_Junior", 60.0f);
    game.Set(1, "Animal_Sheep_A", 50.0f);
    game.Set(2, "Weapon_Sword_001", 40.0f);
    game.Set(3, "Enemy_Dragon_Electric", 700.0f); // wakes from afar already
    game.Set(4, "Enemy_Nothing", 0.0f);           // no value
    game.Set(5, "Enemy_Far", 120.0f);             // up to the most
    game.Set(5999, "Animal_Last", 10.0f);
    std::vector<std::string> log;
    WakeDistance wake{game.Access(), Game::IMAGE, *WakeDistance::Parse("Enemy_:150,Animal_:200"),
                      [&](const std::string& line) { log.push_back(line); }};
    Round(wake);
    assert(game.writes == 0 && log.empty()); // the game has no table yet
    for (u32 i = 0; i < 1000; ++i) wake.Tick();
    assert(log.size() == 1 && log[0] == "waking distances: no table of kinds yet (manager 0x0, objects 0x0)");
    log.clear();
    game.loaded = true;
    const auto before = game.heap;
    Round(wake);
    assert(game.Wakes(0) == 90.0f && game.Wakes(1) == 100.0f && game.Wakes(2) == 40.0f);
    assert(game.Wakes(3) == 700.0f && game.Wakes(4) == 0.0f && game.Wakes(5) == 150.0f);
    assert(game.Wakes(5999) == 20.0f && game.writes == 4);
    // Four changes, the rows of the six kinds that are ours (four at most of each start), and what a
    // whole time over the table found: as many as changed it, not one each time.
    const auto count = [&](std::string_view start) {
        return std::count_if(log.begin(), log.end(), [&](const std::string& l) { return l.starts_with(start); });
    };
    assert(count("kind Enemy_") == 4 && count("kind Animal_") == 2 && count("kind ") == 6);
    assert(count("waking distances: 7 kinds with a name, 6 of ours, 4 changed, 0 unreadable, "
                 "everything at 5 m: unknown; metres (kinds): 0 (1) 10 (1) 50 (1) 60 (1) 120 (1) 700 (1)") == 1);
    assert(count("Enemy_Bokoblin_Junior wakes at 60 m, now 90 (created at 200 m)") == 1 && log.size() == 11);
    assert(count("kind Enemy_Bokoblin_Junior: +216=200 +256=60") == 1);
    // Only those four numbers changed.
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 4 <= before.size(); i += 4) changed += std::memcmp(&before[i], &game.heap[i], 4) != 0;
    assert(changed == 4);
    Round(wake);
    Round(wake);
    assert(game.writes == 4 && game.Wakes(0) == 90.0f); // once, not again and again
    assert(log.size() == 11);                           // nor in the log
    // The game fills a place with another kind, and one again with its own value.
    game.Set(0, "Enemy_Moriblin_Junior", 40.0f);
    game.Wakes(1) = 50.0f;
    game.Set(5, "Weapon_Bow_001", 150.0f);
    Round(wake);
    assert(game.Wakes(0) == 60.0f && game.Wakes(1) == 100.0f && game.Wakes(5) == 150.0f && game.writes == 6);
    // The log ends, whatever the game does with its table.
    for (u32 i = 0; i < 400; ++i) {
        game.Set(100 + i, "Animal_Horse", static_cast<f32>(i % 200));
        Round(wake);
    }
    assert(log.size() < 200);
    // A table with nothing of ours says so.
    Game other;
    other.loaded = true;
    other.Ref<u64>(Game::MANAGER + Layout::MANAGER_OBJECTS) = Game::OBJECTS;
    other.Set(0, "Weapon_Sword_001", 40.0f);
    std::vector<std::string> said;
    WakeDistance none{other.Access(), Game::IMAGE, *WakeDistance::Parse("Enemy_:150"),
                      [&](const std::string& line) { said.push_back(line); }};
    Round(none);
    Round(none);
    assert(other.writes == 0 && said.size() == 1);
    assert(said[0].starts_with("waking distances: 1 kinds with a name, 0 of ours, 0 changed"));
    std::puts("wake-distance PASS");
}
