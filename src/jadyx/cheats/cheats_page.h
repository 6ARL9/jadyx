// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The cheats page, in the library (before playing) and in the in-game menu (while playing): a tab
// per category with cheats, a list of switches, and what a press did. The model is a CheatSession
// in the app and a plain catalog in the tests; both pages draw from this state.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <array>
#include <span>
#include <optional>
#include <string>

#include "jadyx/cheats/cheat_catalog.h"
#include "jadyx/cheats/cheat_names.h"
#include "jadyx/cheats/cheat_number.h"
#include "jadyx/memory_edit/jme_page.h"
#include "jadyx/storage/utf8.h"
#include "jadyx/ui/list_navigation.h"
#include "jadyx/ui/ui_actions.h"

namespace Jadyx::Cheats {

/// Geometry of the page's panel, from its top-left corner (layout units of the 1280x720 screen).
struct CheatsLayout {
    static constexpr float Width = 1280, Height = 720, Margin = 56;
    static constexpr float TabsTop = 214, TabHeight = 30;
    static constexpr float RowTop = 260, RowStride = 42, RowHeight = 38;
    static constexpr std::size_t VisibleRows = 10;
    static constexpr float Status = 626, Note = 646, Footer = 676;
};

/// A number of a cheat being changed: on the numeric pad of Memory Edit, the same in both menus.
struct CheatValueEditor {
    CheatRef cheat;
    std::string name;       ///< The cheat's name when it opened: a catalog read again may move it.
    std::size_t number{};   ///< Which of its numbers (CheatCatalog::Numbers).
    std::string text;       ///< What the player typed; empty shows the current value.
    std::size_t key{MemoryEdit::PAD_START};
    NumberError error{};    ///< Why the last Save did not take.
};

struct CheatsPage {
    CheatCategory category{CheatCategory::Gameplay};
    std::size_t selected{}; ///< Row in the category's list.
    std::size_t first{};    ///< First row shown.
    std::optional<CheatValueEditor> editor;
};

enum class CheatsInput : std::uint8_t {
    Up, Down, PreviousCategory, NextCategory, Toggle, ToggleAll, Refresh, Back,
    Left, Right, ///< Change the category in the list, move on the pad in the editor.
    EditValue,   ///< Open the editor on the selected cheat's numbers.
};

// Library and in-game overlays use the same semantic actions, including tab aliases.
inline std::optional<CheatsInput> CheatsInputForAction(MenuAction action) {
    switch (action) {
    case MenuAction::Up: return CheatsInput::Up;
    case MenuAction::Down: return CheatsInput::Down;
    case MenuAction::Left: return CheatsInput::Left;
    case MenuAction::PreviousTab: return CheatsInput::PreviousCategory;
    case MenuAction::Right: return CheatsInput::Right;
    case MenuAction::NextTab: return CheatsInput::NextCategory;
    case MenuAction::Confirm: return CheatsInput::Toggle;
    case MenuAction::Alternate: return CheatsInput::ToggleAll;
    case MenuAction::Refresh: return CheatsInput::Refresh;
    case MenuAction::Back: return CheatsInput::Back;
    case MenuAction::Menu: return CheatsInput::EditValue;
    case MenuAction::Toggle: return std::nullopt;
    }
    return std::nullopt;
}

enum class CheatsEffect : std::uint8_t {
    None,
    Moved,        ///< Only the cursor, the tab or the editor changed.
    Changed,      ///< Cheats changed (and were saved): apply them to a running game.
    OverBudget,   ///< Nothing changed: the VM has no room for it.
    Refresh,      ///< Ask the online database again.
    Back,
    ValueChanged, ///< A number changed (and was saved; the cheat is on): apply it as Changed.
    NoNumbers,    ///< The selected cheat writes no number to change.
};

/// The editor's cheat in `catalog`, while it is the one the editor opened on.
inline bool EditorValid(const CheatValueEditor& editor, const CheatCatalog& catalog) {
    const auto sets = catalog.Sets();
    return editor.cheat.set < sets.size() && editor.cheat.entry != 0 &&
           editor.cheat.entry < sets[editor.cheat.set].cheats.size() &&
           catalog.Name(editor.cheat) == editor.name &&
           editor.number < catalog.Numbers(editor.cheat).size();
}

/// The categories that have cheats, in tab order.
inline std::span<const CheatCategory> CheatTabs(
    const CheatCatalog& catalog, std::array<CheatCategory, CategoryCount>& storage) {
    std::size_t count = 0;
    for (const auto category : {CheatCategory::Gameplay, CheatCategory::Graphics, CheatCategory::Mine})
        if (!catalog.Cheats(category).empty()) storage[count++] = category;
    return {storage.data(), count};
}

inline std::size_t CheatTabCount(const CheatCatalog& catalog) {
    std::size_t count = 0;
    for (const auto category : {CheatCategory::Gameplay, CheatCategory::Graphics, CheatCategory::Mine})
        count += !catalog.Cheats(category).empty();
    return count;
}

/// Keeps the page on a category with cheats and the cursor inside its list, after the catalog
/// changed (cheats arrived from the database) or the page opened.
inline void ClampCheatsPage(CheatsPage& page, const CheatCatalog& catalog, std::size_t visible_rows) {
    std::array<CheatCategory, CategoryCount> storage;
    const auto tabs = CheatTabs(catalog, storage);
    if (!tabs.empty() && std::find(tabs.begin(), tabs.end(), page.category) == tabs.end()) {
        page.category = tabs.front();
        page.selected = page.first = 0;
    }
    const std::size_t count = catalog.Cheats(page.category).size();
    ClampListWindow(page.selected, page.first, count, visible_rows);
    if (page.editor && !EditorValid(*page.editor, catalog)) page.editor.reset();
}

namespace Detail {

/// A key of the pad: a sign goes in front and goes away pressed again, a point only once.
inline void TypeKey(std::string& text, char key) {
    constexpr std::size_t MaxTyped = 24;
    if (key == '-') {
        if (!text.empty() && text.front() == '-') text.erase(0, 1);
        else if (text.size() < MaxTyped) text.insert(0, 1, '-');
        return;
    }
    if (text.size() >= MaxTyped || (key == '.' && text.find('.') != std::string::npos)) return;
    text.push_back(key);
}

template <typename Model>
CheatsEffect HandleValueEditor(CheatsPage& page, Model& model, CheatsInput input) {
    CheatValueEditor& editor = *page.editor;
    const CheatCatalog& catalog = model.Catalog();
    if (!EditorValid(editor, catalog)) {
        page.editor.reset();
        return CheatsEffect::Moved;
    }
    using MemoryEdit::PAD_COLUMNS;
    using MemoryEdit::PAD_ROWS;
    const std::size_t column = editor.key % PAD_COLUMNS;
    const std::size_t row = editor.key / PAD_COLUMNS;
    switch (input) {
    case CheatsInput::Up:
        editor.key = (row + PAD_ROWS - 1) % PAD_ROWS * PAD_COLUMNS + column;
        return CheatsEffect::Moved;
    case CheatsInput::Down:
        editor.key = (row + 1) % PAD_ROWS * PAD_COLUMNS + column;
        return CheatsEffect::Moved;
    case CheatsInput::Left:
        editor.key = row * PAD_COLUMNS + (column + PAD_COLUMNS - 1) % PAD_COLUMNS;
        return CheatsEffect::Moved;
    case CheatsInput::Right:
        editor.key = row * PAD_COLUMNS + (column + 1) % PAD_COLUMNS;
        return CheatsEffect::Moved;
    case CheatsInput::Toggle:
        TypeKey(editor.text, MemoryEdit::PAD_KEYS[editor.key]);
        editor.error = NumberError::None;
        return CheatsEffect::Moved;
    case CheatsInput::ToggleAll:
        if (editor.text.empty()) return CheatsEffect::None;
        editor.text.pop_back();
        editor.error = NumberError::None;
        return CheatsEffect::Moved;
    case CheatsInput::PreviousCategory:
    case CheatsInput::NextCategory: {
        const std::size_t count = catalog.Numbers(editor.cheat).size();
        if (count < 2) return CheatsEffect::None;
        editor.number = input == CheatsInput::PreviousCategory ? (editor.number + count - 1) % count
                                                               : (editor.number + 1) % count;
        editor.text.clear();
        editor.error = NumberError::None;
        return CheatsEffect::Moved;
    }
    case CheatsInput::Refresh: {
        const auto number = catalog.Numbers(editor.cheat)[editor.number];
        const EncodedNumber encoded =
            EncodeCheatNumber(editor.text, catalog.Value(editor.cheat, number), number);
        if (encoded.error != NumberError::None) {
            editor.error = encoded.error;
            return CheatsEffect::Moved;
        }
        const CheatRef cheat = editor.cheat;
        page.editor.reset();
        return model.SetValue(cheat, number.value, encoded.bits) == ToggleResult::Changed
                   ? CheatsEffect::ValueChanged
                   : CheatsEffect::Moved;
    }
    case CheatsInput::Back:
        page.editor.reset();
        return CheatsEffect::Moved;
    case CheatsInput::EditValue:
        break;
    }
    return CheatsEffect::None;
}

} // namespace Detail

/// Applies one press. `Model` gives Catalog(), Toggle(CheatRef), SetCategory(category, on) and
/// SetValue(CheatRef, original, value).
template <typename Model>
CheatsEffect HandleCheatsInput(CheatsPage& page, Model& model, CheatsInput input,
                               std::size_t visible_rows) {
    if (page.editor) return Detail::HandleValueEditor(page, model, input);
    if (input == CheatsInput::Left) input = CheatsInput::PreviousCategory;
    if (input == CheatsInput::Right) input = CheatsInput::NextCategory;
    const CheatCatalog& catalog = model.Catalog();
    const auto cheats = catalog.Cheats(page.category);
    const auto result = [](ToggleResult toggled) {
        return toggled == ToggleResult::Changed    ? CheatsEffect::Changed
               : toggled == ToggleResult::OverBudget ? CheatsEffect::OverBudget
                                                     : CheatsEffect::None;
    };
    switch (input) {
    case CheatsInput::Up:
    case CheatsInput::Down:
        if (cheats.empty()) return CheatsEffect::None;
        page.selected = input == CheatsInput::Up ? (page.selected + cheats.size() - 1) % cheats.size()
                                                 : (page.selected + 1) % cheats.size();
        ClampCheatsPage(page, catalog, visible_rows);
        return CheatsEffect::Moved;
    case CheatsInput::PreviousCategory:
    case CheatsInput::NextCategory: {
        std::array<CheatCategory, CategoryCount> storage;
        const auto tabs = CheatTabs(catalog, storage);
        if (tabs.size() < 2) return CheatsEffect::None;
        const auto at = static_cast<std::size_t>(std::find(tabs.begin(), tabs.end(), page.category) - tabs.begin());
        const std::size_t next = input == CheatsInput::PreviousCategory ? (at + tabs.size() - 1) % tabs.size()
                                                                       : (at + 1) % tabs.size();
        page = CheatsPage{tabs[next]};
        return CheatsEffect::Moved;
    }
    case CheatsInput::Toggle:
        if (cheats.empty()) return CheatsEffect::None;
        return result(model.Toggle(cheats[page.selected]));
    case CheatsInput::ToggleAll:
        // All on, unless they all are: then all off.
        if (cheats.empty()) return CheatsEffect::None;
        return result(model.SetCategory(page.category,
                                        catalog.EnabledCount(page.category) < cheats.size()));
    case CheatsInput::Refresh:
        return CheatsEffect::Refresh;
    case CheatsInput::Back:
        return CheatsEffect::Back;
    case CheatsInput::EditValue:
        if (cheats.empty()) return CheatsEffect::None;
        if (catalog.Numbers(cheats[page.selected]).empty()) return CheatsEffect::NoNumbers;
        page.editor = CheatValueEditor{.cheat = cheats[page.selected],
                                       .name = std::string{catalog.Name(cheats[page.selected])}};
        return CheatsEffect::Moved;
    case CheatsInput::Left:
    case CheatsInput::Right:
        break;
    }
    return CheatsEffect::None;
}

/// The selected cheat has numbers to change: the page offers the editor.
inline bool SelectedHasNumbers(const CheatsPage& page, const CheatCatalog& catalog) {
    const auto cheats = catalog.Cheats(page.category);
    return page.selected < cheats.size() && !catalog.Numbers(cheats[page.selected]).empty();
}

/// A row's name, with the numbers the player changed after it ("Inf. Halos · 99 999 999").
inline std::wstring CheatRowLabel(const CheatCatalog& catalog, CheatRef ref) {
    std::wstring label = Utf8ToUtf16(ShownName(catalog.Name(ref)));
    if (!catalog.Edited(ref)) return label;
    bool first = true;
    for (const auto& number : catalog.Numbers(ref)) {
        const std::uint64_t value = catalog.Value(ref, number);
        if (value == number.value) continue;
        label += first ? L" \u00B7 " : L", ";
        label += FormatCheatNumber(value, number);
        first = false;
    }
    return label;
}

} // namespace Jadyx::Cheats
