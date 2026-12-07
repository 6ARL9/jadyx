// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <unordered_map>
#include <variant>
#include <fmt/format.h>
#include "core/memory/cheat_text.h"
#include "core/memory/dmnt_cheat_vm.h"

namespace Core::Memory {
namespace {
constexpr std::string_view ByteOrderMark = "\xEF\xBB\xBF";
constexpr std::size_t NoEntry = std::numeric_limits<std::size_t>::max();

bool IsSpace(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

bool IsHexWord(std::string_view token) {
    return token.size() == 8 && std::all_of(token.begin(), token.end(), [](char c) {
               return std::isxdigit(static_cast<unsigned char>(c)) != 0;
           });
}

std::string_view Trim(std::string_view text) {
    while (!text.empty() && IsSpace(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsSpace(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

/// Copies `name` into the fixed field, keeping the terminator and never cutting a UTF-8 sequence.
void SetName(CheatDefinition& definition, std::string_view name) {
    std::size_t size = std::min(name.size(), definition.readable_name.size() - 1);
    if (size < name.size()) {
        while (size > 0 && (static_cast<unsigned char>(name[size]) & 0xC0) == 0x80) {
            --size;
        }
    }
    std::memcpy(definition.readable_name.data(), name.data(), size);
}

u32 ParseWord(std::string_view token) {
    u32 value = 0;
    for (const char c : token) {
        const auto digit = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
        value = (value << 4) | (digit <= '9' ? digit - '0' : digit - 'a' + 10);
    }
    return value;
}

bool EqualsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}
} // Anonymous namespace

CheatParser::~CheatParser() = default;

TextCheatParser::~TextCheatParser() = default;

std::vector<CheatEntry> TextCheatParser::Parse(std::string_view data) const {
    std::vector<CheatEntry> out(1);
    std::vector<bool> dropped(1, false);
    std::size_t current = NoEntry;
    bool master_seen = false;

    const auto open_entry = [&](bool drop) {
        out.emplace_back();
        dropped.push_back(drop);
        return out.size() - 1;
    };

    std::size_t i = 0;
    while (i < data.size()) {
        const char c = data[i];
        if (IsSpace(c)) {
            ++i;
        } else if (data.substr(i).starts_with(ByteOrderMark)) {
            i += ByteOrderMark.size();
        } else if (c == '#' || data.substr(i).starts_with("//")) {
            i = std::min(data.find('\n', i), data.size());
        } else if (c == '[' || c == '{') {
            const bool master = c == '{';
            const std::size_t close = data.find(master ? '}' : ']', i + 1);
            if (close == std::string_view::npos) {
                // An unterminated header: nothing after it can be told apart.
                break;
            }
            const std::string_view name = data.substr(i + 1, close - i - 1);
            if (master) {
                // A file holds one master cheat; a second one is left out with its opcodes.
                current = master_seen ? open_entry(true) : 0;
                master_seen = true;
            } else {
                current = open_entry(false);
            }
            if (name.empty()) {
                dropped[current] = true;
            }
            SetName(out[current].definition, name);
            i = close + 1;
        } else {
            std::size_t end = i;
            while (end < data.size() && !IsSpace(data[end])) {
                ++end;
            }
            const std::string_view token = data.substr(i, end - i);
            // Text before the first header (a title line, for instance) is not part of a cheat.
            if (current != NoEntry) {
                CheatDefinition& definition = out[current].definition;
                if (IsHexWord(token) && definition.num_opcodes < definition.opcodes.size()) {
                    definition.opcodes[definition.num_opcodes++] = ParseWord(token);
                } else {
                    dropped[current] = true;
                }
            }
            i = end;
        }
    }

    if (dropped[0]) {
        out[0] = {};
    }
    std::size_t kept = 1;
    for (std::size_t index = 1; index < out.size(); ++index) {
        // A header with no opcodes is only a label for the cheats below it.
        if (!dropped[index] && out[index].definition.num_opcodes > 0) {
            out[kept++] = out[index];
        }
    }
    out.resize(kept);

    for (u32 index = 0; index < out.size(); ++index) {
        out[index].enabled = out[index].definition.num_opcodes > 0;
        out[index].cheat_id = index;
    }
    return out;
}

std::string_view CheatName(const CheatEntry& entry) {
    const auto& name = entry.definition.readable_name;
    return {name.data(), ::strnlen(name.data(), name.size())};
}

std::size_t EnabledOpcodeCount(std::span<const CheatEntry> cheats) {
    std::size_t count = 0;
    for (const CheatEntry& entry : cheats) {
        if (entry.enabled) {
            count += entry.definition.num_opcodes;
        }
    }
    return count;
}

std::vector<CheatToggle> ParseCheatToggles(std::string_view text) {
    std::vector<CheatToggle> toggles;
    std::string_view pending;
    bool has_pending = false;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = Trim(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.starts_with(ByteOrderMark)) {
            line = Trim(line.substr(ByteOrderMark.size()));
        }
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            pending = line.substr(1, line.size() - 2);
            has_pending = true;
            continue;
        }
        if (!has_pending) {
            continue;
        }
        if (EqualsNoCase(line, "true") || EqualsNoCase(line, "on") || line == "1") {
            toggles.push_back({std::string(pending), true});
        } else if (EqualsNoCase(line, "false") || EqualsNoCase(line, "off") || line == "0") {
            toggles.push_back({std::string(pending), false});
        }
        has_pending = false;
    }
    return toggles;
}

void SyncMasterCheat(std::span<CheatEntry> cheats) {
    if (cheats.empty()) {
        return;
    }
    const bool any = std::any_of(cheats.begin() + 1, cheats.end(),
                                 [](const CheatEntry& entry) { return entry.enabled; });
    cheats[0].enabled = any && cheats[0].definition.num_opcodes > 0;
}

void ApplyCheatToggles(std::span<CheatEntry> cheats, std::span<const CheatToggle> toggles) {
    // The n-th toggle of a name sets the n-th cheat of that name, so files that repeat a name
    // round-trip through FormatCheatToggles.
    std::unordered_map<std::string_view, std::size_t> next_index;
    for (const CheatToggle& toggle : toggles) {
        std::size_t& from = next_index.try_emplace(toggle.name, 1).first->second;
        for (std::size_t index = from; index < cheats.size(); ++index) {
            if (CheatName(cheats[index]) == toggle.name) {
                cheats[index].enabled =
                    toggle.enabled && cheats[index].definition.num_opcodes > 0;
                from = index + 1;
                break;
            }
        }
    }
    SyncMasterCheat(cheats);
}

std::string FormatCheatToggles(std::span<const CheatEntry> cheats) {
    std::string text;
    for (std::size_t index = 1; index < cheats.size(); ++index) {
        text += '[';
        text += CheatName(cheats[index]);
        text += cheats[index].enabled ? "]\ntrue\n" : "]\nfalse\n";
    }
    return text;
}

namespace {
/// A static store of a cheat, where its value is in the cheat's words.
struct Store {
    std::size_t high{}; ///< Word with the value's high half; equal to `low` when it has one word.
    std::size_t low{};
    u32 width{};
    u64 value{}; ///< Cut to `width`.
    bool code{};  ///< Writes what reads as a machine instruction into the game's code.
};

constexpr u64 WidthMask(u32 width) {
    return width >= 8 ? ~u64{0} : (u64{1} << (width * 8)) - 1;
}

/// The first byte of the A64 instructions cheats patch in: moves, adds and compares with an
/// immediate, branches, returns, loads and stores, floating point. Numbers rarely start with them
/// (a counter between 300 and 400 million would); the floats a cheat writes never do.
constexpr std::array<bool, 256> CodeTopBytes = [] {
    std::array<bool, 256> table{};
    for (const int top : {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1E, 0x1F,
                         0x28, 0x29, 0x2A, 0x2D, 0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x50,
                         0x51, 0x52, 0x53, 0x54, 0x5A, 0x6D, 0x70, 0x71, 0x72, 0x78, 0x79, 0x90, 0x91,
                         0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x9A, 0x9B, 0x9E, 0xA8, 0xA9, 0xAA, 0xAD,
                         0xB0, 0xB1, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBC, 0xBD, 0xD0, 0xD1, 0xD2,
                         0xD3, 0xD4, 0xD5, 0xD6, 0xDA, 0xF0, 0xF1, 0xF2, 0xF8, 0xF9, 0xFC, 0xFD}) {
        table[static_cast<std::size_t>(top)] = true;
    }
    return table;
}();

bool LooksLikeInstruction(u32 word) {
    return CodeTopBytes[word >> 24];
}

/// A float or double whose value has at most three decimals, between a thousandth and 1e8 (1e12
/// for a double): what a cheat that writes a decimal writes. An integer's bits seldom read so.
bool ReadsAsDecimal(u64 bits, u32 width) {
    if (width != 4 && width != 8) {
        return false;
    }
    const double value = width == 4 ? static_cast<double>(std::bit_cast<float>(static_cast<u32>(bits)))
                                    : std::bit_cast<double>(bits);
    const double magnitude = std::fabs(value);
    if (!std::isfinite(value) || magnitude < 1e-3 || magnitude > (width == 4 ? 1e8 : 1e12)) {
        return false;
    }
    const double rounded = std::round(value * 1000.0) / 1000.0;
    return width == 4 ? std::bit_cast<u32>(static_cast<float>(rounded)) == static_cast<u32>(bits)
                      : std::bit_cast<u64>(rounded) == bits;
}

std::vector<Store> Stores(const CheatDefinition& definition) {
    std::vector<Store> stores;
    const std::span<const u32> words{definition.opcodes.data(),
                                     std::min<std::size_t>(definition.num_opcodes, definition.opcodes.size())};
    for (const auto& decoded : DmntCheatVm::Decode(words)) {
        if (const auto* store = std::get_if<StoreStaticOpcode>(&decoded.opcode.opcode)) {
            // 0TMR00AA AAAAAAAA VVVVVVVV (VVVVVVVV)
            const u32 width = store->bit_width;
            if (width != 1 && width != 2 && width != 4 && width != 8) {
                continue;
            }
            Store out{.high = decoded.start + 2, .low = decoded.start + (width == 8 ? 3 : 2), .width = width};
            const u64 raw = width == 8 ? (u64{words[out.high]} << 32) | words[out.low] : u64{words[out.low]};
            out.value = raw & WidthMask(width);
            // Main and the ASLR region hold the game's code; the heap and its alias only data.
            const bool in_code = store->mem_type == MemoryAccessType::MainNso ||
                                 store->mem_type == MemoryAccessType::Aslr;
            out.code = in_code && width >= 4 &&
                       (LooksLikeInstruction(static_cast<u32>(out.value)) ||
                        (width == 8 && LooksLikeInstruction(static_cast<u32>(out.value >> 32))));
            stores.push_back(out);
        } else if (const auto* to_address = std::get_if<StoreStaticToAddressOpcode>(&decoded.opcode.opcode)) {
            // 6T0RIor0 VVVVVVVV VVVVVVVV: always two value words.
            const u32 width = to_address->bit_width;
            if (width != 1 && width != 2 && width != 4 && width != 8) {
                continue;
            }
            stores.push_back({.high = decoded.start + 1,
                              .low = decoded.start + 2,
                              .width = width,
                              .value = to_address->value & WidthMask(width)});
        }
    }
    return stores;
}

void Write(CheatDefinition& definition, const Store& store, u64 value) {
    const u64 mask = WidthMask(store.width);
    if (store.high == store.low) {
        u32& word = definition.opcodes[store.low];
        word = static_cast<u32>((word & ~mask) | (value & mask));
        return;
    }
    const u64 before = (u64{definition.opcodes[store.high]} << 32) | definition.opcodes[store.low];
    const u64 after = (before & ~mask) | (value & mask);
    definition.opcodes[store.high] = static_cast<u32>(after >> 32);
    definition.opcodes[store.low] = static_cast<u32>(after);
}

std::optional<u64> ParseHex(std::string_view text) {
    text = Trim(text);
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.remove_prefix(2);
    }
    if (text.empty() || text.size() > 16) {
        return std::nullopt;
    }
    u64 value = 0;
    for (const char c : text) {
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
            return std::nullopt;
        }
        const auto digit = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
        value = (value << 4) | static_cast<u64>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
    }
    return value;
}
} // namespace

bool CheatValueReadsAsDecimal(u64 bits, u32 width) {
    return ReadsAsDecimal(bits & WidthMask(width), width);
}

std::vector<CheatNumber> CheatNumbers(const CheatEntry& entry) {
    std::vector<CheatNumber> numbers;
    for (const Store& store : Stores(entry.definition)) {
        if (store.code) {
            continue;
        }
        const auto found = std::find_if(numbers.begin(), numbers.end(),
                                        [&](const CheatNumber& number) { return number.value == store.value; });
        const bool decimal = ReadsAsDecimal(store.value, store.width);
        if (found == numbers.end()) {
            numbers.push_back({store.value, store.width, 1, decimal});
            continue;
        }
        // A decimal only while every store writes the same width of it.
        found->decimal = found->decimal && decimal && found->width == store.width;
        found->width = std::min(found->width, store.width);
        ++found->stores;
    }
    return numbers;
}

std::vector<CheatValue> ParseCheatValues(std::string_view text) {
    std::vector<CheatValue> values;
    std::string_view name;
    bool has_name = false;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = Trim(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.starts_with(ByteOrderMark)) {
            line = Trim(line.substr(ByteOrderMark.size()));
        }
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            name = line.substr(1, line.size() - 2);
            has_name = true;
            continue;
        }
        const std::size_t equals = line.find('=');
        if (!has_name || equals == std::string_view::npos) {
            continue;
        }
        const auto original = ParseHex(line.substr(0, equals));
        const auto value = ParseHex(line.substr(equals + 1));
        if (original && value) {
            values.push_back({std::string(name), *original, *value});
        }
    }
    return values;
}

std::string FormatCheatValues(std::span<const CheatValue> values) {
    std::string text;
    const CheatValue* previous = nullptr;
    for (const CheatValue& value : values) {
        if (!previous || previous->name != value.name) {
            text += fmt::format("[{}]\n", value.name);
        }
        text += fmt::format("0x{:X}=0x{:X}\n", value.original, value.value);
        previous = &value;
    }
    return text;
}

void ApplyCheatValues(std::span<CheatEntry> cheats, std::span<const CheatValue> values) {
    if (values.empty()) {
        return;
    }
    for (CheatEntry& entry : cheats) {
        const std::string_view name = CheatName(entry);
        if (std::none_of(values.begin(), values.end(), [&](const CheatValue& value) { return value.name == name; })) {
            continue;
        }
        // The stores as the cheat has them: a store takes one change, never a chain of them.
        for (const Store& store : Stores(entry.definition)) {
            if (store.code) {
                continue;
            }
            for (const CheatValue& value : values) {
                if (value.name == name && value.original == store.value) {
                    Write(entry.definition, store, value.value);
                    break;
                }
            }
        }
    }
}

} // namespace Core::Memory
