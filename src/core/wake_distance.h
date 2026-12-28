// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Breath of the Wild creates its creatures from some 200 m away, asleep: they are not drawn and do
// nothing until the player is much nearer. How near is one number for each kind of actor, in the
// table the game keeps of them; its waking and its sleeping rule both read it there, every time.
// (While the player looks through the scope, the distance they are created at counts instead.)
// boot.cfg "wake_distance=Enemy_:150,Animal_:150" makes that number so many percent of the game's for
// the kinds whose name starts so. Nothing else of the game changes. Version 1.6.0 only.
// What the table holds for those kinds goes to the log too, changed or not: 0.4.5.90 changed nothing
// and could not tell why.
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
            if (++ticks_without == TICKS_WITHOUT) {
                char line[128];
                std::snprintf(line, sizeof(line),
                              "waking distances: no table of kinds yet (manager 0x%llx, objects 0x%llx)",
                              static_cast<unsigned long long>(manager),
                              static_cast<unsigned long long>(objects));
                log(line);
            }
            return;
        }
        if (objects != table) {
            table = objects;
            kinds.clear();
            next = 0;
            round = {};
        }
        const u32 count = (std::min)(KINDS_PER_TICK, Layout::NUM_KINDS - next);
        buffer.resize(std::size_t{count} * Layout::KIND_BYTES);
        const u64 begin = table + Layout::KINDS + u64{next} * Layout::KIND_BYTES;
        if (memory.read(begin, buffer.data(), buffer.size())) {
            for (u32 i = 0; i < count; ++i) {
                const std::size_t at = std::size_t{i} * Layout::KIND_BYTES;
                Look(next + i, begin + at, buffer.data() + at);
            }
        } else {
            round.unread += count;
        }
        next = next + count == Layout::NUM_KINDS ? 0 : next + count;
        if (next == 0) {
            Report();
            round = {};
        }
    }

private:
    static constexpr u32 KINDS_PER_TICK = 200;
    static constexpr u32 KIND_WAKES = 256; ///< metres, in a kind
    static constexpr u32 LOG_KINDS = 160;
    static constexpr u32 LOG_ROUNDS = 6;
    static constexpr u32 LOG_ROWS = 4;        ///< kinds of each start whose numbers are all logged
    static constexpr u32 TICKS_WITHOUT = 600; ///< a minute
    /// Of the areas object: with its first bit set the game wakes everything at 5 m.
    static constexpr u64 AREAS_NEAR_ONLY = 0x2D5C8;

    /// One time over the whole table.
    struct Round {
        u32 unread{};
        u32 named{};
        u32 ours{};
        std::map<s32, u32> metres; ///< of ours: how many wake at each distance, in whole metres
    };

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

    /// What a whole time over the table found, when it is not what the last one did.
    void Report() {
        if (reported >= LOG_ROUNDS || (reported != 0 && round.named == last_named &&
                                       round.ours == last_ours)) {
            return;
        }
        ++reported;
        last_named = round.named;
        last_ours = round.ours;
        u64 areas{};
        u8 near_only{};
        const bool known = Get(table + Layout::OBJECTS_AREAS, areas) && Plausible(areas) &&
                           Get(areas + AREAS_NEAR_ONLY, near_only);
        std::string line = "waking distances: " + std::to_string(round.named) +
                           " kinds with a name, " + std::to_string(round.ours) + " of ours, " +
                           std::to_string(kinds.size()) + " changed, " +
                           std::to_string(round.unread) + " unreadable, everything at 5 m: " +
                           (known ? (near_only & 1) != 0 ? "yes" : "no" : "unknown") +
                           "; metres (kinds):";
        u32 shown = 0;
        for (const auto& [metres, count] : round.metres) {
            if (++shown > 24) {
                line += " ...";
                break;
            }
            line += " " + std::to_string(metres) + " (" + std::to_string(count) + ")";
        }
        log(line);
    }

    /// Every number of a kind that could be a distance, by its place in it.
    void LogRow(std::string_view name, const u8* bytes) {
        std::string line = "kind " + std::string{name} + ":";
        for (u32 at = 0; at + sizeof(f32) <= Layout::KIND_BYTES; at += sizeof(f32)) {
            if (at >= Layout::KIND_NAME && at < Layout::KIND_NAME + Layout::KIND_NAME_BYTES) {
                continue;
            }
            const f32 value = At<f32>(bytes + at);
            if (value >= 0.5f && value <= 5000.0f) {
                char number[40];
                std::snprintf(number, sizeof(number), " +%u=%g", at, static_cast<double>(value));
                line += number;
            }
        }
        log(line);
    }

    void Look(u32 index, u64 address, const u8* bytes) {
        const u32 bits = At<u32>(bytes + KIND_WAKES);
        const auto ours = kinds.find(index);
        const char* const text = reinterpret_cast<const char*>(bytes + Layout::KIND_NAME);
        const std::string_view name{text, ::strnlen(text, Layout::KIND_NAME_BYTES)};
        const auto rule = std::find_if(rules.begin(), rules.end(), [&](const WakeRule& one) {
            return name.starts_with(one.start);
        });
        const f32 own = At<f32>(bytes + KIND_WAKES);
        round.named += name.empty() ? 0 : 1;
        if (rule != rules.end()) {
            ++round.ours;
            ++round.metres[own >= 0.0f && own < 100000.0f ? static_cast<s32>(own) : -1];
            // The first few of each start, as the game left them: a place is only looked at once.
            std::vector<u32>& rows = rows_of[rule->start];
            if (rows.size() < LOG_ROWS && std::find(rows.begin(), rows.end(), index) == rows.end()) {
                rows.push_back(index);
                LogRow(name, bytes);
            }
        }
        if (ours != kinds.end() && ours->second == bits) {
            return; // as we left it
        }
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
    Round round;
    u32 reported{};
    u32 last_named{};
    u32 last_ours{};
    u32 ticks_without{};
    std::map<std::string, std::vector<u32>> rows_of; ///< by a rule's start: their places
    std::map<u32, u32> kinds; ///< what we wrote for each, its bits
    std::vector<u8> buffer;
};

} // namespace Core::Placement
