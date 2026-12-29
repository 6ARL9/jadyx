// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The texture cache's two maps of views, kept both ways through the same random life of a table of
// descriptors: walked from end to end at every deletion, as always, and with ViewUsers. Each read
// must resolve to the same view.
// g++ -std=c++20 -I src tools/xbox/tests/view-users.cpp && ./a.out
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <map>
#include <optional>
#include <random>
#include <set>
#include "video_core/texture_cache/view_users.h"
namespace {
constexpr u32 NONE = 0, CORRUPT = 0xFFFFFFFE, COMPUTE = 0x80000000;
constexpr u32 PLACES = 300, CONFIGS = 900;

/// The images behind, the same for both.
struct World {
    std::map<u32, std::set<u32>> views_of; // image: its views
    std::map<u32, u32> image_of;           // view: its image
    std::map<std::pair<u32, u32>, u32> view_at; // image and form: the view
    std::set<u32> free;
    std::set<u32> mapped;                  // images that exist in guest memory
    u32 next = 1;
};

template <bool Tracked>
struct Cache {
    std::map<u32, u32> image_views;    // config: view
    std::map<u32, u32> image_view_ids; // place: view
    std::map<u32, u32> read;           // place: the config it had when read
    VideoCommon::ViewUsers<u32> users;
    u64 steps{};

    template <typename Create>
    u32 Visit(u32 place, u32 config, bool valid, Create&& create) {
        const auto it = read.find(place);
        const bool is_new = it == read.end() || it->second != config;
        read[place] = config;
        if (!is_new) {
            const u32 id = image_view_ids.at(place);
            assert(id != CORRUPT);
            return id;
        }
        if (!valid) {
            image_view_ids[place] = NONE;
            if constexpr (Tracked) users.ResolvedToNone(place);
            return NONE;
        }
        const auto [pair, added] = image_views.try_emplace(config, ~0u);
        if (added) {
            pair->second = create();
            if (Tracked && pair->second != NONE) users.Found(pair->second, config);
        }
        image_view_ids[place] = pair->second;
        if constexpr (Tracked) {
            if (pair->second == NONE) users.ResolvedToNone(place);
            else users.Resolved(pair->second, place);
        }
        return pair->second;
    }
    void Delete(const std::set<u32>& views) {
        if constexpr (Tracked) {
            for (const u32 view : views) {
                users.Remove(
                    view,
                    [&](u32 config) {
                        ++steps;
                        const auto it = image_views.find(config);
                        if (it != image_views.end() && it->second == view) image_views.erase(it);
                    },
                    [&](u32 place) {
                        ++steps;
                        const auto it = image_view_ids.find(place);
                        if (it != image_view_ids.end() && it->second == view) {
                            it->second = CORRUPT;
                            read.erase(place);
                        }
                    });
            }
            users.TakeNone([&](u32 place) { ++steps; read.erase(place); });
        } else {
            steps += image_views.size() + image_view_ids.size();
            std::erase_if(image_views, [&](const auto& e) { return views.contains(e.second); });
            for (auto& [place, view] : image_view_ids) view = CORRUPT;
            read.clear();
        }
    }
};
} // namespace
int main() {
    std::mt19937 random{11};
    World world;
    Cache<false> walked;
    Cache<true> tracked;
    std::map<u32, u32> table;
    std::set<u32> invalid; // images whose memory is not there: their descriptors are no views
    u64 visits = 0, deletions = 0, new_views = 0;
    for (u32 image = 0; image < CONFIGS / 3; ++image) if (random() % 8) world.mapped.insert(image);
    for (u32 step = 0; step < 400000; ++step) {
        const u32 what = random() % 100;
        const auto remove = [&](auto it) { // an image goes away with its views
            const std::set<u32> views = it->second;
            walked.Delete(views);
            tracked.Delete(views);
            for (const u32 view : views) { world.free.insert(view); world.image_of.erase(view); }
            std::erase_if(world.view_at, [&](const auto& e) { return views.contains(e.second); });
            world.views_of.erase(it);
            ++deletions;
        };
        if (what < 12) { // the game writes a descriptor
            table[(random() % PLACES) | (random() % 5 == 0 ? COMPUTE : 0)] = random() % CONFIGS;
        } else if (what < 14) { // memory is mapped or not
            const u32 image = random() % (CONFIGS / 3);
            if (!world.mapped.erase(image)) world.mapped.insert(image);
            const u32 gone = random() % (CONFIGS / 3);
            if (!invalid.erase(gone) && invalid.size() < 20) {
                invalid.insert(gone); // its image goes with it
                if (const auto it = world.views_of.find(gone); it != world.views_of.end()) remove(it);
            }
        } else if (what < 17 && !world.views_of.empty()) {
            auto it = world.views_of.begin();
            std::advance(it, random() % world.views_of.size());
            remove(it);
        } else if (!table.empty()) {
            auto it = table.begin();
            std::advance(it, random() % table.size());
            const auto [place, config] = *it;
            const u32 image = config / 3;
            std::optional<u32> made;
            // Two of an image's three descriptors are the same view of it.
            const auto create = [&]() -> u32 {
                if (made) return *made;
                if (!world.mapped.contains(image)) return *(made = NONE);
                const auto [at, fresh] = world.view_at.try_emplace({image, config % 3 / 2}, 0);
                if (fresh) {
                    // Slots are used again.
                    if (world.free.empty()) at->second = world.next++;
                    else { at->second = *world.free.begin(); world.free.erase(world.free.begin()); }
                    world.views_of[image].insert(at->second);
                    world.image_of[at->second] = image;
                    ++new_views;
                }
                return *(made = at->second);
            };
            const bool valid = !invalid.contains(image);
            const u32 a = walked.Visit(place, config, valid, create);
            const u32 b = tracked.Visit(place, config, valid, create);
            assert(a == b);
            assert(a == NONE || world.image_of.at(a) == image);
            ++visits;
        }
    }
    assert(walked.image_views == tracked.image_views);
    assert(deletions > 2000 && new_views > 3000 && tracked.steps * 20 < walked.steps);
    std::printf("view-users PASS: %llu reads, %llu images deleted, %llu entries walked before, %llu now\n",
                (unsigned long long)visits, (unsigned long long)deletions, (unsigned long long)walked.steps,
                (unsigned long long)tracked.steps);
}
