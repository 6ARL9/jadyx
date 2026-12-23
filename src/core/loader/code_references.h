// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Diagnostics: where a program uses a string (the name of one of its parameters), to learn what it
// does with it. boot.cfg "guest_code_refs=" sends the instructions around each use to the log. Free
// of the loader so it can be tested on its own (tools/xbox/tests/code-references.cpp).

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Loader::CodeReferences {

struct Reference {
    std::size_t at; ///< offset in the image of the instruction that ends the address or the call
    bool call;      ///< a call to the function around a use, not a use
};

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

} // namespace Loader::CodeReferences
