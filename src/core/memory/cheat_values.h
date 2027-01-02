// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <vector>

namespace Core::Memory {

/// What the cheats wrote over the game's own values (its heap: health, money, the weapon in hand),
/// so a cheat turned off gives them back (boot.cfg "cheat_restore=1"). A cheat only writes: turned
/// off it stops, but its last values stay, and "weapon in hand to master sword" or "999999 rupees"
/// were as good as on. No game or VM here: tools/xbox/tests/cheat-values.cpp covers it.
///
/// A value goes on living while a cheat holds it, so what goes back is not always what was there
/// first. A number the game moved a little from the cheat's (money spent, a hit taken) still is the
/// cheat's; one it set to something else (a saved game loaded) is the game's, and the new original.
/// A text (the name of an item) the game changed at all belongs to another item.
class CheatValues {
public:
    static constexpr std::size_t MAX_VALUES = 4096;
    /// Ticks of the VM since a cheat last reached a number: later, its memory may be something
    /// else's by now, and a number is too short to tell.
    static constexpr std::uint32_t LIVE_TICKS = 12;

    /// A cheat is about to write size bytes (8 at most) at address, where current is now. Called
    /// for the writes that change nothing too.
    /// in_data: in the program's own data, which is there from the start. A zero found there is the
    /// game's own once the player has changed the list (player): with the list of the boot it most
    /// likely waits for a saved game. One the game puts there itself always is.
    void Write(std::uint64_t cheat, std::uint64_t address, const std::uint8_t* current,
               const void* data, std::size_t size, bool in_data = false, bool player = false) {
        if (size == 0 || size > 8) {
            return;
        }
        if (!run.empty() && (run.back().cheat != cheat ||
                             run_address + run_size != address)) {
            Flush();
        }
        if (run.empty()) {
            run_address = address;
            run_size = 0;
        }
        Value value{.cheat = cheat,
                    .tick = tick,
                    .size = static_cast<std::uint8_t>(size),
                    .in_data = in_data,
                    .sure = in_data && player};
        std::memcpy(value.original.data(), current, size);
        std::memcpy(value.written.data(), data, size);
        run.push_back(value);
        run_size += size;
    }

    /// The VM ran the whole list once.
    void EndTick() {
        Flush();
        ++tick;
    }

    struct Result {
        std::uint32_t restored{}; ///< values given back
        std::uint32_t left{};     ///< the game changed them, or their memory is something else's
    };

    /// Gives back what the cheats is_on() no longer holds wrote, through read(address, data, size)
    /// and write(address, data, size), and forgets it.
    template <typename IsOn, typename Read, typename WriteBack>
    Result TurnOff(IsOn&& is_on, Read&& read, WriteBack&& write) {
        Flush();
        Result result;
        for (auto it = values.begin(); it != values.end();) {
            if (is_on(it->second.cheat)) {
                ++it;
                continue;
            }
            // A text goes back whole or not at all.
            auto end = std::next(it);
            if (it->second.text) {
                while (end != values.end() && end->second.text &&
                       end->second.cheat == it->second.cheat &&
                       std::prev(end)->first + std::prev(end)->second.size == end->first) {
                    ++end;
                }
            }
            bool give_back = true;
            for (auto at = it; at != end; ++at) {
                std::array<std::uint8_t, 8> now{};
                read(at->first, now.data(), std::size_t{at->second.size});
                give_back = give_back && GoesBack(at->second, now);
            }
            for (auto at = it; at != end; ++at) {
                if (give_back) {
                    write(at->first, at->second.original.data(), std::size_t{at->second.size});
                    ++result.restored;
                } else {
                    ++result.left;
                }
            }
            it = values.erase(it, end);
        }
        return result;
    }

    [[nodiscard]] bool Empty() const noexcept {
        return values.empty() && run.empty();
    }

    /// Whether now is the cheat's number moved a little by the game.
    [[nodiscard]] static bool Near(const std::array<std::uint8_t, 8>& now,
                                   const std::array<std::uint8_t, 8>& written, std::size_t size) {
        if (std::memcmp(now.data(), written.data(), size) == 0) {
            return true;
        }
        if (size == 8 && (IsFloat(written, 0) || IsFloat(written, 4))) {
            return NearPart(now, written, 0) && NearPart(now, written, 4);
        }
        if (size == 4) {
            return NearPart(now, written, 0);
        }
        return NearInteger(Integer(now, 0, size), Integer(written, 0, size));
    }

    /// Letters to the end of the value or to zeros that fill it: two at least.
    [[nodiscard]] static bool IsText(const std::vector<std::uint8_t>& bytes) {
        const auto letter = [](std::uint8_t c) { return c >= 0x20 && c < 0x7f; };
        const auto end = std::find_if_not(bytes.begin(), bytes.end(), letter);
        return end - bytes.begin() >= 2 &&
               std::all_of(end, bytes.end(), [](std::uint8_t c) { return c == 0; });
    }

private:
    struct Value {
        std::uint64_t cheat{};
        std::uint32_t tick{};
        std::uint8_t size{};
        bool in_data{};
        bool sure{}; ///< original is the game's own even when it is zero
        bool text{};
        std::array<std::uint8_t, 8> original{}; ///< in a run not flushed yet: what is there now
        std::array<std::uint8_t, 8> written{};
    };

    [[nodiscard]] static std::uint64_t Integer(const std::array<std::uint8_t, 8>& bytes,
                                               std::size_t at, std::size_t size) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data() + at, size);
        return value;
    }

    [[nodiscard]] static float Float(const std::array<std::uint8_t, 8>& bytes, std::size_t at) {
        float value;
        std::memcpy(&value, bytes.data() + at, sizeof(value));
        return value;
    }

    [[nodiscard]] static bool IsFloat(const std::array<std::uint8_t, 8>& bytes, std::size_t at) {
        const float value = Float(bytes, at);
        return std::isfinite(value) && std::fabs(value) >= 1e-3f && std::fabs(value) <= 1e9f;
    }

    [[nodiscard]] static bool NearInteger(std::uint64_t now, std::uint64_t written) {
        return (now > written ? now - written : written - now) <= written / 2;
    }

    [[nodiscard]] static bool NearPart(const std::array<std::uint8_t, 8>& now,
                                       const std::array<std::uint8_t, 8>& written, std::size_t at) {
        if (IsFloat(written, at)) {
            const float value = Float(now, at);
            const float wanted = Float(written, at);
            return std::isfinite(value) && std::fabs(value - wanted) <= std::fabs(wanted) / 2;
        }
        return NearInteger(Integer(now, at, 4), Integer(written, at, 4));
    }

    [[nodiscard]] bool GoesBack(const Value& value,
                                const std::array<std::uint8_t, 8>& now) const {
        if (value.text) {
            return std::memcmp(now.data(), value.written.data(), value.size) == 0;
        }
        const std::uint64_t original = Integer(value.original, 0, value.size);
        const std::uint64_t written = Integer(value.written, 0, value.size);
        // Nothing, where the cheat put an amount: most likely the game had yet to fill it in, and
        // taking it back would leave no health at all. A switch (0 to 1) does go back.
        if (original == 0 && written > 1 && !value.sure) {
            return false;
        }
        return tick - value.tick <= LIVE_TICKS && Near(now, value.written, value.size);
    }

    void Flush() {
        if (run.empty()) {
            return;
        }
        std::vector<std::uint8_t> bytes;
        for (const Value& value : run) {
            bytes.insert(bytes.end(), value.written.begin(), value.written.begin() + value.size);
        }
        const bool text = IsText(bytes);
        bool known = true;
        bool changed = false;    // by this write
        bool by_the_game = false; // since the last one
        std::uint64_t address = run_address;
        for (Value& value : run) {
            value.text = text;
            changed |= value.original != value.written;
            const auto it = values.find(address);
            if (it == values.end() || it->second.size != value.size) {
                known = false;
            } else {
                by_the_game |= value.original != it->second.written;
            }
            address += value.size;
        }
        address = run_address;
        for (const Value& value : run) {
            const auto it = values.find(address);
            if (it != values.end() && it->second.size == value.size && (!text || known)) {
                Value& old = it->second;
                if (text ? by_the_game : !Near(value.original, old.written, value.size)) {
                    old.original = value.original;
                    old.sure = value.in_data;
                }
                old.written = value.written;
                old.cheat = value.cheat;
                old.tick = value.tick;
                old.text = text;
            } else if ((text ? changed : value.original != value.written) &&
                       values.size() < MAX_VALUES) {
                values.insert_or_assign(address, value);
            }
            address += value.size;
        }
        run.clear();
    }

    std::map<std::uint64_t, Value> values;
    std::vector<Value> run; ///< writes one after another, by one cheat
    std::uint64_t run_address{};
    std::uint64_t run_size{};
    std::uint32_t tick{};
};

} // namespace Core::Memory
