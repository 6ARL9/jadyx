// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// jit_profile_used: which blocks stay in a JIT profile once the sessions know what the game ran.
// g++ -std=c++20 -I src -I src/dynarmic/src tools/xbox/tests/jit-profile-used.cpp

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <set>
#include <sstream>

#include "core/arm/dynarmic/jit_prewarm_profile.h"

using namespace Core::JitPrewarm;

namespace {

BuildId build{};

std::vector<Record> Saved(const std::vector<Record>& records) {
    std::ostringstream out{std::ios::binary};
    assert(Write(out, A64Layout, 1, build, 0, records));
    const auto bytes = out.str();
    std::istringstream in{bytes, std::ios::binary};
    std::vector<Record> loaded;
    assert(Read(in, bytes.size(), A64Layout, 1, build, 0, loaded));
    return loaded;
}

std::vector<Record> Session(std::vector<Record> records, const std::set<std::uint64_t>& ran,
                            std::vector<Record> compiled, Aging* aging = nullptr) {
    const auto result = AgeRecords(records, [&](const Record& r) { return ran.contains(r.descriptor); });
    if (aging) *aging = result;
    for (auto& r : compiled) r.usage = 1; // as Profile::Observe
    Merge(records, compiled);
    return Saved(records);
}

bool Has(const std::vector<Record>& records, std::uint64_t descriptor) {
    return std::ranges::any_of(records, [&](const Record& r) { return r.descriptor == descriptor; });
}

} // namespace

int main() {
    // A profile from before: nobody knows when its blocks ran.
    std::vector<Record> old;
    for (std::uint64_t n = 0; n < 1000; ++n) old.emplace_back(n * 4, n + 1, 4, n == 5 ? 9U : 0U);
    auto profile = Saved(old);
    assert(profile.size() == 1000 && profile[5].gameplay_samples == 9 && profile[5].usage == 0);

    // The first session that keeps track leaves what it ran, and what it compiled besides.
    std::set<std::uint64_t> ran;
    for (std::uint64_t n = 0; n < 300; ++n) ran.insert(n * 4);
    Aging aging;
    profile = Session(profile, ran, {Record{8000, 1, 4}}, &aging);
    assert(aging.used == 300 && aging.dropped == 700 && aging.waiting == 0);
    assert(profile.size() == 301 && profile[5].gameplay_samples == 9 && profile[5].usage == 1);
    assert(Has(profile, 8000));

    // From then on a block goes after three sessions without running, not after one.
    ran.erase(40);
    ran.insert(8000);
    profile = Session(profile, ran, {});
    assert(Has(profile, 40) && profile[10].usage == 2);
    profile = Session(profile, ran, {});
    assert(Has(profile, 40) && profile[10].usage == 3);
    // Running again, it starts over.
    auto again = ran;
    again.insert(40);
    assert(Session(profile, again, {})[10].usage == 1);
    // Compiled again counts as run, with other code too.
    const auto changed = Session(profile, ran, {Record{40, 77, 8}});
    assert(changed[10].usage == 1 && changed[10].code_hash == 77);
    profile = Session(profile, ran, {}, &aging);
    assert(!Has(profile, 40) && aging.dropped == 1 && profile.size() == 300);

    // Samples that do not fit in what a file has for them stop at the most it can hold.
    std::vector<Record> many{Record{4, 1, 4, 0xffff'ffff}};
    many[0].usage = 2;
    const auto packed = Saved(many);
    assert(packed[0].gameplay_samples == MaxSamples && packed[0].usage == 2);
    std::puts("jit-profile-used: PASS");
}
