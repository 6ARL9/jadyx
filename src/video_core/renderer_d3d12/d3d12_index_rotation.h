// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Flat inputs come from the last vertex of each primitive in most games, and from the first in
// D3D12. A generated geometry stage used to reorder the vertices, but the console garbles the
// inputs of the fragment shader behind it once there are many of them (the near clouds of Tears of
// the Kingdom: 22 to 24 generics, drawn as white stars). Lists of triangles need no stage: their
// indices can name the last vertex first. Plain containers only, so tests build it on its own
// (tools/xbox/tests/index-rotation.cpp).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace D3D12 {

/// (a, b, c) becomes (c, a, b): the same triangle and winding. A `cut` index, if any, ends the
/// triangle being put together, as on the guest; D3D12 has no such thing in a list, so neither the
/// cut nor an unfinished triangle is kept.
inline void RotateTriangles(std::vector<std::uint32_t>& indices,
                            std::optional<std::uint32_t> cut = std::nullopt) {
    std::size_t out = 0;
    std::uint32_t triangle[3];
    std::size_t have = 0;
    for (std::size_t in = 0; in < indices.size(); ++in) {
        const std::uint32_t index = indices[in];
        if (cut && index == *cut) {
            have = 0;
            continue;
        }
        triangle[have++] = index;
        if (have == 3) {
            // Never ahead of the reads: three out for at least three in.
            indices[out++] = triangle[2];
            indices[out++] = triangle[0];
            indices[out++] = triangle[1];
            have = 0;
        }
    }
    indices.resize(out);
}

/// The triangles of a strip as such a list, each with its last vertex first. Every other one has
/// its first two swapped, which keeps the winding of the strip.
inline void StripToRotatedTriangles(std::vector<std::uint32_t>& indices,
                                    std::optional<std::uint32_t> cut,
                                    std::vector<std::uint32_t>& scratch) {
    scratch.clear();
    std::uint32_t before = 0;
    std::uint32_t last = 0;
    std::size_t have = 0; ///< vertices since the start or the last cut
    for (const std::uint32_t index : indices) {
        if (cut && index == *cut) {
            have = 0;
            continue;
        }
        if (have >= 2) {
            const bool odd = (have & 1) != 0;
            scratch.push_back(index);
            scratch.push_back(odd ? last : before);
            scratch.push_back(odd ? before : last);
        }
        before = last;
        last = index;
        ++have;
    }
    indices.swap(scratch);
}

} // namespace D3D12
