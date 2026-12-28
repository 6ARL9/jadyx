// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Finds a string's uses, and the calls to the function around them, in a made-up A64 image.
// clang++ -std=c++20 -I src tools/xbox/tests/code-references.cpp && ./a.out

#include <cstdio>
#include <cstdlib>

#include "core/loader/code_references.h"

#define CHECK(...)                                                                                 \
    do {                                                                                           \
        if (!(__VA_ARGS__)) {                                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                     \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

int main() {
    using namespace Loader::CodeReferences;
    std::vector<u8> image(0x8000);
    const auto put = [&](std::size_t at, u32 word) { std::memcpy(image.data() + at, &word, 4); };
    const auto address = [&](std::size_t at, std::size_t gap, std::size_t target, u32 reg) {
        const s64 pages = (static_cast<s64>(target >> 12)) - static_cast<s64>(at >> 12);
        const u32 imm = static_cast<u32>(pages) & 0x1FFFFF;
        put(at, 0x90000000 | (imm & 3) << 29 | (imm >> 2) << 5 | reg);
        put(at + gap, 0x91000000 | static_cast<u32>(target & 0xFFF) << 10 | reg << 5 | reg);
    };
    std::memcpy(image.data() + 0x6123, "distance", 8);     // after a zero, ends in one
    std::memcpy(image.data() + 0x6200, "farDistance", 11); // not a whole match
    std::memcpy(image.data() + 0x0010, "distance", 8);     // another copy, before the code
    const auto texts = FindText(image, "distance");
    CHECK(texts == std::vector<std::size_t>{0x10, 0x6123});
    address(0x2040, 4, 0x6123, 1);
    address(0x3080, 12, 0x10, 5); // a page behind
    address(0x4000, 4, 0x6200, 1); // another string
    put(0x5000, 0x94000000 | ((0x2020 - 0x5000) / 4 & 0x3FFFFFF)); // back to the first function
    put(0x1000, 0x94000000 | ((0x3078 - 0x1000) / 4 & 0x3FFFFFF)); // ahead to the second
    put(0x1004, 0x94000000 | ((0x4000 - 0x1004) / 4 & 0x3FFFFFF)); // to a third, of no interest
    const auto found = Find(image, 0x1000, 0x6000, texts);
    CHECK(found.size() == 4);
    CHECK(found[0].at == 0x2044 && !found[0].call && found[1].at == 0x308C && !found[1].call);
    CHECK(found[2].at == 0x1000 && found[2].call && found[3].at == 0x5000 && found[3].call);
    CHECK(Find(image, 0x1000, 0x6000, {}).empty());
    CHECK((ParsePart("0x1572fa0+0x460") == std::pair<std::size_t, std::size_t>{0x1572FA0, 0x460}));
    for (const char* text : {"", "0x", "0x10", "0x10+", "0x10+0x", "0x10+0x4 ", "traverseDist", "10+4"}) {
        CHECK(!ParsePart(text));
    }
    // Whole functions: one after zero words, one right after another's return.
    const auto call = [&](std::size_t at, std::size_t target) {
        put(at, 0x94000000 | ((static_cast<u32>(target) - static_cast<u32>(at)) / 4 & 0x3FFFFFF));
    };
    std::vector<u8> code(0x1000);
    image.swap(code);
    for (std::size_t at = 0x100; at < 0x180; at += 4) put(at, 0xD503201F);
    put(0x140, 0xA9BE7BFD); // stp x29, x30, [sp, #-32]!
    put(0x13C, 0xD65F03C0); // the first one's return
    call(0x120, 0x800);
    call(0x150, 0x100);
    for (std::size_t at = 0x200; at < 0x210; at += 4) put(at, 0xD503201F);
    call(0x204, 0x140);
    using Functions = std::vector<std::pair<std::size_t, std::size_t>>;
    CHECK(Callers(image, 0x10, 0x1000, 0x800, 1) == Functions{{0x100, 0x140}});
    CHECK(Callers(image, 0x10, 0x1000, 0x800, 2) == Functions{{0x100, 0x140}, {0x140, 0x180}});
    CHECK(Callers(image, 0x10, 0x1000, 0x800, 3) ==
          Functions{{0x100, 0x140}, {0x140, 0x180}, {0x200, 0x210}});
    CHECK(Callers(image, 0x10, 0x1000, 0x900, 3).empty());
    // A pointer kept at 0x9638, made at 0x310 and read at 0x320; at 0x410 another one of its page.
    put(0x300, 0x90000000 | (9 & 3) << 29 | (9 >> 2) << 5 | 21); // adrp x21, 0x9000
    put(0x310, 0xF9000000 | 0x638 / 8 << 10 | 21 << 5 | 19);     // str x19, [x21, #0x638]
    put(0x320, 0xF9400000 | 0x638 / 8 << 10 | 21 << 5 | 8);      // ldr x8, [x21, #0x638]
    put(0x410, 0xF9000000 | 0x640 / 8 << 10 | 21 << 5 | 19);
    put(0x420, 0xF9000000 | 0x638 / 8 << 10 | 20 << 5 | 19);     // of a page unknown
    CHECK(Stores(image, 0x10, 0x1000, 0x9638) == std::vector<std::size_t>{0x310});
    // The functions that handle one kind of object, by the fields they use of it.
    CHECK(ParseFields("s54.x30.w20") == std::vector<Field>{{'s', 0x54}, {'x', 0x30}, {'w', 0x20}});
    for (const char* text : {"", "q10", "s", "s54.", "s54,x30", "s1000", "54"}) CHECK(!ParseFields(text));
    std::vector<u8> program(0x4000);
    image.swap(program);
    const auto load = [](u32 size, bool vector, u32 offset, u32 base) {
        return size << 30 | 0x39400000 | (vector ? 1u << 26 : 0u) | (offset >> size) << 10 | base << 5 | 9;
    };
    for (std::size_t at = 0x100; at < 0x200; at += 4) put(at, 0xD503201F);
    for (std::size_t at = 0x300; at < 0x400; at += 4) put(at, 0xD503201F);
    for (std::size_t at = 0x800; at < 0x1400; at += 4) put(at, 0xD503201F);
    put(0x110, load(2, true, 0x54, 19));
    put(0x118, load(3, false, 0x30, 19));
    put(0x120, load(2, false, 0x20, 19) & ~0x400000u); // a store
    put(0x124, load(2, false, 0x20, 19));              // the same field again
    put(0x130, load(2, false, 0x54, 19));              // not the kind asked for
    put(0x310, load(2, true, 0x54, 19));
    put(0x314, load(3, false, 0x30, 20)); // another object
    put(0x318, 0xB9000000 | 0x29400000 | (0x20 / 4) << 15 | 0 << 30 | 19 << 5); // not a pair at all
    put(0x320, 0x29400000 | (0x20 / 4) << 15 | 10 << 10 | 19 << 5 | 9); // ldp w9, w10, [x19, #0x20]
    put(0x324, 0x2D400000 | (0x50 / 4) << 15 | 1 << 10 | 19 << 5);      // ldp s0, s1, [x19, #0x50]
    put(0x804, load(2, true, 0x54, 19));
    put(0x1200, load(2, false, 0x20, 19)); // too far from it
    const std::vector<Field> fields{{'s', 0x54}, {'x', 0x30}, {'w', 0x20}, {'w', 0x24}};
    const auto users = Users(image, 0x10, 0x4000, fields, 3);
    CHECK(users.size() == 2);
    CHECK(users[0].first == 0x100 && users[0].last == 0x200 && users[0].fields == 3);
    CHECK(users[1].first == 0x300 && users[1].last == 0x400 && users[1].fields == 3);
    CHECK(Users(image, 0x10, 0x4000, fields, 4).empty());
    CHECK(Users(image, 0x10, 0x4000, fields, 1).size() == 3);
    const std::vector<Field> twice{{'s', 0x54}, {'w', 0x54}, {'x', 0x30}, {'w', 0x20}};
    CHECK(Users(image, 0x10, 0x4000, twice, 1)[0].fields == 3); // one place counts once
    // The values a function loads from the program's data.
    const f32 fifty = 50.0f;
    std::memcpy(image.data() + 0x3010, &fifty, 4);
    put(0x150, 0x90000000 | (3 & 3) << 29 | (3 >> 2) << 5 | 8); // adrp x8, 0x3000
    put(0x154, load(2, true, 0x10, 8));
    put(0x158, load(2, true, 0x10, 11)); // of a page unknown
    const auto constants = Constants(image, 0x100, 0x200);
    CHECK(constants.size() == 1 && constants[0].at == 0x154 && constants[0].address == 0x3010);
    CHECK(constants[0].value == 0x42480000);
    // A function of the system: its name in the program's tables, its stub, and who calls that.
    std::vector<u8> module_image(0x4000);
    image.swap(module_image);
    const auto put64 = [&](std::size_t at, u64 value) { std::memcpy(image.data() + at, &value, 8); };
    CHECK(Imports(image, 0x100, 0x1000, "GetNpad").empty());
    put(4, 0x2000);
    put(0x2000, 0x30444F4D);
    put(0x2004, 0x100); // the dynamic section, from the header on
    const u64 dynamic[][2]{{5, 0x2800}, {10, 0x100}, {6, 0x2A00}, {23, 0x2C00}, {2, 48}, {0, 0}};
    for (std::size_t i = 0; i < 6; ++i) {
        put64(0x2100 + i * 16, dynamic[i][0]);
        put64(0x2108 + i * 16, dynamic[i][1]);
    }
    std::memcpy(image.data() + 0x2801, "nnSleep", 8);
    std::memcpy(image.data() + 0x2810, "nnGetNpadStates", 16);
    put(0x2A00 + 24, 1);
    put(0x2A00 + 48, 0x10);
    put64(0x2C00, 0x3010);
    put64(0x2C08, u64{1} << 32 | 1026);
    put64(0x2C18, 0x3018);
    put64(0x2C20, u64{2} << 32 | 1026);
    const auto stub = [&](std::size_t at, u32 slot) {
        address(at, 8, 0x3000 + slot, 16);
        put(at + 4, 0xF9400211 | slot / 8 << 10);
        put(at + 12, 0xD61F0220);
    };
    stub(0x900, 0x10);
    stub(0x910, 0x18);
    const auto imports = Imports(image, 0x100, 0x1000, "GetNpad");
    CHECK(imports.size() == 1 && imports[0].at == 0x910 && imports[0].name == "nnGetNpadStates");
    CHECK(Imports(image, 0x100, 0x1000, "nn").size() == 2);
    CHECK(Imports(image, 0x100, 0x1000, "").empty());
    for (std::size_t at = 0x200; at < 0x240; at += 4) put(at, 0xD503201F);
    put(0x210, 0x94000000 | (0x910 - 0x210) / 4);
    const auto calling = Callers(image, 0x100, 0x1000, imports[0].at, 1);
    CHECK(calling.size() == 1 && calling[0].first == 0x200 && calling[0].second == 0x240);
    // Tables that point outside the program end the search.
    put64(0x2138, 0xFFFFFFFFFFFFFFF0);
    CHECK(Imports(image, 0x100, 0x1000, "GetNpad").empty());
    std::puts("PASS");
}
