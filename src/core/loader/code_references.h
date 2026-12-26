// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Diagnostics: where a program uses a string (the name of one of its parameters), to learn what it
// does with it. boot.cfg "guest_code_refs=" sends the instructions around each use to the log. Free
// of the loader so it can be tested on its own (tools/xbox/tests/code-references.cpp).

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Loader::CodeReferences {

struct Reference {
    std::size_t at; ///< offset in the image of the instruction that ends the address or the call
    bool call;      ///< a call to the function around a use, not a use
};

/// The part of the image that `text` names as "0x<offset>+0x<bytes>" (hexadecimal, without
/// letter case), to read what Find leads to; nothing for any other text.
[[nodiscard]] inline std::optional<std::pair<std::size_t, std::size_t>> ParsePart(
    std::string_view text) {
    const auto number = [&](std::size_t& out) {
        if (!text.starts_with("0x")) {
            return false;
        }
        text.remove_prefix(2);
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, 16);
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        return error == std::errc{};
    };
    std::size_t at = 0;
    std::size_t bytes = 0;
    if (!number(at) || !text.starts_with('+')) {
        return std::nullopt;
    }
    text.remove_prefix(1);
    if (!number(bytes) || !text.empty()) {
        return std::nullopt;
    }
    return std::pair{at, bytes};
}

/// Offsets in the image of each whole, zero-terminated `text`.
[[nodiscard]] inline std::vector<std::size_t> FindText(std::span<const u8> image,
                                                       std::string_view text) {
    std::vector<std::size_t> found;
    if (text.empty()) {
        return found;
    }
    auto at = image.begin();
    while (true) {
        at = std::search(at, image.end(), text.begin(), text.end(),
                         [](u8 a, char b) { return a == static_cast<u8>(b); });
        if (at == image.end()) {
            return found;
        }
        const std::size_t offset = static_cast<std::size_t>(at - image.begin());
        const std::size_t end = offset + text.size();
        if ((offset == 0 || image[offset - 1] == 0) && end < image.size() && image[end] == 0) {
            found.push_back(offset);
        }
        ++at;
    }
}

/// Uses of the addresses `targets` by the A64 code in [begin, end): ADRP and an ADD with the low
/// bits soon after. Then the calls to a point shortly before each of them, where a small function
/// around the use starts.
[[nodiscard]] inline std::vector<Reference> Find(std::span<const u8> image, std::size_t begin,
                                                 std::size_t end,
                                                 std::span<const std::size_t> targets) {
    constexpr std::size_t NEAR_WORDS = 12;     ///< between the ADRP and its ADD
    constexpr std::size_t PROLOGUE_BYTES = 96; ///< between a function's start and the use
    std::vector<Reference> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    const auto word = [&](std::size_t at) {
        u32 value;
        std::memcpy(&value, image.data() + at, 4);
        return value;
    };
    for (std::size_t at = begin; at + 4 <= end; at += 4) {
        const u32 adrp = word(at);
        if ((adrp & 0x9F000000) != 0x90000000) {
            continue;
        }
        const s64 pages = static_cast<s64>(static_cast<u64>((adrp >> 5 & 0x7FFFF) << 2 |
                                                            (adrp >> 29 & 3)) << 43) >> 43;
        const s64 page = static_cast<s64>(at & ~std::size_t{0xFFF}) + pages * 4096;
        const u32 reg = adrp & 31;
        for (std::size_t next = at + 4; next + 4 <= end && next <= at + NEAR_WORDS * 4; next += 4) {
            const u32 add = word(next);
            if ((add & 0xFFC00000) != 0x91000000 || (add >> 5 & 31) != reg) {
                continue;
            }
            const s64 address = page + (add >> 10 & 0xFFF);
            if (std::find(targets.begin(), targets.end(), static_cast<std::size_t>(address)) !=
                targets.end()) {
                found.push_back({next, false});
            }
            break;
        }
    }
    const std::size_t uses = found.size();
    for (std::size_t at = begin; at + 4 <= end && uses != 0; at += 4) {
        const u32 call = word(at);
        if ((call & 0xFC000000) != 0x94000000) {
            continue;
        }
        const s64 words = static_cast<s64>(static_cast<u64>(call & 0x3FFFFFF) << 38) >> 38;
        const s64 target = static_cast<s64>(at) + words * 4;
        for (std::size_t use = 0; use < uses; ++use) {
            const s64 before = static_cast<s64>(found[use].at) - target;
            if (before >= 0 && before <= static_cast<s64>(PROLOGUE_BYTES)) {
                found.push_back({at, true});
                break;
            }
        }
    }
    return found;
}

/// The functions of [begin, end) that call one of `targets`, as [first, last) offsets in order and
/// none twice, and those that call them in turn, `levels` deep. A function ends before the zero
/// words that fill the gap after it, or where a return is followed by the entry of another.
[[nodiscard]] inline std::vector<std::pair<std::size_t, std::size_t>> Callers(
    std::span<const u8> image, std::size_t begin, std::size_t end, std::size_t target,
    std::size_t levels) {
    constexpr std::size_t MOST_BYTES = 0x8000; ///< of a function
    std::vector<std::pair<std::size_t, std::size_t>> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    const auto word = [&](std::size_t at) {
        u32 value;
        std::memcpy(&value, image.data() + at, 4);
        return value;
    };
    const auto starts = [&](std::size_t at) {
        const u32 before = word(at - 4);
        if (before == 0) {
            return true;
        }
        const u32 first = word(at);
        const bool leaves = before == 0xD65F03C0 || (before & 0xFC000000) == 0x14000000;
        const bool enters = (first & 0xFFC003FF) == 0xD10003FF || // sub sp, sp, #n
                            (first & 0xFFC003E0) == 0xA98003E0 || // stp x, x, [sp, #-n]!
                            (first & 0xFFC003E0) == 0x6D8003E0 || // stp d, d, [sp, #-n]!
                            (first & 0xFFE00FE0) == 0xF8000FE0;   // str x, [sp, #-n]!
        return at % 16 == 0 && leaves && enters;
    };
    std::vector<std::size_t> wanted{target};
    for (std::size_t level = 0; level < levels && !wanted.empty(); ++level) {
        std::vector<std::size_t> next;
        for (std::size_t at = begin; at + 4 <= end; at += 4) {
            const u32 call = word(at);
            if ((call & 0xFC000000) != 0x94000000) {
                continue;
            }
            const s64 words = static_cast<s64>(static_cast<u64>(call & 0x3FFFFFF) << 38) >> 38;
            const auto callee = static_cast<std::size_t>(static_cast<s64>(at) + words * 4);
            if (std::find(wanted.begin(), wanted.end(), callee) == wanted.end()) {
                continue;
            }
            std::size_t first = at;
            while (first > begin && at - first < MOST_BYTES && !starts(first)) {
                first -= 4;
            }
            std::size_t last = at + 4;
            while (last + 4 <= end && last - at < MOST_BYTES && word(last) != 0 && !starts(last)) {
                last += 4;
            }
            const std::pair function{first, last};
            if (std::find(found.begin(), found.end(), function) == found.end()) {
                found.push_back(function);
                next.push_back(first);
            }
        }
        wanted = std::move(next);
    }
    return found;
}

/// Where the code of [begin, end) stores a register at `address`: ADRP and, not long after, an STR
/// with the low bits. For the pointer to a manager, that is where it is made and taken down.
[[nodiscard]] inline std::vector<std::size_t> Stores(std::span<const u8> image, std::size_t begin,
                                                     std::size_t end, std::size_t address) {
    constexpr std::size_t FAR_WORDS = 256;
    std::vector<std::size_t> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    const auto word = [&](std::size_t at) {
        u32 value;
        std::memcpy(&value, image.data() + at, 4);
        return value;
    };
    const u32 store = 0xF9000000u | static_cast<u32>(address % 4096 / 8) << 10; // STR Xt, [Xn, #low]
    for (std::size_t at = begin; at + 4 <= end; at += 4) {
        const u32 here = word(at);
        if ((here & 0xFFFFFC00) != store) {
            continue;
        }
        const u32 base = here >> 5 & 31;
        for (std::size_t back = 1; back <= FAR_WORDS && at >= begin + back * 4; ++back) {
            const std::size_t where = at - back * 4;
            const u32 adrp = word(where);
            if ((adrp & 0x9F00001F) != (0x90000000u | base)) {
                continue;
            }
            const s64 pages = static_cast<s64>(static_cast<u64>((adrp >> 5 & 0x7FFFF) << 2 |
                                                                (adrp >> 29 & 3)) << 43) >> 43;
            if (static_cast<s64>(where / 4096) + pages == static_cast<s64>(address / 4096)) {
                found.push_back(at);
            }
            break;
        }
    }
    return found;
}

} // namespace Loader::CodeReferences
