// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/core/memory/cheat_text.cpp and src/jadyx/cheats/cheat_db.cpp.
#include <cstdio>
#include <cstdlib>
#include "core/loader/run_speed.h"
#include "core/memory/cheat_builds.h"
#include "jadyx/cheats/cheat_catalog.h"
#include "jadyx/cheats/cheat_db.h"
#include "jadyx/cheats/cheat_names.h"

int main() {
    using namespace Jadyx::Cheats;
    auto check = [](bool ok) { if (!ok) std::abort(); };
    const Core::Memory::TextCheatParser parser;
    const auto set = [&](std::string mod, std::string_view text) {
        auto cheats = parser.Parse(text);
        Core::Memory::ApplyCheatToggles(cheats, Core::Memory::ParseCheatToggles(""));
        return CheatSet{mod, CategoryOfMod(mod), std::move(cheats), {}};
    };

    // Categories come from the mod folder; the master cheat never shows as a cheat.
    {
        CheatCatalog catalog{{set("Online cheats", "{M}\n00000001 00000002\n[A]\n00000003\n[B]\n00000004\n"),
                              set("Online graphics", "[60 FPS]\n00000005\n"),
                              set("My mod", "[Mine]\n00000006\n")}};
        check(!catalog.Empty());
        check(catalog.Cheats(CheatCategory::Gameplay).size() == 2);
        check(catalog.Cheats(CheatCategory::Graphics).size() == 1);
        check(catalog.Cheats(CheatCategory::Mine).size() == 1);
        const CheatRef a = catalog.Cheats(CheatCategory::Gameplay)[0];
        check(catalog.Name(a) == "A" && catalog.SetOf(a).mod == "Online cheats");
        // Parsed files start all on, the masters with them: 2 + 1 + 1 + 1 + 1 words.
        check(catalog.UsedWords() == 6 && catalog.EnabledCount(CheatCategory::Gameplay) == 2);

        // Off one by one; the master stops with the last cheat of its file.
        check(catalog.Toggle(a) == ToggleResult::Changed && catalog.UsedWords() == 5);
        check(catalog.SetCategory(CheatCategory::Gameplay, false) == ToggleResult::Changed);
        check(catalog.UsedWords() == 2 && catalog.EnabledCount(CheatCategory::Gameplay) == 0);
        check(catalog.SetCategory(CheatCategory::Gameplay, false) == ToggleResult::Unchanged);
        check(catalog.AddedWords(a) == 3); // its word plus the master's two
        check(catalog.Toggle(a) == ToggleResult::Changed && catalog.UsedWords() == 5);

        // The engine gets every file, masters included, in the loader's order.
        const auto program = catalog.Program();
        check(program.size() == 3 + 2 + 2);
        check(program[0].enabled && program[1].enabled && !program[2].enabled);
        check(Core::Memory::EnabledOpcodeCount(program) == catalog.UsedWords());
    }

    // The VM budget: a cheat that would not fit is refused, nothing changes.
    {
        std::string big = "[Big]\n";
        for (int i = 0; i < 0xF0; ++i) big += "00000000 ";
        std::string text;
        for (int i = 0; i < 5; ++i) text += big + "\n";
        auto cheats = parser.Parse(text); // five cheats of 0xF0 words, all on: over the budget
        for (auto& cheat : cheats) cheat.enabled = false;
        CheatCatalog catalog{{CheatSet{"Online cheats", CheatCategory::Gameplay, cheats, {}}}};
        const auto refs = catalog.Cheats(CheatCategory::Gameplay);
        for (int i = 0; i < 4; ++i) check(catalog.Toggle(refs[i]) == ToggleResult::Changed);
        check(catalog.UsedWords() == 4 * 0xF0);
        check(catalog.Toggle(refs[4]) == ToggleResult::OverBudget && !catalog.Enabled(refs[4]));
        check(catalog.Toggle(refs[0]) == ToggleResult::Changed);
        check(catalog.SetCategory(CheatCategory::Gameplay, true) == ToggleResult::OverBudget);
        check(catalog.UsedWords() <= WordBudget);
    }

    // toggles.txt keeps what other builds' files set.
    {
        auto cheats = parser.Parse("[A]\n00000001\n[B]\n00000001\n");
        cheats[2].enabled = false;
        check(MergeCheatToggles("[B]\ntrue\n[Old]\ntrue\n[A]\nfalse\n", cheats) ==
              "[A]\ntrue\n[B]\nfalse\n[Old]\ntrue\n");
    }

    // The database's title file: 16 and 64 digit keys merged, escapes, credits, other builds.
    {
        const std::string_view json = R"({
            "55ee1a69145de04e": {
                "[Moon Jump]": "[Moon Jump]\n80000002\n20000000\n\n",
                "[Inf HP]": "[Inf HP]\n04000000 00000001 00000002\n\n"
            },
            "55EE1A69145DE04EA786BCE3365AA51E00000000000000000000000000000000": {
                "[Inf HP]": "[Inf HP]\n04000000 00000001 00000002\n\n",
                "[Café \"Max\"]": "[Café \"Max\"]\r\n04000000 00000003 00000004\n"
            },
            "0123456789ABCDEF": { "[Other]": "[Other]\n00000001\n" },
            "attribution": { "a.txt": "By someone\n", "b.txt": "By someone\n", "c.txt": "By 😀\n" },
            "unknown": [1, true, null, {"x": -2.5e3}]
        })";
        const auto title = ParseCheatDbTitle(json, "55EE1A69145DE04E00");
        check(title.has_value());
        check(title->builds.size() == 2 && title->builds[0] == "0123456789ABCDEF" &&
              title->builds[1] == "55EE1A69145DE04E");
        check(title->credits.size() == 2 && title->credits[1] == "By \xF0\x9F\x98\x80");
        const auto cheats = parser.Parse(title->cheats);
        check(cheats.size() == 4);
        check(Core::Memory::CheatName(cheats[1]) == "Moon Jump" &&
              Core::Memory::CheatName(cheats[2]) == "Inf HP" &&
              Core::Memory::CheatName(cheats[3]) == "Caf\xC3\xA9 \"Max\"");

        const auto none = ParseCheatDbTitle(json, "FFFFFFFFFFFFFFFF");
        check(none && none->cheats.empty() && none->builds.size() == 2);
        // Jadyx's own cheats follow the database's: one cheat that parses whole, in its game only.
        check(OwnCheats("01002B00111A2000", "FFFFFFFFFFFFFFFF").empty());
        check(OwnCheats("FFFFFFFFFFFFFFFF", "C3CF52BF2B05D731").empty());
        const std::string joined = "[A]\n04000000 000AA550 1E201000\n" +
                                   std::string{OwnCheats("01002B00111A2000", "C3CF52BF2B05D731")};
        const auto own = Core::Memory::TextCheatParser{}.Parse(joined);
        check(own.size() == 6);
        for (const auto& [index, percent] : {std::pair{2, 87u}, {3, 81u}, {4, 75u}, {5, 62u}}) {
            const auto numbers = Core::Memory::CheatNumbers(own[index]);
            check(own[index].definition.num_opcodes == 3 && numbers.size() == 1 &&
                  numbers[0].value == percent && numbers[0].width == 4 &&
                  Core::Memory::CheatName(own[index]).ends_with("(activa solo una)"));
            // The address the engine looks for, from the program's start.
            const auto& words = own[index].definition.opcodes;
            check(((u64{words[0]} & 0xFF) << 32 | words[1]) == Loader::RunSpeed::SWITCH &&
                  words[0] >> 8 == 0x040000);
        }
        // Bayonetta 3 1.2.0: the database repeats the cheats of 1.1.0 for it. They go, and ours are
        // at this build's addresses.
        {
            const std::array<std::uint8_t, 32> build{0xB4, 0x7C, 0xC7, 0x9B, 0x88, 0xB7, 0x09, 0x1E, 0xA5};
            std::string text = "[#06. 99999999 Seeds]\n040E0000 04E50834 05F5E0FF\n\n"
                               "[#08. 999999 Halos]\n040E0000 04E54830 000F423F\n" // put right one day
                               "[#3 Inf HP]\n040B0000 00447990 1E20C500\n";
            const std::size_t theirs = 3;
            text += OwnCheats("01004A4010FEA000", "B47CC79B88B7091E");
            auto list = Core::Memory::TextCheatParser{}.Parse(text);
            check(list.size() == 1 + theirs + 7);
            const std::array<std::uint8_t, 32> other{0xA6, 0x81, 0x26};
            check(Core::Memory::RemoveMisplacedCheats(other, list) == 0 && list.size() == 1 + theirs + 7);
            check(Core::Memory::RemoveMisplacedCheats(build, list) == 1 && list.size() == theirs + 7);
            check(Core::Memory::CheatName(list[1]) == "#08. 999999 Halos");
            const auto& halos = list[theirs];
            check(Core::Memory::CheatName(halos) == "Halos al m\xC3\xA1ximo (9.999.999)");
            const auto numbers = Core::Memory::CheatNumbers(halos);
            check(numbers.size() == 1 && numbers[0].value == 9999999 && numbers[0].width == 4);
            for (std::size_t i = theirs; i < list.size(); ++i) {
                const auto& words = list[i].definition.opcodes;
                check(list[i].definition.num_opcodes % 3 == 0 && words[0] == 0x04000000);
                // No instruction is offered as a number to change.
                check((words[1] < 0x01323400) == Core::Memory::CheatNumbers(list[i]).empty());
            }
            check(ShownName("#3 Inf HP") == "#3 Inf HP");
            spanish_names = true;
            check(ShownName("#3 Inf HP") == "#3 Vida infinita" && ShownName("Otro") == "Otro");
        }
        check(!ParseCheatDbTitle(R"({"55EE1A69145DE04E": {"[A]": 5}})", "55EE1A69145DE04E"));
        check(!ParseCheatDbTitle(R"({"55EE1A69145DE04E": {"[A]": "x"})", "55EE1A69145DE04E"));
        check(!ParseCheatDbTitle("404: Not Found", "55EE1A69145DE04E"));
        check(ParseCheatDbTitle("{}", "55EE1A69145DE04E")->builds.empty());
        check(CheatDbUrl(CheatCategory::Graphics, "0100000000010000") ==
              "https://raw.githubusercontent.com/sthetix/nx-cheats-db/main/cheats_gfx/0100000000010000.json");
    }

    // Cached totals must match the real VM program through arbitrary edits and copies.
    {
        CheatCatalog catalog{{set("Online cheats", "{M}\n00000001 00000002\n[A]\n00000003\n[B]\n00000004\n"),
                              set("Online graphics", "[FPS]\n00000005\n"),
                              set("Mine", "[Mine]\n00000006\n")}};
        unsigned seed = 4123;
        for (int iteration = 0; iteration < 10000; ++iteration) {
            seed = seed * 1664525u + 1013904223u;
            const auto category = static_cast<CheatCategory>((seed >> 8) % CategoryCount);
            const auto refs = catalog.Cheats(category);
            if (seed & 1) catalog.Toggle(refs[(seed >> 16) % refs.size()]);
            else catalog.SetCategory(category, (seed & 2) != 0);
            check(catalog.UsedWords() == Core::Memory::EnabledOpcodeCount(catalog.Program()));
            for (const auto& file : catalog.Sets()) {
                auto reference = file.cheats;
                Core::Memory::SyncMasterCheat(reference);
                check(reference[0].enabled == file.cheats[0].enabled);
            }
            for (std::size_t index = 0; index < CategoryCount; ++index) {
                const auto cat = static_cast<CheatCategory>(index);
                std::size_t enabled = 0;
                for (const auto ref : catalog.Cheats(cat)) enabled += catalog.Enabled(ref);
                check(catalog.EnabledCount(cat) == enabled);
            }
            if (iteration % 100 == 0) { auto copy = catalog; catalog = std::move(copy); }
        }
    }
    std::puts("cheat-catalog PASS");
    return 0;
}
