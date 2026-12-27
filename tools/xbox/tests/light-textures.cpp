// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The checks must run in any configuration: an NDEBUG build would otherwise pass vacuously.
#undef NDEBUG
#include <cassert>
#include <iostream>
#include <utility>
#include "video_core/renderer_d3d12/d3d12_light_textures.h"
using D3D12::LightTextures;
using D3D12::TextureShape;

int main() {
    using u64 = std::uint64_t;
    constexpr TextureShape GROUND{48, 3, 260, 260, 1, 9};
    LightTextures textures;
    int asked = 0;
    const auto sizes = [&] {
        ++asked;
        return std::pair<u64, u64>{640 << 10, 256 << 10};
    };
    for (int i = 0; i < 300; ++i) {
        const u64 saving = textures.Saving(GROUND, sizes);
        assert(saving == 384 << 10);
        textures.Created(GROUND, saving);
    }
    assert(asked == 1 && textures.GetStats().saved_now == 300ULL * (384 << 10));
    // A few of many are drawn to: the shape stays light. One of them goes as it came.
    for (int i = 0; i < 5; ++i) textures.Upgraded(GROUND, 384 << 10);
    assert(textures.Saving(GROUND, sizes) != 0);
    textures.Released(384 << 10);
    assert(textures.GetStats().saved_now == 294ULL * (384 << 10));
    assert(textures.GetStats().created == 300 && textures.GetStats().upgraded == 5);

    // A shape that is usually drawn to is made full after the first few.
    constexpr TextureShape TARGET{27, 3, 400, 225, 1, 1};
    int light = 0;
    for (int i = 0; i < 50; ++i) {
        if (const u64 saving = textures.Saving(TARGET, sizes)) {
            ++light;
            textures.Created(TARGET, saving);
            textures.Upgraded(TARGET, saving);
        }
    }
    assert(light == LightTextures::UPGRADES_MIN);

    // No gain, or a size the device refuses: full.
    const auto ask = [&](u64 full, u64 small, std::uint32_t format) {
        return textures.Saving({format, 3, 64, 64, 1, 1}, [&] { return std::pair{full, small}; });
    };
    assert(ask(65536, 65536, 1) == 0 && ask(65536, 131072, 2) == 0);
    assert(ask(~u64{0}, 4096, 3) == 0 && ask(65536, ~u64{0}, 4) == 0);
    std::cout << "light-textures: PASS\n";
}
