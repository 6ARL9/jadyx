// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Nintendo's Yaz0 container: a big-endian size and an LZ stream of 4 KiB distances and matches of
// 3 to 273 bytes. Header only, so tests build it on its own (tools/xbox/tests/actor-distance.cpp).

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "common/common_types.h"

namespace Common::Yaz0 {

inline constexpr std::size_t HEADER_SIZE = 16;
/// No file of a game comes near this; a wrong header must not ask for gigabytes.
inline constexpr std::size_t MAX_SIZE = 256U << 20;

[[nodiscard]] inline bool IsYaz0(std::span<const u8> data) {
    return data.size() >= HEADER_SIZE && std::memcmp(data.data(), "Yaz0", 4) == 0;
}

/// nullopt for anything that is not a whole, well formed stream.
[[nodiscard]] inline std::optional<std::vector<u8>> Decompress(std::span<const u8> data) {
    if (!IsYaz0(data)) {
        return std::nullopt;
    }
    const std::size_t size = std::size_t{data[4]} << 24 | std::size_t{data[5]} << 16 |
                             std::size_t{data[6]} << 8 | std::size_t{data[7]};
    if (size > MAX_SIZE) {
        return std::nullopt;
    }
    std::vector<u8> out;
    out.reserve(size);
    std::size_t in = HEADER_SIZE;
    while (out.size() < size) {
        if (in >= data.size()) {
            return std::nullopt;
        }
        const u8 group = data[in++];
        for (int bit = 7; bit >= 0 && out.size() < size; --bit) {
            if ((group >> bit & 1) != 0) {
                if (in >= data.size()) {
                    return std::nullopt;
                }
                out.push_back(data[in++]);
                continue;
            }
            if (in + 2 > data.size()) {
                return std::nullopt;
            }
            const std::size_t distance = (std::size_t{data[in] & 0xFU} << 8 | data[in + 1]) + 1;
            std::size_t length = data[in] >> 4;
            in += 2;
            if (length == 0) {
                if (in >= data.size()) {
                    return std::nullopt;
                }
                length = std::size_t{data[in++]} + 18;
            } else {
                length += 2;
            }
            if (distance > out.size() || length > size - out.size()) {
                return std::nullopt;
            }
            // Byte by byte: a match may run into what it writes.
            for (std::size_t from = out.size() - distance; length != 0; --length, ++from) {
                out.push_back(out[from]);
            }
        }
    }
    return out;
}

namespace Detail {
struct Match {
    u16 length;
    u16 distance;
};

/// The longest match before each position of [begin, end), looking at `tries` candidates at most.
inline void FindMatches(std::span<const u8> data, std::size_t begin, std::size_t end, u32 tries,
                        std::span<Match> matches) {
    constexpr std::size_t WINDOW = 4096;
    constexpr std::size_t LONGEST = 273;
    constexpr u32 NONE = 0xFFFFFFFF;
    std::vector<u32> head(1U << 15, NONE);
    std::vector<u32> previous(WINDOW, NONE);
    const auto hash = [&](std::size_t at) {
        const u32 bytes = u32{data[at]} | u32{data[at + 1]} << 8 | u32{data[at + 2]} << 16;
        return bytes * 2654435761U >> 17;
    };
    const auto insert = [&](std::size_t at) {
        u32& slot = head[hash(at)];
        previous[at % WINDOW] = slot;
        slot = static_cast<u32>(at);
    };
    for (std::size_t at = begin > WINDOW ? begin - WINDOW : 0; at < begin; ++at) {
        if (at + 3 <= data.size()) {
            insert(at);
        }
    }
    for (std::size_t at = begin; at < end; ++at) {
        matches[at] = {0, 0};
        if (at + 3 > data.size()) {
            continue;
        }
        const std::size_t room = (std::min)(LONGEST, data.size() - at);
        std::size_t best = 2;
        u32 candidate = head[hash(at)];
        for (u32 left = tries; candidate != NONE && at - candidate <= WINDOW && left != 0; --left) {
            const u8* const a = data.data() + at;
            const u8* const b = data.data() + candidate;
            if (a[best] == b[best] && a[0] == b[0]) {
                std::size_t length = 0;
                while (length < room && a[length] == b[length]) {
                    ++length;
                }
                if (length > best) {
                    best = length;
                    matches[at] = {static_cast<u16>(length), static_cast<u16>(at - candidate)};
                    if (length == room) {
                        break;
                    }
                }
            }
            const u32 next = previous[candidate % WINDOW];
            if (next == NONE || next >= candidate) {
                break;
            }
            candidate = next;
        }
        insert(at);
    }
}
} // namespace Detail

/// `data` compressed about as well as the format allows: the shortest stream for the matches found.
[[nodiscard]] inline std::vector<u8> Compress(std::span<const u8> data, u32 tries = 256,
                                              u32 threads = 4) {
    const std::size_t size = data.size();
    std::vector<Detail::Match> matches(size);
    {
        std::vector<std::thread> workers;
        const std::size_t part = size / (std::max)(threads, 1U) + 1;
        for (std::size_t begin = part; begin < size; begin += part) {
            workers.emplace_back([&, begin] {
                Detail::FindMatches(data, begin, (std::min)(begin + part, size), tries, matches);
            });
        }
        Detail::FindMatches(data, 0, (std::min)(part, size), tries, matches);
        for (std::thread& worker : workers) {
            worker.join();
        }
    }
    // Bits from each position to the end. A shorter rest never costs more, so of each code size
    // only the longest match counts.
    std::vector<u32> cost(size + 1);
    std::vector<u16> chosen(size);
    for (std::size_t at = size; at-- > 0;) {
        cost[at] = cost[at + 1] + 9;
        chosen[at] = 1;
        const u32 length = matches[at].length;
        if (length >= 3) {
            const u32 two_bytes = (std::min)(length, 17U); // longer ones take a third byte
            if (const u32 bits = cost[at + two_bytes] + 17; bits < cost[at]) {
                cost[at] = bits;
                chosen[at] = static_cast<u16>(two_bytes);
            }
            if (length >= 18) {
                if (const u32 bits = cost[at + length] + 25; bits < cost[at]) {
                    cost[at] = bits;
                    chosen[at] = static_cast<u16>(length);
                }
            }
        }
    }
    std::vector<u8> out;
    out.reserve(HEADER_SIZE + (size != 0 ? cost[0] / 8 : 0) + 8);
    out.insert(out.end(), {'Y', 'a', 'z', '0', static_cast<u8>(size >> 24),
                           static_cast<u8>(size >> 16), static_cast<u8>(size >> 8),
                           static_cast<u8>(size), 0, 0, 0, 0, 0, 0, 0, 0});
    std::size_t group = 0;
    int bit = -1;
    for (std::size_t at = 0; at < size;) {
        if (bit < 0) {
            group = out.size();
            out.push_back(0);
            bit = 7;
        }
        const u32 length = chosen[at];
        if (length == 1) {
            out[group] = static_cast<u8>(out[group] | 1U << bit);
            out.push_back(data[at]);
        } else {
            const u32 distance = matches[at].distance - 1U;
            const u32 high = length < 18 ? length - 2 : 0;
            out.push_back(static_cast<u8>(high << 4 | distance >> 8));
            out.push_back(static_cast<u8>(distance));
            if (length >= 18) {
                out.push_back(static_cast<u8>(length - 18));
            }
        }
        --bit;
        at += length;
    }
    return out;
}

} // namespace Common::Yaz0
