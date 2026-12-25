// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <vector>

#include "common/common_types.h"

namespace Common {

/// Zeroed memory at a fixed address that only takes commit where it was asked for. For tables
/// sized after the console's worst case, of which a game uses a small part: a vector of the same
/// size counts whole against the app's memory limit, touched or not.
class LazyPages {
public:
    /// Commit goes in steps of this many bytes (the granule Windows reserves by).
    static constexpr std::size_t CHUNK = 64 * 1024;

    LazyPages() = default;
    ~LazyPages();
    LazyPages(const LazyPages&) = delete;
    LazyPages& operator=(const LazyPages&) = delete;

    /// Reserves at least that many bytes, dropping what it held. False when the address space refuses.
    bool Reserve(std::size_t wanted);
    /// Makes [offset, offset + length) usable. False when out of range or refused; what was usable
    /// stays so. Not thread safe.
    bool Commit(std::size_t offset, std::size_t length);
    void Release();

    [[nodiscard]] u8* data() const noexcept {
        return base;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return reserved;
    }
    [[nodiscard]] std::size_t CommittedBytes() const noexcept {
        return committed_chunks * CHUNK;
    }

private:
    u8* base{};
    std::size_t reserved{};
    std::size_t committed_chunks{};
    std::vector<bool> committed; ///< By chunk.
};

} // namespace Common
