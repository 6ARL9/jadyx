// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Diagnostics: where a program uses a string (the name of one of its parameters), to learn what it
// does with it. boot.cfg "guest_code_refs=" sends the instructions around each use to the log. Free
// of the loader so it can be tested on its own (tools/xbox/tests/code-references.cpp).

#include <algorithm>
#include <array>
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

/// The function around `at`, as [first, last) offsets. It ends before the zero words that fill the
/// gap after it, or where a return is followed by the entry of another.
[[nodiscard]] inline std::pair<std::size_t, std::size_t> FunctionAt(std::span<const u8> image,
                                                                    std::size_t begin,
                                                                    std::size_t end,
                                                                    std::size_t at) {
    constexpr std::size_t MOST_BYTES = 0x8000; ///< to each side
    const auto word = [&](std::size_t where) {
        u32 value;
        std::memcpy(&value, image.data() + where, 4);
        return value;
    };
    const auto starts = [&](std::size_t where) {
        const u32 before = word(where - 4);
        if (before == 0) {
            return true;
        }
        const u32 first = word(where);
        const bool leaves = before == 0xD65F03C0 || (before & 0xFC000000) == 0x14000000;
        const bool enters = (first & 0xFFC003FF) == 0xD10003FF || // sub sp, sp, #n
                            (first & 0xFFC003E0) == 0xA98003E0 || // stp x, x, [sp, #-n]!
                            (first & 0xFFC003E0) == 0x6D8003E0 || // stp d, d, [sp, #-n]!
                            (first & 0xFFE00FE0) == 0xF8000FE0;   // str x, [sp, #-n]!
        return where % 16 == 0 && leaves && enters;
    };
    std::size_t first = at;
    while (first > begin && at - first < MOST_BYTES && !starts(first)) {
        first -= 4;
    }
    std::size_t last = at + 4;
    while (last + 4 <= end && last - at < MOST_BYTES && word(last) != 0 && !starts(last)) {
        last += 4;
    }
    return {first, last};
}

/// The functions of [begin, end) that call one of `targets`, as [first, last) offsets in order and
/// none twice, and those that call them in turn, `levels` deep.
[[nodiscard]] inline std::vector<std::pair<std::size_t, std::size_t>> Callers(
    std::span<const u8> image, std::size_t begin, std::size_t end, std::size_t target,
    std::size_t levels) {
    std::vector<std::pair<std::size_t, std::size_t>> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    const auto word = [&](std::size_t at) {
        u32 value;
        std::memcpy(&value, image.data() + at, 4);
        return value;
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
            const std::pair function = FunctionAt(image, begin, end, at);
            const std::size_t first = function.first;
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

/// A member of an object: what a load or store of it moves (b, h, w or x of the general registers,
/// s or d of the others) and where it is in the object.
struct Field {
    char kind;
    u32 offset;
    bool operator==(const Field&) const = default;
};

/// "s54.x30.w20": kinds and hexadecimal offsets.
[[nodiscard]] inline std::optional<std::vector<Field>> ParseFields(std::string_view text) {
    std::vector<Field> fields;
    while (!text.empty()) {
        Field field{.kind = text.front(), .offset = 0};
        if (std::string_view{"bhwxsd"}.find(field.kind) == std::string_view::npos) {
            return std::nullopt;
        }
        text.remove_prefix(1);
        const auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), field.offset, 16);
        if (error != std::errc{} || field.offset >= 0x1000) {
            return std::nullopt;
        }
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        fields.push_back(field);
        if (!text.empty()) {
            if (text.front() != '.' || text.size() == 1) {
                return std::nullopt;
            }
            text.remove_prefix(1);
        }
    }
    return fields.empty() || fields.size() > 32 ? std::nullopt : std::optional{std::move(fields)};
}

struct User {
    std::size_t first; ///< the function, as [first, last) offsets
    std::size_t last;
    u32 fields; ///< how many different ones it uses through one register within a short stretch
};

/// The functions of [begin, end) that use `least` or more of the fields of one object: those that
/// use the most first.
[[nodiscard]] inline std::vector<User> Users(std::span<const u8> image, std::size_t begin,
                                             std::size_t end, std::span<const Field> fields,
                                             u32 least) {
    constexpr std::size_t STRETCH = 256 * 4;
    std::vector<User> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    // Where each base register last reached each field; two kinds at one place are one field.
    std::vector<std::array<std::size_t, 32>> seen(fields.size());
    std::vector<std::size_t> slots(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
        slots[i] = static_cast<std::size_t>(
            std::find_if(fields.begin(), fields.end(),
                         [&](const Field& field) { return field.offset == fields[i].offset; }) -
            fields.begin());
    }
    const auto use = [&](std::size_t at, u32 base, char kind, u32 offset) {
        if (base == 31) {
            return;
        }
        bool any = false;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (fields[i] == Field{kind, offset}) {
                seen[slots[i]][base] = at + 1;
                any = true;
            }
        }
        if (!any) {
            return;
        }
        const auto count_from = [&](std::size_t from) {
            u32 count = 0;
            for (const auto& last : seen) {
                count += last[base] > from && at + 1 - last[base] < STRETCH;
            }
            return count;
        };
        if (count_from(0) < least) {
            return;
        }
        if (found.empty() || at >= found.back().last) {
            const auto [first, last] = FunctionAt(image, begin, end, at);
            if (count_from(first) >= least) {
                found.push_back({first, last, count_from(first)});
            }
            return;
        }
        found.back().fields = (std::max)(found.back().fields, count_from(found.back().first));
    };
    for (std::size_t at = begin; at + 4 <= end; at += 4) {
        u32 word;
        std::memcpy(&word, image.data() + at, 4);
        const u32 base = word >> 5 & 31;
        const u32 size = word >> 30;
        if ((word & 0x3F000000) == 0x39000000) { // one general register, unsigned offset
            use(at, base, "bhwx"[size], (word >> 10 & 0xFFF) << size);
        } else if ((word & 0x3F800000) == 0x3D000000 && size >= 2) { // one of the others
            use(at, base, size == 2 ? 's' : 'd', (word >> 10 & 0xFFF) << size);
        } else if ((word & 0x3A000000) == 0x28000000 && (word >> 23 & 3) == 2) { // a pair
            const bool vector = (word >> 26 & 1) != 0;
            const u32 scale = vector ? size + 2 : (size == 2 ? 3u : 2u);
            const u32 offset = (word >> 15 & 0x7F) << scale;
            if ((word >> 21 & 1) != 0 || (vector ? size > 1 : size == 3)) {
                continue; // behind the object, or a kind no field has
            }
            const char kind = vector ? (size == 0 ? 's' : 'd') : (size == 2 ? 'x' : 'w');
            use(at, base, kind, offset);
            use(at, base, kind, offset + (1u << scale));
        }
    }
    std::stable_sort(found.begin(), found.end(),
                     [](const User& a, const User& b) { return a.fields > b.fields; });
    return found;
}

/// Where the program calls a function of another module: the few instructions that jump to it.
struct Import {
    std::size_t at; ///< of that stub in the image, what its callers branch to
    std::string_view name;
};

/// The imports whose name contains `text`, from the program's own tables (the MOD0 header, then the
/// dynamic section, the symbols and the PLT's relocations), and their stubs in [begin, end).
[[nodiscard]] inline std::vector<Import> Imports(std::span<const u8> image, std::size_t begin,
                                                 std::size_t end, std::string_view text) {
    constexpr std::size_t MOST = 32;
    constexpr u64 STRTAB = 5, SYMTAB = 6, STRSZ = 10, PLTRELSZ = 2, JMPREL = 23;
    constexpr std::size_t DYNAMIC_ENTRIES = 256;
    std::vector<Import> found;
    end = (std::min)(end, image.size()) / 4 * 4;
    const auto fetch = [&]<typename T>(std::size_t at, T& value) {
        if (at > image.size() || sizeof(T) > image.size() - at) {
            return false;
        }
        std::memcpy(&value, image.data() + at, sizeof(T));
        return true;
    };
    u32 mod = 0, magic = 0, dynamic = 0;
    if (text.empty() || !fetch(4, mod) || !fetch(mod, magic) || magic != 0x30444F4D ||
        !fetch(std::size_t{mod} + 4, dynamic)) {
        return found;
    }
    std::array<u64, 24> table{};
    for (std::size_t i = 0; i < DYNAMIC_ENTRIES; ++i) {
        u64 tag = 0, value = 0;
        const std::size_t at = std::size_t{mod} + dynamic + i * 16;
        if (!fetch(at, tag) || !fetch(at + 8, value) || tag == 0) {
            break;
        }
        if (tag < table.size()) {
            table[tag] = value;
        }
    }
    if (table[JMPREL] == 0 || table[STRTAB] >= image.size()) {
        return found;
    }
    const std::size_t names_end = table[STRTAB] + (std::min<u64>)(table[STRSZ], image.size() - table[STRTAB]);
    std::vector<std::pair<std::size_t, std::string_view>> slots;
    for (std::size_t at = table[JMPREL]; at < table[JMPREL] + table[PLTRELSZ] && slots.size() < MOST; at += 24) {
        u64 slot = 0, info = 0;
        u32 name = 0;
        if (!fetch(at, slot) || !fetch(at + 8, info) || !fetch(table[SYMTAB] + (info >> 32) * 24, name) ||
            name >= names_end - table[STRTAB]) {
            break;
        }
        const std::size_t first = table[STRTAB] + name;
        const auto last = std::find(image.begin() + first, image.begin() + names_end, u8{0});
        const std::string_view whole{reinterpret_cast<const char*>(image.data()) + first,
                                     static_cast<std::size_t>(last - image.begin()) - first};
        if (whole.find(text) != std::string_view::npos) {
            slots.emplace_back(static_cast<std::size_t>(slot), whole);
        }
    }
    // adrp x16, page; ldr x17, [x16, #low]; add x16, x16, #low; br x17
    for (std::size_t at = begin; at + 16 <= end && !slots.empty(); at += 4) {
        u32 adrp, load, jump;
        std::memcpy(&adrp, image.data() + at, 4);
        std::memcpy(&load, image.data() + at + 4, 4);
        std::memcpy(&jump, image.data() + at + 12, 4);
        if ((adrp & 0x9F00001F) != 0x90000010 || (load & 0xFFC003FF) != 0xF9400211 ||
            jump != 0xD61F0220) {
            continue;
        }
        const s64 pages = static_cast<s64>(static_cast<u64>((adrp >> 5 & 0x7FFFF) << 2 |
                                                            (adrp >> 29 & 3)) << 43) >> 43;
        const std::size_t slot = static_cast<std::size_t>(
                                     static_cast<s64>(at & ~std::size_t{0xFFF}) + pages * 4096) +
                                 (load >> 10 & 0xFFF) * 8;
        for (const auto& [address, name] : slots) {
            if (address == slot) {
                found.push_back({at, name});
            }
        }
    }
    return found;
}

struct Constant {
    std::size_t at;      ///< the load
    std::size_t address; ///< in the image
    u64 value;
};

/// The values that [first, last) loads from fixed places of the image: ADRP and a load with the low
/// bits soon after. The pointers among them are still what the file holds.
[[nodiscard]] inline std::vector<Constant> Constants(std::span<const u8> image, std::size_t first,
                                                     std::size_t last) {
    constexpr std::size_t NEAR_WORDS = 64;
    std::vector<Constant> found;
    std::array<std::pair<std::size_t, std::size_t>, 32> pages{}; ///< at + 1, page
    for (std::size_t at = first; at + 4 <= last; at += 4) {
        u32 word;
        std::memcpy(&word, image.data() + at, 4);
        if ((word & 0x9F000000) == 0x90000000) {
            const s64 count = static_cast<s64>(static_cast<u64>((word >> 5 & 0x7FFFF) << 2 |
                                                                (word >> 29 & 3)) << 43) >> 43;
            pages[word & 31] = {at + 1, static_cast<std::size_t>(
                                            static_cast<s64>(at & ~std::size_t{0xFFF}) + count * 4096)};
            continue;
        }
        const u32 size = word >> 30;
        const bool general = (word & 0x3FC00000) == 0x39400000;
        const bool other = (word & 0x3FC00000) == 0x3D400000 && size >= 2;
        const auto& [set, page] = pages[word >> 5 & 31];
        if ((!general && !other) || set == 0 || at + 1 - set > NEAR_WORDS * 4) {
            continue;
        }
        const std::size_t bytes = std::size_t{1} << size;
        const std::size_t address = page + ((word >> 10 & 0xFFF) << size);
        if (address + bytes > image.size()) {
            continue;
        }
        Constant constant{at, address, 0};
        std::memcpy(&constant.value, image.data() + address, bytes);
        found.push_back(constant);
    }
    return found;
}

} // namespace Loader::CodeReferences
