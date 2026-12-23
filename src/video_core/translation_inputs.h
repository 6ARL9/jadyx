// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a shader's translation took from the guest besides its code: words of constant buffers, the
// type and the format of textures, a few registers. The same code with the same answers is
// translated to the same thing, so a pipeline that exists can stand for a new one without
// translating it again (d3d12_shared_pipelines.h). The handle of a texture is not one of them: each
// material has its own, and only what texture it leads to matters. Free of the engines so it can be
// tested on its own (tools/xbox/tests/shared-pipelines.cpp).

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

struct TranslationInputs {
    /// What was asked for, each with its answer. Sorted.
    using Reads = std::vector<std::pair<u64, u32>>;

    [[nodiscard]] static constexpr u64 CbufKey(u32 index, u32 offset) {
        return static_cast<u64>(index) << 32 | offset;
    }

    /// A texture found through one or two words of constant buffers (Shader::HandleKey).
    struct Texture {
        struct Part {
            u64 cbuf;
            u32 shift_left;
            u32 mask;
        };
        Part first;
        std::optional<Part> second;
        std::optional<u32> type;   ///< none: not asked for
        std::optional<u32> format; ///< none: not asked for
    };

    Reads words; ///< by CbufKey: those whose value the translation used
    std::vector<Texture> textures;
    /// Constant buffer words the draw's macro replaces with a draw parameter, of those asked for.
    Reads replacements;
    /// All the macro replaced then, asked for or not. None: not known (from the disk cache).
    std::optional<Reads> replaceable;
    u32 texture_bound{};
    u32 passthrough_mask{};                ///< a geometry shader's only
    std::optional<u32> viewport_transform; ///< none: not asked for

    /// Whether a translation now would get the same answers from `now`: Replaceable(), sorted,
    /// TextureBound(), PassthroughMask(), ViewportTransform(), and one answer for each question,
    /// none if it has no good one: Word(cbuf key), TextureType(handle), TextureFormat(handle). The
    /// cheap ones first.
    template <typename Now>
    [[nodiscard]] bool SameAs(const Now& now) const {
        if (texture_bound != now.TextureBound() || passthrough_mask != now.PassthroughMask() ||
            (viewport_transform && *viewport_transform != now.ViewportTransform()) ||
            !SameReplacements(now.Replaceable())) {
            return false;
        }
        const auto same = [](std::optional<u32> answer, u32 before) {
            return answer && *answer == before;
        };
        for (const auto& [key, value] : words) {
            if (!same(now.Word(key), value)) {
                return false;
            }
        }
        for (const Texture& texture : textures) {
            const auto part = [&now](const Texture::Part& from) -> std::optional<u32> {
                const std::optional<u32> word = now.Word(from.cbuf);
                return word ? std::optional{(*word << from.shift_left) & from.mask} : std::nullopt;
            };
            const std::optional<u32> first = part(texture.first);
            const std::optional<u32> second = texture.second ? part(*texture.second) : 0U;
            if (!first || !second) {
                return false;
            }
            const u32 handle = *first | *second;
            if ((texture.type && !same(now.TextureType(handle), *texture.type)) ||
                (texture.format && !same(now.TextureFormat(handle), *texture.format))) {
                return false;
            }
        }
        return true;
    }

private:
    /// What was replaced must be so now, and nothing else may be that was asked for then and got
    /// no replacement: only what the macro replaced then without being asked, if that is known.
    [[nodiscard]] bool SameReplacements(const Reads& now) const {
        for (const auto& replacement : replacements) {
            if (!std::ranges::binary_search(now, replacement)) {
                return false;
            }
        }
        const auto has = [](const Reads& reads, u64 key) {
            return std::ranges::any_of(reads,
                                       [key](const auto& read) { return read.first == key; });
        };
        return std::ranges::all_of(now, [&](const auto& replacement) {
            return has(replacements, replacement.first) ||
                   (replaceable && has(*replaceable, replacement.first));
        });
    }
};

} // namespace VideoCommon
