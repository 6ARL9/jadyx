// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild creates its creatures from some 200 m away, asleep: they are not drawn and do
// nothing until the player is much nearer. How near is one number for each kind of actor, in the
// table the game keeps of them; its waking and its sleeping rule both read it there, every time.
// (While the player looks through the scope, the distance they are created at counts instead.)
// boot.cfg "wake_distance=Enemy_:150,Animal_:150" makes that number so many percent of the game's for
// the kinds whose name starts so. Nothing else of the game changes. Version 1.6.0 only.
// Free of the emulator so it can be tested on its own (tools/xbox/tests/wake-distance.cpp).

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "core/placement_help.h"

namespace Core::Placement {

struct WakeRule {
    std::string start; ///< of the kinds' names
    u32 percent{};
    bool operator==(const WakeRule&) const = default;
};

class WakeDistance {
public:
    static constexpr u32 LEAST_PERCENT = 100;
    static constexpr u32 MOST_PERCENT = 300;
    /// No creature is made to wake from farther away than this.
    static constexpr f32 MOST_M = 150.0f;

    WakeDistance(GameMemory memory_, u64 image_, std::vector<WakeRule> rules_,
                 std::function<void(const std::string&)> log_)
        : memory{std::move(memory_)}, image{image_}, rules{std::move(rules_)},
          log{std::move(log_)} {}

    /// "Enemy_:150,Animal_:150"; nothing for a text that is not all of that form.
    [[nodiscard]] static std::optional<std::vector<WakeRule>> Parse(std::string_view text) {
        std::vector<WakeRule> found;
        while (true) {
            const std::string_view one = text.substr(0, text.find(','));
            const std::size_t colon = one.find(':');
            u32 percent{};
            if (colon == std::string_view::npos || colon < 4) {
                return std::nullopt; // shorter starts would take in half of the table
            }
            const char* const end = one.data() + one.size();
            const auto result = std::from_chars(one.data() + colon + 1, end, percent);
            if (result.ec != std::errc{} || result.ptr != end || percent < LEAST_PERCENT ||
                percent > MOST_PERCENT) {
                return std::nullopt;
            }
            found.push_back({std::string{one.substr(0, colon)}, percent});
            if (one.size() == text.size()) {
                return found;
            }
            text.remove_prefix(one.size() + 1);
        }
    }

    /// Every Helper::TICK_MS of the game's time: a part of the table each time, and over again, as
    /// the game fills it while the map loads.
    void Tick() {
        u64 manager{};
        u64 objects{};
        if (!Get(image + Layout::MANAGER_POINTER, manager) || !Plausible(manager) ||
            !Get(manager + Layout::MANAGER_OBJECTS, objects) || !Plausible(objects)) {
            return;
        }
        if (objects != table) {
            table = objects;
            kinds.clear();
            next = 0;
        }
        const u32 count = (std::min)(KINDS_PER_TICK, Layout::NUM_KINDS - next);
        buffer.resize(std::size_t{count} * Layout::KIND_BYTES);
        const u64 begin = table + Layout::KINDS + u64{next} * Layout::KIND_BYTES;
        if (memory.read(begin, buffer.data(), buffer.size())) {
            for (u32 i = 0; i < count; ++i) {
                const std::size_t at = std::size_t{i} * Layout::KIND_BYTES;
                Look(next + i, begin + at, buffer.data() + at);
            }
        }
        next = next + count == Layout::NUM_KINDS ? 0 : next + count;
    }

private:
    static constexpr u32 KINDS_PER_TICK = 200;
    static constexpr u32 KIND_WAKES = 256; ///< metres, in a kind
    static constexpr u32 LOG_KINDS = 160;

    [[nodiscard]] static bool Plausible(u64 address) {
        return address >= 0x8000000 && address < (u64{1} << 39) && address % 8 == 0;
    }
    template <typename T>
    [[nodiscard]] bool Get(u64 address, T& out) const {
        return memory.read(address, &out, sizeof(T));
    }
    template <typename T>
    [[nodiscard]] static T At(const u8* bytes) {
        T value;
        std::memcpy(&value, bytes, sizeof(T));
        return value;
    }
    [[nodiscard]] static u32 Bits(f32 value) {
        return At<u32>(reinterpret_cast<const u8*>(&value));
    }

    void Look(u32 index, u64 address, const u8* bytes) {
        const u32 bits = At<u32>(bytes + KIND_WAKES);
        const auto ours = kinds.find(index);
        if (ours != kinds.end() && ours->second == bits) {
            return; // as we left it
        }
        const char* const text = reinterpret_cast<const char*>(bytes + Layout::KIND_NAME);
        const std::string_view name{text, ::strnlen(text, Layout::KIND_NAME_BYTES)};
        const auto rule = std::find_if(rules.begin(), rules.end(), [&](const WakeRule& one) {
            return name.starts_with(one.start);
        });
        const f32 own = At<f32>(bytes + KIND_WAKES);
        if (rule == rules.end() || !(own >= 1.0f && own < MOST_M)) {
            kinds.erase(index);
            return;
        }
        const f32 wanted =
            (std::min)(own * static_cast<f32>(rule->percent) / 100.0f, MOST_M);
        const bool done = memory.replace(address + KIND_WAKES, Bits(wanted), bits);
        if (done) {
            kinds[index] = Bits(wanted);
        }
        if (logged < LOG_KINDS && (done || ours == kinds.end())) {
            ++logged;
            char line[160];
            std::snprintf(line, sizeof(line), "%.*s wakes at %.0f m, %s %.0f (created at %.0f m)",
                          static_cast<int>(name.size()), name.data(), own,
                          done ? "now" : "could not be made", wanted,
                          At<f32>(bytes + Layout::KIND_DISTANCE));
            log(line);
        }
    }

    GameMemory memory;
    u64 image;
    std::vector<WakeRule> rules;
    std::function<void(const std::string&)> log;
    u64 table{};
    u32 next{};
    u32 logged{};
    std::map<u32, u32> kinds; ///< what we wrote for each, its bits
    std::vector<u8> buffer;
};

} // namespace Core::Placement
