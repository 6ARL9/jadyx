// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Distance floor on a program made here: only the reads of the factor from the manager are moved,
// each to code that puts the greater of the two in the same register, and never past the room.
// g++ -std=c++20 -I src tools/xbox/tests/distance-floor.cpp && ./a.out
#include "core/loader/distance_floor.h"
#include <cstdio>
#include <cstdlib>
using namespace Loader::DistanceFloor;
#define CHECK(x) ((x) ? void() : (std::fprintf(stderr, "line %d: %s\n", __LINE__, #x), std::exit(1)))
namespace {
constexpr Place PLACE{.pointer = 0x5638, .factor = 0x310};
constexpr std::size_t END = 0x2100;
std::vector<u8> image(0x6000);
void Put(std::size_t at, u32 word) { std::memcpy(image.data() + at, &word, 4); }
u32 Get(std::size_t at) { u32 word; std::memcpy(&word, image.data() + at, 4); return word; }
u32 Adrp(std::size_t at, u32 to, std::size_t address) {
    const u32 pages = static_cast<u32>(address / 4096 - at / 4096);
    return 0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7FFFF) << 5 | to;
}
u32 Load(u32 to, u32 from, u32 offset) { return 0xF9400000 | offset / 8 << 10 | from << 5 | to; }
u32 LoadFloat(u32 to, u32 from, u32 offset) { return 0xBD400000 | offset / 4 << 10 | from << 5 | to; }
std::size_t Branch(std::size_t at) {
    const u32 word = Get(at);
    CHECK((word & 0xFC000000) == 0x14000000);
    return at + static_cast<std::size_t>(static_cast<s64>(static_cast<u64>(word & 0x3FFFFFF) << 38) >> 38) * 4;
}
} // namespace
int main() {
    CHECK(Immediate(1.0f) == 0x70u && Immediate(1.5f) == 0x78u && Immediate(2.0f) == 0u);
    CHECK(Immediate(0.125f) == 0x40u && Immediate(31.0f) == 0x3Fu && !Immediate(1.1f) && !Immediate(0.0f));
    for (std::size_t at = 0; at < END; at += 4) Put(at, 0xD503201F);
    // As the game does it, the page far before.
    Put(0x1000, Adrp(0x1000, 8, PLACE.pointer));
    Put(0x1100, Load(8, 8, 0x638));
    Put(0x1104, 0xB4000088);
    Put(0x1108, LoadFloat(1, 8, 0x310));
    // The register of the page lives on, and the factor goes to the register used as spare.
    Put(0x1200, Adrp(0x1200, 23, PLACE.pointer));
    Put(0x1300, Load(8, 23, 0x638));
    Put(0x1308, LoadFloat(31, 8, 0x310));
    // Another object of the page, another field, another page: none of them.
    Put(0x1400, Adrp(0x1400, 9, PLACE.pointer));
    Put(0x1404, Load(9, 9, 0x640));
    Put(0x1408, LoadFloat(0, 9, 0x310));
    Put(0x1500, Adrp(0x1500, 9, PLACE.pointer));
    Put(0x1504, Load(9, 9, 0x638));
    Put(0x1508, LoadFloat(0, 9, 0x314));
    Put(0x1600, Adrp(0x1600, 9, PLACE.pointer + 0x1000));
    Put(0x1604, Load(9, 9, 0x638));
    Put(0x1608, LoadFloat(0, 9, 0x310));
    const std::vector<u8> own = image;

    Result result = Apply(image, 0, END, 0xF00, PLACE, 1.0f);
    CHECK(result.reads == 2 && result.patched == 2 && result.at == (std::vector<std::size_t>{0x1108, 0x1308}));
    CHECK(Branch(0x1108) == 0x2100 && Branch(0x1308) == 0x2118);
    CHECK(Get(0x2100) == 0x3C9F0FFF && Get(0x2104) == 0x1E2E101F);              // spare S31 = 1.0
    CHECK(Get(0x2108) == LoadFloat(1, 8, 0x310) && Get(0x210C) == 0x1E3F6821);  // fmaxnm s1, s1, s31
    CHECK(Get(0x2110) == 0x3CC107FF && Branch(0x2114) == 0x110C);
    CHECK(Get(0x2118) == 0x3C9F0FFE && Get(0x2124) == 0x1E3E6BFF && Branch(0x212C) == 0x130C);
    for (std::size_t at = 0; at < END; at += 4) {
        u32 before;
        std::memcpy(&before, own.data() + at, 4);
        CHECK(at == 0x1108 || at == 0x1308 || Get(at) == before);
    }
    // Room for one, for none, or not blank: what does not fit stays the game's.
    image = own;
    result = Apply(image, 0, END, 0x20, PLACE, 1.0f);
    CHECK(result.reads == 2 && result.patched == 1 && Get(0x1308) == LoadFloat(31, 8, 0x310));
    image = own;
    CHECK(Apply(image, 0, END, 0, PLACE, 1.0f).patched == 0 && image == own);
    Put(0x2108, 1);
    CHECK(Apply(image, 0, END, 0xF00, PLACE, 1.0f).patched == 0);
    image = own;
    CHECK(Apply(image, 0, END, 0xF00, PLACE, 1.1f).patched == 0 && image == own);
    std::puts("PASS");
}
