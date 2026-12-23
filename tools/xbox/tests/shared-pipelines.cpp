// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Which draws may take the pipeline of another: against a made-up translator whose result depends
// on the state a pipeline shows and on what it reads from the guest, and on nothing else.
// clang++ -std=c++20 -O2 -I src tools/xbox/tests/shared-pipelines.cpp src/common/cityhash.cpp
//   && ./a.out

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <type_traits>
#include <vector>

#include "video_core/renderer_d3d12/d3d12_shared_pipelines.h"

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                       \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

namespace {

using VideoCommon::TranslationInputs;

struct Key {
    std::array<u64, 6> shaders{};
    u32 blend{};     ///< always shown
    u32 alpha_ref{}; ///< never shown
    std::array<u32, 4> attributes{};

    [[nodiscard]] u64 Hash() const {
        return Common::CityHash64(reinterpret_cast<const char*>(this), sizeof(*this));
    }
};
static_assert(std::has_unique_object_representations_v<Key>);

Key Fold(Key key) {
    key.alpha_ref = 0;
    return key;
}

/// Shader s reads the attributes in the bits of s.
u32 AttributesOf(const Key& key) {
    return static_cast<u32>(key.shaders[1] & 0xF);
}

u64 Bare(const Key& folded, u32 attributes) {
    Key bare = folded;
    for (u32 i = 0; i < 4; ++i) {
        if (((attributes >> i) & 1) == 0) bare.attributes[i] = 0;
    }
    return bare.Hash();
}

/// What a translation of the made-up guest reads: the word at 0 says which of two others makes the
/// handle of a texture, with a sampler's word on top of it.
struct Guest {
    std::map<u64, u32> cbuf;
    std::map<u32, u32> textures; ///< types by the low byte of a handle
    TranslationInputs::Reads replaced; ///< sorted
    u32 bound{2};
    u32 viewport{1};

    u32 TextureBound() const { return bound; }
    u32 PassthroughMask() const { return 0; }
    u32 ViewportTransform() const { return viewport; }
    TranslationInputs::Reads Replaceable() const { return replaced; }
    std::optional<u32> Word(u64 key) const {
        const auto found = cbuf.find(key);
        return found == cbuf.end() ? std::nullopt : std::optional{found->second};
    }
    std::optional<u32> TextureType(u32 handle) const {
        const auto found = textures.find(handle & 0xFF);
        return found == textures.end() ? 0 : found->second;
    }
    std::optional<u32> TextureFormat(u32 handle) const { return (handle & 0xFF) % 3; }
};

struct Pipeline {
    std::vector<u32> code;
    u32 attributes;
};

struct Translation {
    std::vector<u32> code;
    TranslationInputs inputs;
};

Translation Translate(const Key& key, const Guest& guest) {
    Translation out;
    TranslationInputs& inputs = out.inputs;
    const auto replacement = [&](u64 at) -> std::optional<u32> {
        for (const auto& read : guest.replaced) {
            if (read.first == at) {
                inputs.replacements.push_back(read);
                return 1000 + read.second;
            }
        }
        return std::nullopt;
    };
    const auto use = [&](u64 at) {
        if (const auto parameter = replacement(at)) return *parameter;
        const u32 value = guest.Word(at).value_or(0);
        inputs.words.emplace_back(at, value);
        return value;
    };
    const u32 chooser = use(0) & 1;
    const u32 handle = (*guest.Word(1 + chooser) & 0xFFFFF) | (*guest.Word(3) << 20 & 0xFFF00000);
    const u32 type = *guest.TextureType(handle);
    TranslationInputs::Texture& texture = inputs.textures.emplace_back();
    texture.first = {1 + chooser, 0, 0xFFFFF};
    texture.second = {3, 20, 0xFFF00000};
    texture.type = type;
    out.code = {static_cast<u32>(key.shaders[1]), static_cast<u32>(key.shaders[5]), key.blend,
                chooser, type, guest.bound};
    if (type == 1) {
        texture.format = guest.TextureFormat(handle);
        out.code.push_back(*texture.format);
    }
    for (u32 i = 0; i < 4; ++i) {
        if ((AttributesOf(key) >> i) & 1) out.code.push_back(key.attributes[i]);
    }
    if (key.shaders[5] == 0) {
        out.code.push_back(guest.viewport);
        inputs.viewport_transform = guest.viewport;
    }
    std::ranges::sort(inputs.words);
    std::ranges::sort(inputs.replacements);
    inputs.replaceable = guest.replaced;
    inputs.texture_bound = guest.bound;
    return out;
}

/// Draws at random: whatever pipeline a draw is given is the one a translation would make now.
void TestDraws(bool from_disk) {
    std::mt19937 random{from_disk ? 7U : 3U};
    D3D12::SharedPipelines<Pipeline> shared;
    std::vector<std::unique_ptr<Pipeline>> pipelines;
    u32 translated = 0;
    constexpr u32 DRAWS = 40000;
    for (u32 draw = 0; draw < DRAWS; ++draw) {
        Key key;
        key.shaders[1] = 1 + random() % 15;
        key.shaders[5] = random() % 3;
        key.blend = random() % 3;
        key.alpha_ref = random();
        for (u32& attribute : key.attributes) attribute = random() % 2;
        Guest guest;
        // Every material has handles of its own.
        guest.cbuf = {{0, random() % 2}, {1, random()}, {2, random()}, {3, random()}};
        for (u32 texture = 0; texture < 256; ++texture) guest.textures[texture] = random() % 2;
        guest.viewport = random() % 2;
        guest.bound = random() % 20 == 0 ? 3 : 2;
        for (u64 at = 0; at < 9; at += 4) {
            if (random() % 8 == 0) guest.replaced.emplace_back(at, random() % 2);
        }
        const Key folded = Fold(key);
        const auto* const entry = shared.Find(
            key.shaders, folded.Hash(),
            [&](u32 attributes) { return std::optional{Bare(folded, attributes)}; },
            [&](const D3D12::PipelineInputs& inputs) {
                return inputs.size() == 1 && inputs[0].SameAs(guest);
            });
        Translation now = Translate(key, guest);
        if (entry) {
            CHECK(entry->pipeline->code == now.code);
            continue;
        }
        ++translated;
        pipelines.push_back(std::make_unique<Pipeline>(now.code, AttributesOf(key)));
        if (from_disk) now.inputs.replaceable.reset();
        shared.Add(key.shaders,
                   {.folded = folded.Hash(),
                    .inputs = {now.inputs},
                    .pipeline = pipelines.back().get(),
                    .bare = std::pair{AttributesOf(key), Bare(folded, AttributesOf(key))}});
    }
    const auto& counts = shared.GetCounts();
    CHECK(counts.shared + translated == DRAWS);
    CHECK(counts.new_shaders + counts.new_state + counts.new_inputs == translated);
    CHECK(shared.Size() == translated);
    std::printf("%s: %u draws, %u translated\n", from_disk ? "from disk" : "live", DRAWS,
                translated);
    // The draws' keys never repeat (alpha_ref): without sharing, each would be translated.
    CHECK(translated < DRAWS / 2);
}

void TestInputs() {
    Guest guest;
    guest.cbuf = {{0, 1}, {2, 5}, {3, 9}};
    guest.textures = {{5, 1}, {6, 1}, {8, 1}, {7, 0}};
    Key key;
    key.shaders[1] = 1;
    key.shaders[5] = 1;
    const TranslationInputs inputs = Translate(key, guest).inputs;
    CHECK(inputs.SameAs(guest));
    Guest other = guest;
    other.cbuf[1] = 9; // not read
    other.viewport = 0; // nor this
    other.cbuf[2] = 8; // another texture of the same type and format
    other.cbuf[3] = 77; // with another sampler
    CHECK(inputs.SameAs(other));
    other.cbuf[2] = 6; // another format
    CHECK(!inputs.SameAs(other));
    other.cbuf[2] = 7; // another type
    CHECK(!inputs.SameAs(other));
    other = guest;
    other.cbuf[0] = 3; // its value is used
    CHECK(!inputs.SameAs(other));
    other = guest;
    other.cbuf.erase(2); // no such buffer now
    CHECK(!inputs.SameAs(other));
    other = guest;
    other.replaced = {{0, 0}}; // read as it was
    CHECK(!inputs.SameAs(other));
    other.replaced = {{40, 0}}; // not known to be read
    CHECK(!inputs.SameAs(other));
    guest.replaced = {{40, 0}}; // now known not to be
    const TranslationInputs with = Translate(key, guest).inputs;
    CHECK(with.SameAs(other) && with.replacements.empty());
    other.replaced = {{40, 1}};
    CHECK(with.SameAs(other));
    other.replaced.clear();
    CHECK(with.SameAs(other));
    guest.replaced = {{0, 1}};
    const TranslationInputs replaced = Translate(key, guest).inputs;
    CHECK(replaced.SameAs(guest) && replaced.replacements.size() == 1);
    guest.replaced = {{0, 0}};
    CHECK(!replaced.SameAs(guest));
    guest.replaced.clear();
    CHECK(!replaced.SameAs(guest));
}

} // Anonymous namespace

int main() {
    TestInputs();
    TestDraws(false);
    TestDraws(true);
    std::puts("PASS");
}
