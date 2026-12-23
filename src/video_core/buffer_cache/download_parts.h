// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which bytes of a GPU buffer write a fence downloads with buffer_downloads=read. Free of the
// buffer cache so it can be tested on its own (tools/xbox/tests/download-parts.cpp).

#include <algorithm>
#include <cstddef>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// The bytes [lo, hi).
struct DownloadPart {
    u64 lo;
    u64 hi;
};

/// Calls copy(lo, hi) for the parts of [start, end) to download, in order and never twice for a
/// byte, and returns how many bytes those are. Two sources ask for them:
///  - the pages the guest CPU has read, at every fence (for_each_read);
///  - the ranges the collector asked for, once, to delete their buffer (for_each_asked).
/// The collector used to mark its buffer's pages as read. That mark never goes: Bayonetta 3 stops
/// writing its 25 MiB pool during a cutscene, the collector marked it, and from then on every
/// fence of the session landed the whole pool in guest memory (7 ms a frame with the cache locks
/// held), though the game had not read a byte of it. `parts` is scratch space.
template <typename ForEachRead, typename ForEachAsked, typename Copy>
u64 ForEachDownloadPart(std::vector<DownloadPart>& parts, u64 start, u64 end,
                        ForEachRead&& for_each_read, ForEachAsked&& for_each_asked, Copy&& copy) {
    parts.clear();
    const auto add = [&](u64 lo, u64 hi) {
        lo = (std::max)(lo, start);
        hi = (std::min)(hi, end);
        if (lo < hi) {
            parts.push_back({lo, hi});
        }
    };
    for_each_read(add);
    for_each_asked(add);
    std::sort(parts.begin(), parts.end(),
              [](const DownloadPart& a, const DownloadPart& b) { return a.lo < b.lo; });
    u64 bytes = 0;
    for (std::size_t i = 0; i < parts.size();) {
        DownloadPart joined = parts[i++];
        while (i < parts.size() && parts[i].lo <= joined.hi) {
            joined.hi = (std::max)(joined.hi, parts[i++].hi);
        }
        copy(joined.lo, joined.hi);
        bytes += joined.hi - joined.lo;
    }
    return bytes;
}

} // namespace VideoCommon
