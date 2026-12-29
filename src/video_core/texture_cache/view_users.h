// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Who refers to an image view, for when its image goes away: the descriptors it was found by
// (TextureCacheChannelInfo::image_views) and the places of the guest's table that resolved to it
// (image_view_ids). Without this every image that is deleted walks both maps from end to end, and has
// the whole table read again: Tears of the Kingdom deletes three a frame, for some 5 % of what its
// drawing thread does. boot.cfg "texture_view_users=1".
// Free of the cache so it can be tested on its own (tools/xbox/tests/view-users.cpp).

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

inline std::atomic<bool> texture_view_users{false};

/// Before a game starts: a cache that ran without it would not know its users.
inline void SetTextureViewUsers(bool enabled) noexcept {
    texture_view_users.store(enabled, std::memory_order_relaxed);
}
[[nodiscard]] inline bool TextureViewUsers() noexcept {
    return texture_view_users.load(std::memory_order_relaxed);
}

template <typename Descriptor>
class ViewUsers {
public:
    /// `descriptor` was found to be the view.
    void Found(u32 view, const Descriptor& descriptor) {
        users[view].descriptors.push_back(descriptor);
    }

    /// The place of the table resolved to the view.
    void Resolved(u32 view, u32 place) {
        std::vector<u32>& places = users[view].places;
        if (std::find(places.begin(), places.end(), place) == places.end()) {
            places.push_back(place);
        }
    }

    /// It resolved to no view, which another image may change.
    void ResolvedToNone(u32 place) {
        none.insert(place);
    }

    /// The view goes away: calls descriptor(d) for each one it was found by and place(p) for each
    /// place that resolved to it at some point, which may be another view's by now.
    template <typename OnDescriptor, typename OnPlace>
    void Remove(u32 view, OnDescriptor&& on_descriptor, OnPlace&& on_place) {
        const auto it = users.find(view);
        if (it == users.end()) {
            return;
        }
        for (const Descriptor& descriptor : it->second.descriptors) {
            on_descriptor(descriptor);
        }
        for (const u32 place : it->second.places) {
            on_place(place);
        }
        users.erase(it);
    }

    /// Calls place(p) for each place without a view, and forgets them.
    template <typename OnPlace>
    void TakeNone(OnPlace&& on_place) {
        for (const u32 place : none) {
            on_place(place);
        }
        none.clear();
    }

private:
    struct Users {
        std::vector<Descriptor> descriptors;
        std::vector<u32> places;
    };
    std::unordered_map<u32, Users> users;
    std::unordered_set<u32> none;
};

} // namespace VideoCommon
