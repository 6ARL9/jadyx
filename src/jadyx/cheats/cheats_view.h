// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The cheats page as drawn, the same in the library and in the in-game menu: header, a tab per
// category, the list of switches, the cheat engine's room and where the cheats came from. The
// host draws the button prompts under it, at CheatsLayout::Footer.

#include <cstddef>
#include <string>
#include <string_view>

#include "jadyx/cheats/cheat_session.h"
#include "jadyx/cheats/cheats_page.h"

namespace Jadyx {

class UiPainter;

namespace Cheats {

struct CheatsView {
    const CheatSession& session;
    const CheatsPage& page;
    std::wstring_view game;   ///< The game's name, under the title.
    std::wstring_view notice; ///< What the last press did, if it needs saying.
    bool running{};           ///< In the in-game menu: changes apply on resume.
    bool content_focused{true};
    bool tabs_focused{};
    std::wstring_view previous_tab{L"LT"}, next_tab{L"RT"};
    float scroll{-1}; ///< The first row shown, eased between rows; below 0, page.first.
};

/// What the value editor says, the same in the library and in the in-game menu.
struct ValueEditorText {
    std::wstring cheat;  ///< The cheat's name.
    std::wstring field;  ///< What was typed (with a cursor), or the current value as a hint.
    bool typed{};
    std::wstring kind;   ///< Whole number or decimals, and which number of how many.
    std::wstring values; ///< The number now, and the cheat's own when it was changed.
    std::wstring note;   ///< Why Save did not take, or how to type a decimal.
    bool warns{};
    std::size_t numbers{};
};

ValueEditorText DescribeValueEditor(const CheatCatalog& catalog, const CheatValueEditor& editor);

/// A category's name, as its tab shows it.
std::wstring_view CategoryName(CheatCategory category);
/// Where the cheats came from, or why there are none from the database.
std::wstring_view SourceText(CheatSource source);

/// Draws the page in the CheatsLayout panel, offset by (x, y).
void DrawCheatsPanel(UiPainter& paint, const CheatsView& view, float x = 0, float y = 0);

void DrawCheatsStatus(UiPainter& paint, const CheatsView& view, float x = 0, float y = 0);

} // namespace Cheats
} // namespace Jadyx
