// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace Dynarmic::Backend::X64 {

/// The jump sites that lead to each block: a list of 64-bit values under a 64-bit key.
///
/// A large game has a million of them, and most blocks are reached from one or two sites. In a map
/// of small vectors they took 77 MiB of a console app's 5 GiB, and an allocation apart for each
/// block with more than one. Here a slot is 16 bytes and a site 12, in chunks that never move.
///
/// Sites are only added, and all of them dropped at once. Not thread safe. Free of the rest of the
/// JIT: tools/xbox/tests/link-table.cpp covers it.
class LinkTable {
public:
    void Add(std::uint64_t key, std::uint64_t site) {
        if ((used + 1) * 4 > capacity * 3) {
            Grow();
        }
        const std::size_t node = nodes_used++;
        if (node / CHUNK == chunks.size()) {
            chunks.push_back(std::make_unique<Node[]>(CHUNK));
        }
        Slot& slot = Find(slots.get(), capacity, key);
        if (slot.head == 0) {
            slot.key = key;
            ++used;
        }
        Node& added = chunks[node / CHUNK][node % CHUNK];
        added.low = static_cast<std::uint32_t>(site);
        added.high = static_cast<std::uint32_t>(site >> 32);
        added.next = slot.head;
        slot.head = static_cast<std::uint32_t>(node + 1);
    }

    /// Calls visit(site) for each site of the key, the newest first. It must not add any.
    template<typename Visit>
    void ForEach(std::uint64_t key, Visit&& visit) const {
        if (used == 0) {
            return;
        }
        std::uint32_t at = Find(slots.get(), capacity, key).head;
        while (at != 0) {
            const Node& node = chunks[(at - 1) / CHUNK][(at - 1) % CHUNK];
            at = node.next;
            visit(std::uint64_t{node.low} | std::uint64_t{node.high} << 32);
        }
    }

    [[nodiscard]] bool Contains(std::uint64_t key) const {
        return used != 0 && Find(slots.get(), capacity, key).head != 0;
    }

    /// Drops everything and gives the memory back.
    void Clear() {
        slots.reset();
        std::vector<std::unique_ptr<Node[]>>{}.swap(chunks);
        capacity = used = nodes_used = 0;
    }

    [[nodiscard]] std::size_t Bytes() const {
        return capacity * sizeof(Slot) + chunks.size() * CHUNK * sizeof(Node);
    }

private:
    struct Slot {
        std::uint64_t key;
        std::uint32_t head;  ///< Index of the newest site plus one; 0: the slot is free.
        std::uint32_t unused;
    };
    struct Node {
        std::uint32_t low;
        std::uint32_t high;
        std::uint32_t next;
    };
    static_assert(sizeof(Slot) == 16 && sizeof(Node) == 12);

    static constexpr std::size_t CHUNK = 16384;
    static constexpr std::size_t FIRST_CAPACITY = 4096;

    /// The key's slot, or the free one where it goes. There is always a free one.
    static Slot& Find(Slot* table, std::size_t size, std::uint64_t key) {
        std::size_t at = static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ULL) >> 32) & (size - 1);
        while (table[at].head != 0 && table[at].key != key) {
            at = (at + 1) & (size - 1);
        }
        return table[at];
    }

    void Grow() {
        const std::size_t larger = capacity == 0 ? FIRST_CAPACITY : capacity * 2;
        auto table = std::make_unique<Slot[]>(larger);
        for (std::size_t i = 0; i < capacity; ++i) {
            if (slots[i].head != 0) {
                Find(table.get(), larger, slots[i].key) = slots[i];
            }
        }
        slots = std::move(table);
        capacity = larger;
    }

    std::unique_ptr<Slot[]> slots;
    std::vector<std::unique_ptr<Node[]>> chunks;
    std::size_t capacity = 0;  ///< Always a power of two.
    std::size_t used = 0;
    std::size_t nodes_used = 0;
};

}  // namespace Dynarmic::Backend::X64
