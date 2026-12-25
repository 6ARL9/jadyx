// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -Isrc/dynarmic/src tools/xbox/tests/link-table.cpp

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>

#include "dynarmic/backend/x64/link_table.h"

namespace {
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::exit(1);
    }
}
} // namespace

int main() {
    Dynarmic::Backend::X64::LinkTable table;
    table.ForEach(5, [](std::uint64_t) { Check(false, "empty"); });
    Check(!table.Contains(0) && table.Bytes() == 0, "nothing held before the first site");

    std::mt19937_64 random{7};
    std::map<std::uint64_t, std::vector<std::uint64_t>> expected;
    std::vector<std::uint64_t> keys{0, ~std::uint64_t{0}};
    // Block descriptors: guest addresses 4 apart in one region, a few with other flags.
    for (std::uint64_t i = 0; i < 60'000; ++i) {
        keys.push_back(0x80004000 + i * 4 + (i % 97 == 0 ? std::uint64_t{0x3700000} << 32 : 0));
    }
    for (int round = 0; round < 2; ++round) {
        for (int i = 0; i < 200'000; ++i) {
            const std::uint64_t key = keys[random() % keys.size()];
            const std::uint64_t site = random();
            table.Add(key, site);
            expected[key].push_back(site);
        }
        for (const std::uint64_t key : keys) {
            std::vector<std::uint64_t> found;
            table.ForEach(key, [&](std::uint64_t site) { found.push_back(site); });
            std::reverse(found.begin(), found.end());
            const auto it = expected.find(key);
            Check(found == (it == expected.end() ? std::vector<std::uint64_t>{} : it->second),
                  "the sites of a key, in order");
            Check(table.Contains(key) == (it != expected.end()), "contains");
        }
        Check(!table.Contains(0x123456789), "a key never added");
        const double each = static_cast<double>(table.Bytes()) / 200'000;
        Check(each < 24.0, "bytes a site");
        table.Clear();
        expected.clear();
        Check(table.Bytes() == 0 && !table.Contains(keys[5]), "cleared, memory and all");
    }
    // As large as Tears of the Kingdom's: 765 thousand blocks, 1.3 sites each.
    for (std::uint64_t i = 0; i < 1'000'000; ++i) {
        table.Add(0x80004000 + (i % 765'000) * 12, i);
    }
    Check(table.Bytes() < 30 * 1024 * 1024, "28 MiB where the map took 77");
    std::printf("link-table: ok (%.1f MiB for a large game)\n", table.Bytes() / 1048576.0);
}
