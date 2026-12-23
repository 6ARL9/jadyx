// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Games set state that their draws do not show (a reference for an alpha test that is off, the
// stride of a stream nothing reads), and each new mix of it used to be a new pipeline: its shaders
// translated again on the GPU thread, some milliseconds, to end in a driver pipeline that already
// existed. Bayonetta 3 had 17436 of them for some 1000. Here the pipelines with the same shaders
// are kept together, each with the state it can show (PipelineKeyFold) and with what its
// translation read from the guest, so a new key finds the one it would only repeat. Free of D3D12
// so it can be tested on its own (tools/xbox/tests/shared-pipelines.cpp).

#include <array>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/translation_inputs.h"

namespace D3D12 {

/// Of each stage the key has, in order.
using PipelineInputs = std::vector<VideoCommon::TranslationInputs>;

/// Keys are here by their 64-bit hash: whole, they take a kilobyte each.
template <typename Pipeline>
class SharedPipelines {
public:
    using Shaders = std::array<u64, 6>;

    struct Entry {
        u64 folded;    ///< the state the pipeline can show
        PipelineInputs inputs;
        Pipeline* pipeline;
        /// The vertex attributes its vertex shader reads, and folded without the others.
        std::optional<std::pair<u32, u64>> bare;
    };

    struct Counts {
        u64 shared;    ///< keys that found a pipeline
        u64 new_shaders;
        u64 new_state;
        u64 new_inputs; ///< the state of one, but other constants or textures
    };

    /// The entry a pipeline for `folded` would repeat. bare(attributes) is `folded` without the
    /// vertex attributes that are not in the mask, or none if they must stay; same(inputs) says
    /// whether a translation would read the same now.
    template <typename Bare, typename Same>
    [[nodiscard]] const Entry* Find(const Shaders& shaders, u64 folded, Bare&& bare, Same&& same) {
        const auto group = groups.find(HashOf(shaders));
        if (group == groups.end()) {
            ++counts.new_shaders;
            return nullptr;
        }
        std::optional<std::pair<u32, std::optional<u64>>> own;
        bool same_state = false;
        for (const Entry& entry : group->second) {
            bool shows = entry.folded == folded;
            if (!shows && entry.bare) {
                if (!own || own->first != entry.bare->first) {
                    own.emplace(entry.bare->first, bare(entry.bare->first));
                }
                shows = own->second && *own->second == entry.bare->second;
            }
            if (!shows) {
                continue;
            }
            same_state = true;
            if (same(entry.inputs)) {
                ++counts.shared;
                return &entry;
            }
        }
        ++(same_state ? counts.new_inputs : counts.new_state);
        return nullptr;
    }

    void Add(const Shaders& shaders, Entry entry) {
        groups[HashOf(shaders)].push_back(std::move(entry));
        ++size;
    }

    [[nodiscard]] const Counts& GetCounts() const noexcept {
        return counts;
    }
    [[nodiscard]] size_t Size() const noexcept {
        return size;
    }
    void ResetCounts() noexcept {
        counts = {};
    }

private:
    [[nodiscard]] static u64 HashOf(const Shaders& shaders) {
        return Common::CityHash64(reinterpret_cast<const char*>(shaders.data()), sizeof(shaders));
    }

    std::unordered_map<u64, std::vector<Entry>> groups;
    Counts counts{};
    size_t size{};
};

} // namespace D3D12
