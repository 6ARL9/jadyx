// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build (Developer Command Prompt, from the repo root):
//   cl /std:c++20 /EHsc /utf-8 /W4 /Isrc tools\xbox\tests\download-parts.cpp
//
// Checks what a fence downloads with buffer_downloads=read (download_parts.h), then plays the
// session that went wrong: a pool the GPU writes every frame and nobody reads, whose buffer the
// collector wants to delete while a cutscene leaves it alone.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "video_core/buffer_cache/download_parts.h"

namespace {
using VideoCommon::DownloadPart;
using VideoCommon::ForEachDownloadPart;

void Check(bool ok, const char* what, int line) {
    if (!ok) {
        std::printf("FAIL line %d: %s\n", line, what);
        std::exit(1);
    }
}
#define CHECK(x) Check((x), #x, __LINE__)

struct Result {
    std::vector<DownloadPart> parts;
    u64 bytes{};
};

Result Run(u64 start, u64 end, const std::vector<DownloadPart>& read,
           const std::vector<DownloadPart>& asked) {
    static std::vector<DownloadPart> scratch; // reused, as the cache does
    Result result;
    const auto each = [](const std::vector<DownloadPart>& ranges) {
        return [&ranges](const auto& add) {
            for (const auto& [lo, hi] : ranges) add(lo, hi);
        };
    };
    result.bytes = ForEachDownloadPart(scratch, start, end, each(read), each(asked),
                                       [&](u64 lo, u64 hi) { result.parts.push_back({lo, hi}); });
    return result;
}

bool Same(const std::vector<DownloadPart>& a, const std::vector<DownloadPart>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].lo != b[i].lo || a[i].hi != b[i].hi) return false;
    }
    return true;
}
} // namespace

int main() {
    // Nobody read the pages, nobody asked: all of it stays on the GPU.
    CHECK(Run(0x1000, 0x5000, {}, {}).parts.empty());
    CHECK(Run(0x1000, 0x5000, {}, {}).bytes == 0);
    // Read pages alone, cut to the write.
    {
        const Result r = Run(0x1800, 0x5000, {{0x1000, 0x2000}, {0x4000, 0x6000}}, {});
        CHECK(Same(r.parts, {{0x1800, 0x2000}, {0x4000, 0x5000}}));
        CHECK(r.bytes == 0x1800);
    }
    // Asked ranges alone.
    CHECK(Same(Run(0x1000, 0x5000, {}, {{0x0, 0x9000}}).parts, {{0x1000, 0x5000}}));
    // Both: a byte is never copied twice, and touching parts are one copy.
    {
        const Result r = Run(0x1000, 0x9000, {{0x2000, 0x3000}, {0x6000, 0x7000}},
                             {{0x1800, 0x2800}, {0x3000, 0x3800}, {0x8000, 0x8800}});
        CHECK(Same(r.parts, {{0x1800, 0x3800}, {0x6000, 0x7000}, {0x8000, 0x8800}}));
        CHECK(r.bytes == 0x2000 + 0x1000 + 0x800);
    }
    // One range inside another, and ranges outside the write.
    CHECK(Same(Run(0x1000, 0x5000, {{0x1000, 0x4000}}, {{0x2000, 0x3000}}).parts,
               {{0x1000, 0x4000}}));
    CHECK(Run(0x1000, 0x2000, {{0x3000, 0x4000}}, {{0x0, 0x1000}}).parts.empty());

    // The session: a 25 MiB pool.
    constexpr u64 POOL = 0x22b00000;
    constexpr u64 POOL_END = POOL + 25 * 1024 * 1024;
    const std::vector<DownloadPart> read; // the guest never reads it
    std::vector<DownloadPart> asked;
    u64 landed = 0;
    const auto frame = [&] {
        const u64 bytes = Run(POOL, POOL_END, read, asked).bytes;
        if (bytes != 0) asked.clear(); // the cache takes away what it downloaded
        landed += bytes;
    };
    for (int i = 0; i < 300; ++i) frame();
    CHECK(landed == 0);
    // A cutscene: the collector asks once, the next fence lands the pool.
    asked.push_back({POOL, POOL_END});
    frame();
    CHECK(landed == POOL_END - POOL);
    // Playing again: the pool is written every frame and stays on the GPU.
    for (int i = 0; i < 3000; ++i) frame();
    CHECK(landed == POOL_END - POOL);

    std::puts("download-parts: ok");
}
