// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The checks must run in any configuration: an NDEBUG build would otherwise pass vacuously.
#undef NDEBUG
#include <cassert>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include "core/memory/cheat_values.h"
using Core::Memory::CheatValues;
namespace {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct Game {
    std::map<u64, u8> memory;
    CheatValues values;

    template <typename T>
    void Set(u64 address, T value) {
        const auto* const bytes = reinterpret_cast<const u8*>(&value);
        for (size_t i = 0; i < sizeof(T); ++i) memory[address + i] = bytes[i];
    }
    template <typename T>
    T Get(u64 address) {
        T value;
        auto* const bytes = reinterpret_cast<u8*>(&value);
        for (size_t i = 0; i < sizeof(T); ++i) bytes[i] = memory[address + i];
        return value;
    }
    void SetText(u64 address, const std::string& text, size_t size) {
        for (size_t i = 0; i < size; ++i) memory[address + i] = i < text.size() ? u8(text[i]) : 0;
    }
    std::string Text(u64 address) {
        std::string text;
        for (; memory[address] != 0; ++address) text += char(memory[address]);
        return text;
    }
    /// As the engine does: the write is noted, then made.
    template <typename T>
    void Cheat(u64 cheat, u64 address, T value) {
        const T now = Get<T>(address);
        values.Write(cheat, address, reinterpret_cast<const u8*>(&now), &value, sizeof(T));
        Set(address, value);
    }
    /// The same in the program's own data, with the list of the boot or with one of the player's.
    void CheatData(u64 cheat, u64 address, u32 value, bool player) {
        const u32 now = Get<u32>(address);
        values.Write(cheat, address, reinterpret_cast<const u8*>(&now), &value, sizeof(u32), true, player);
        Set(address, value);
    }
    /// "Current Weapon to ...": the name of an item, four letters at a time.
    void CheatText(u64 cheat, u64 address, const std::string& text, size_t size) {
        for (size_t i = 0; i < size; i += 4) {
            u32 word = 0;
            for (size_t n = 0; n < 4; ++n) {
                word |= u32(i + n < text.size() ? u8(text[i + n]) : 0) << (8 * n);
            }
            Cheat(cheat, address + i, word);
        }
    }
    CheatValues::Result TurnOff(std::set<u64> on) {
        return values.TurnOff([&](u64 cheat) { return on.contains(cheat); },
                              [&](u64 address, u8* data, size_t size) {
                                  for (size_t i = 0; i < size; ++i) data[i] = memory[address + i];
                              },
                              [&](u64 address, const u8* data, size_t size) {
                                  for (size_t i = 0; i < size; ++i) memory[address + i] = data[i];
                              });
    }
};

void Numbers() {
    Game g;
    g.Set<u32>(0x100, 500); // rupees
    g.Set<u8>(0x200, 12);   // hearts
    for (int i = 0; i < 20; ++i) {
        g.Cheat<u32>(1, 0x100, 999999);
        g.Cheat<u8>(2, 0x200, 120);
        g.values.EndTick();
        if (i == 7) g.Set<u32>(0x100, 999999 - 180); // something bought
        if (i == 9) g.Set<u8>(0x200, 100);           // a hit taken
    }
    // Only the rupees off: the hearts stay the cheat's.
    auto result = g.TurnOff({2});
    assert(result.restored == 1 && result.left == 0);
    assert(g.Get<u32>(0x100) == 500 && g.Get<u8>(0x200) == 120);
    // Hit while the cheat was on, right before it went off: still the cheat's number.
    g.Set<u8>(0x200, 112);
    result = g.TurnOff({});
    assert(result.restored == 1 && g.Get<u8>(0x200) == 12);
    assert(g.values.Empty());
}

void SavedGameLoaded() {
    Game g;
    g.Set<float>(0x100, 0.0f); // not filled in yet
    g.Cheat<float>(1, 0x100, 120.0f);
    g.values.EndTick();
    g.Set<float>(0x100, 16.0f); // the game loads: four hearts
    g.Cheat<float>(1, 0x100, 120.0f);
    g.values.EndTick();
    assert(g.TurnOff({}).restored == 1);
    assert(g.Get<float>(0x100) == 16.0f);

    // Never filled in as far as anyone saw: no health at all would be worse than the cheat's.
    g.Set<float>(0x200, 0.0f);
    g.Cheat<float>(1, 0x200, 120.0f);
    g.values.EndTick();
    const auto result = g.TurnOff({});
    assert(result.restored == 0 && result.left == 1);
    assert(g.Get<float>(0x200) == 120.0f);

    // A switch goes back to off.
    g.Set<u32>(0x300, 0);
    g.Cheat<u32>(1, 0x300, 1);
    g.values.EndTick();
    assert(g.TurnOff({}).restored == 1 && g.Get<u32>(0x300) == 0);
}

void WeaponInHand() {
    constexpr u64 SWORD = 0x1000, CLUB = 0x2000;
    Game g;
    g.SetText(SWORD, "Weapon_Sword_044", 20);
    g.SetText(CLUB, "Weapon_Lsword_010", 20);
    const auto tick = [&](u64 cheat, u64 slot, const char* name) {
        g.CheatText(cheat, slot, name, 20);
        g.values.EndTick();
    };
    for (int i = 0; i < 5; ++i) tick(1, SWORD, "Weapon_Sword_023");
    assert(g.Text(SWORD) == "Weapon_Sword_023");
    // Another weapon in hand, much longer than a number would be trusted.
    for (int i = 0; i < 500; ++i) tick(1, CLUB, "Weapon_Sword_023");
    assert(g.Text(CLUB) == "Weapon_Sword_023");
    // One cheat for another: the first gives back, the second starts from the game's own.
    auto result = g.TurnOff({2});
    assert(result.left == 0 && result.restored == 10);
    assert(g.Text(SWORD) == "Weapon_Sword_044" && g.Text(CLUB) == "Weapon_Lsword_010");
    for (int i = 0; i < 5; ++i) tick(2, CLUB, "Weapon_Sword_070");
    assert(g.Text(CLUB) == "Weapon_Sword_070");
    // The slot now holds something else, whose name shares its beginning with both.
    g.SetText(CLUB, "Weapon_Sword_001", 20);
    result = g.TurnOff({});
    assert(result.restored == 0);
    assert(g.Text(CLUB) == "Weapon_Sword_001");

    // The same while the cheat is on: what goes back is the new item, whole.
    for (int i = 0; i < 3; ++i) tick(3, CLUB, "Weapon_Lsword_074");
    g.SetText(CLUB, "Weapon_Spear_009", 20);
    for (int i = 0; i < 3; ++i) tick(3, CLUB, "Weapon_Lsword_074");
    assert(g.TurnOff({}).left == 0);
    assert(g.Text(CLUB) == "Weapon_Spear_009");

    // Already what the cheat writes: nothing known of before, nothing touched.
    for (int i = 0; i < 3; ++i) tick(4, CLUB, "Weapon_Spear_009");
    result = g.TurnOff({});
    assert(result.restored == 0 && result.left == 0 && g.Text(CLUB) == "Weapon_Spear_009");
}

void TwoOnOnePlace() {
    Game g;
    g.SetText(0x40, "33", 4); // the end of "Weapon_Bow_033"
    for (int i = 0; i < 4; ++i) {
        g.CheatText(1, 0x40, "15", 4);
        g.CheatText(2, 0x40, "23", 4);
        g.values.EndTick();
    }
    assert(g.Text(0x40) == "23");
    // The one written over goes: the other stays as it is.
    g.TurnOff({2});
    assert(g.Text(0x40) == "23");
    for (int i = 0; i < 4; ++i) {
        g.CheatText(1, 0x40, "15", 4);
        g.CheatText(2, 0x40, "23", 4);
        g.values.EndTick();
    }
    // The last one goes, and the first writes again in the same tick.
    g.TurnOff({1});
    assert(g.Text(0x40) == "33");
    g.CheatText(1, 0x40, "15", 4);
    g.values.EndTick();
    assert(g.Text(0x40) == "15");
    g.TurnOff({});
    assert(g.Text(0x40) == "33");
}

void NotReachedAnyMore() {
    Game g;
    g.Set<u32>(0x100, 7);
    g.Set<u32>(0x200, 9);
    g.Cheat<u32>(1, 0x100, 999);
    g.values.EndTick();
    // The pointer leads elsewhere now; the old place is something else's, that happens to match.
    for (u32 i = 0; i <= CheatValues::LIVE_TICKS; ++i) {
        g.Cheat<u32>(1, 0x200, 999);
        g.values.EndTick();
    }
    const auto result = g.TurnOff({});
    assert(result.restored == 1 && result.left == 1);
    assert(g.Get<u32>(0x100) == 999 && g.Get<u32>(0x200) == 9);
}

/// The halos of Bayonetta 3: in the program's data, zero until a saved game is loaded.
void MoneyInTheProgramsData() {
    constexpr u32 most = 9999999;
    const auto run = [](u32 saved, bool loaded, bool from_boot, u32 earned) {
        Game g;
        const auto ticks = [&](bool player) {
            for (int i = 0; i < 20; ++i) {
                g.CheatData(1, 0x100, most, player);
                g.values.EndTick();
            }
        };
        g.Set<u32>(0x100, 0);
        if (from_boot) ticks(false);
        if (loaded) g.Set<u32>(0x100, saved);
        ticks(!from_boot);
        g.Set<u32>(0x100, g.Get<u32>(0x100) + earned);
        ticks(!from_boot);
        g.TurnOff({});
        return g.Get<u32>(0x100);
    };
    for (const u32 earned : {0u, 350u}) {
        assert(run(1234, true, true, earned) == 1234);  // on from the boot, then a saved game
        assert(run(1234, true, false, earned) == 1234); // turned on while playing
        assert(run(0, true, true, earned) == 0);        // a saved game without any
        assert(run(0, true, false, earned) == 0);
        assert(run(most, true, true, earned) == most);  // saved with the cheat on: stays
        assert(run(0, false, true, earned) == most);    // never seen without it: nothing to go back to
    }
}

void Kinds() {
    const auto near = [](auto now, auto written) {
        std::array<u8, 8> a{}, b{};
        std::memcpy(a.data(), &now, sizeof(now));
        std::memcpy(b.data(), &written, sizeof(written));
        return CheatValues::Near(a, b, sizeof(now));
    };
    assert(near(u32{999899}, u32{999999}) && !near(u32{500}, u32{999999}));
    assert(near(2990.0f, 3000.0f) && !near(12.0f, 120.0f) && !near(0.0f, 120.0f));
    assert(!near(u32{0}, u32{1}) && near(u32{0}, u32{0}) && !near(u32{3}, u32{0}));
    struct Two { float now, max; };
    assert(near(Two{2990.0f, 3000.0f}, Two{3000.0f, 3000.0f}));
    assert(!near(Two{1000.0f, 1000.0f}, Two{3000.0f, 3000.0f}));
    assert(near(u8{100}, u8{120}) && !near(u8{12}, u8{120}));
    const auto text = [](u32 word) {
        std::vector<u8> bytes(4);
        std::memcpy(bytes.data(), &word, 4);
        return CheatValues::IsText(bytes);
    };
    assert(text(0x00003531) && text(0x3332305F));
    assert(!text(120) && !text(999) && !text(999999) && !text(0x42f00000) && !text(0x41200000) &&
           !text(0x453b8000) && !text(0) && !text(9999) && !text(99999999));
}
} // namespace

int main() {
    Numbers();
    SavedGameLoaded();
    WeaponInHand();
    TwoOnOnePlace();
    NotReachedAnyMore();
    MoneyInTheProgramsData();
    Kinds();
    std::cout << "cheat-values: PASS\n";
}
