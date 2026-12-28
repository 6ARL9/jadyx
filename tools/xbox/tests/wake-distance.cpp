// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The waking distance on a game's table made here: only the kinds asked for change, once each, the
// game's own value counts again when it fills the table anew, and nothing is written elsewhere.
// g++ -std=c++20 -I src tools/xbox/tests/wake-distance.cpp && ./a.out
#undef NDEBUG
#include <cassert>
#include <iostream>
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
    game.loaded = true;
    const auto before = game.heap;
    Round(wake);
    assert(game.Wakes(0) == 90.0f && game.Wakes(1) == 100.0f && game.Wakes(2) == 40.0f);
    assert(game.Wakes(3) == 700.0f && game.Wakes(4) == 0.0f && game.Wakes(5) == 150.0f);
    assert(game.Wakes(5999) == 20.0f && game.writes == 4 && log.size() == 4);
    assert(log[0] == "Enemy_Bokoblin_Junior wakes at 60 m, now 90 (created at 200 m)");
    // Only those four numbers changed.
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 4 <= before.size(); i += 4) changed += std::memcmp(&before[i], &game.heap[i], 4) != 0;
    assert(changed == 4);
    Round(wake);
    Round(wake);
    assert(game.writes == 4 && game.Wakes(0) == 90.0f); // once, not again and again
    // The game fills a place with another kind, and one again with its own value.
    game.Set(0, "Enemy_Moriblin_Junior", 40.0f);
    game.Wakes(1) = 50.0f;
    game.Set(5, "Weapon_Bow_001", 150.0f);
    Round(wake);
    assert(game.Wakes(0) == 60.0f && game.Wakes(1) == 100.0f && game.Wakes(5) == 150.0f && game.writes == 6);
    std::puts("wake-distance PASS");
}
