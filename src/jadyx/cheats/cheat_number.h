// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A number a cheat writes, as the cheats page shows it and as the player types a new one: whole
// numbers in decimal, with a minus for small negatives, and floats with their decimals. Digits are
// grouped by thousands with a narrow space, which no language reads as a decimal point.

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "core/memory/cheat_text.h"
#include "jadyx/memory_edit/jme_value.h"

namespace Jadyx::Cheats {

inline constexpr std::uint64_t NumberMask(std::uint32_t width) {
    return width >= 8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (width * 8)) - 1;
}

/// "-1234567.5" as "-1 234 567.5".
inline std::wstring GroupDigits(std::string_view text) {
    std::wstring out;
    std::size_t at = 0;
    if (!text.empty() && text.front() == '-') {
        out += L'-';
        at = 1;
    }
    const std::size_t point = text.find('.', at);
    const std::size_t digits_end = point == std::string_view::npos ? text.size() : point;
    for (std::size_t i = at; i < digits_end; ++i) {
        if (i != at && (digits_end - i) % 3 == 0) {
            out += L' ';
        }
        out += static_cast<wchar_t>(text[i]);
    }
    for (std::size_t i = digits_end; i < text.size(); ++i) {
        out += static_cast<wchar_t>(text[i]);
    }
    return out;
}

/// The store's bits read as a decimal: the cheat's own number is one, or the player wrote one.
inline bool ShowsAsDecimal(std::uint64_t bits, const Core::Memory::CheatNumber& number) {
    return (number.width == 4 || number.width == 8) &&
           (number.decimal || Core::Memory::CheatValueReadsAsDecimal(bits, number.width));
}

/// `bits` as the page shows them, without grouping.
inline std::string CheatNumberText(std::uint64_t bits, const Core::Memory::CheatNumber& number) {
    bits &= NumberMask(number.width);
    if (ShowsAsDecimal(bits, number)) {
        const double value = number.width == 4
                                 ? static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(bits)))
                                 : std::bit_cast<double>(bits);
        std::string text = fmt::format("{:.3f}", value);
        // At least one decimal: 1000.0 reads as a decimal, 1000 as a whole number.
        while (text.size() > 2 && text.back() == '0' && text[text.size() - 2] != '.') {
            text.pop_back();
        }
        return text;
    }
    // A store of four or eight bytes that reads as a small negative number shows as one.
    if (number.width >= 4) {
        const std::uint32_t bits_count = number.width * 8;
        const std::uint64_t sign = std::uint64_t{1} << (bits_count - 1);
        if ((bits & sign) != 0 && NumberMask(number.width) - bits < 1'000'000) {
            return fmt::format("-{}", NumberMask(number.width) - bits + 1);
        }
    }
    return fmt::format("{}", bits);
}

inline std::wstring FormatCheatNumber(std::uint64_t bits, const Core::Memory::CheatNumber& number) {
    return GroupDigits(CheatNumberText(bits, number));
}

enum class NumberError : std::uint8_t {
    None,
    Empty,
    Invalid,    ///< Not a number.
    TooBig,     ///< Past what the store holds.
    NoDecimals, ///< A decimal in a store of one or two bytes.
};

struct EncodedNumber {
    std::uint64_t bits{};
    NumberError error{NumberError::None};
};

/// What the player typed, as the store's bits. A point makes it a decimal (a float in four bytes,
/// a double in eight); without one it is a decimal only where the number already was one.
inline EncodedNumber EncodeCheatNumber(std::string_view text, std::uint64_t current,
                                       const Core::Memory::CheatNumber& number) {
    if (text.empty()) {
        return {0, NumberError::Empty};
    }
    const auto parsed = MemoryEdit::ParseNumber(text);
    if (!parsed) {
        return {0, NumberError::Invalid};
    }
    const bool decimal = parsed->has_point || ShowsAsDecimal(current, number);
    if (decimal) {
        if (number.width == 4) {
            const float value = static_cast<float>(parsed->value);
            if (!std::isfinite(value)) {
                return {0, NumberError::TooBig};
            }
            return {std::bit_cast<std::uint32_t>(value)};
        }
        if (number.width == 8) {
            return {std::bit_cast<std::uint64_t>(parsed->value)};
        }
        return {0, NumberError::NoDecimals};
    }
    if (!parsed->magnitude) {
        return {0, NumberError::TooBig};
    }
    const std::uint64_t mask = NumberMask(number.width);
    const std::uint64_t limit = parsed->negative ? (mask >> 1) + 1 : mask;
    if (*parsed->magnitude > limit) {
        return {0, NumberError::TooBig};
    }
    const std::uint64_t magnitude = *parsed->magnitude;
    return {(parsed->negative ? std::uint64_t{0} - magnitude : magnitude) & mask};
}

/// The largest whole number the store takes, for "it does not fit".
inline std::wstring LargestCheatNumber(const Core::Memory::CheatNumber& number) {
    return GroupDigits(fmt::format("{}", NumberMask(number.width)));
}

} // namespace Jadyx::Cheats
