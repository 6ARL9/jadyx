// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Pictures a graphics capture writes to the log: size, scale and text of D3D12::ImageThumbnail.
#include "video_core/renderer_d3d12/diagnostics/d3d12_image_thumbnail.h"
#include <cassert>
#include <iostream>
using D3D12::ImageThumbnail;
namespace {
std::string Decode(const std::string& text) {
    std::string bytes;
    std::uint32_t word = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=') break;
        const std::string_view digits =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        word = (word << 6) | static_cast<std::uint32_t>(digits.find(c));
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(static_cast<char>((word >> bits) & 255));
        }
    }
    return bytes;
}
} // namespace
int main() {
    assert(ImageThumbnail::Base64("") == "");
    assert(ImageThumbnail::Base64("M") == "TQ==");
    assert(ImageThumbnail::Base64("Ma") == "TWE=");
    assert(ImageThumbnail::Base64("Man") == "TWFu");
    ImageThumbnail none;
    none.Add(5, 5, {1, 1, 1, 1});
    assert(!none.Active());

    // 1600x900 down to 80 a side: 80x45, 20 texels to a cell; the left half 4.0, the right 0.
    ImageThumbnail picture;
    picture.Begin(1600, 900, 80);
    assert(picture.Active() && picture.Width() == 80 && picture.Height() == 45);
    for (std::uint32_t y = 0; y < 900; ++y)
        for (std::uint32_t x = 0; x < 1600; ++x)
            picture.Add(x, y, {x < 800 ? 4.0f : 0.0f, 1.0f, 0.0f, 1.0f});
    std::string text;
    for (const auto& line : picture.Encode()) {
        assert(line.size() <= ImageThumbnail::LINE && line.size() % 4 == 0);
        text += line;
    }
    assert(picture.Scale() == "0 4");
    const std::string bytes = Decode(text);
    assert(bytes.size() == 80 * 45 * 3);
    assert(static_cast<unsigned char>(bytes[0]) == 255);     // 4.0
    assert(static_cast<unsigned char>(bytes[1]) == 128);     // 1.0 = 4 * (128 / 255)^2
    assert(static_cast<unsigned char>(bytes[79 * 3]) == 0);  // right half
    // Smaller than the picture: kept as it is; an odd size rounds up.
    ImageThumbnail small;
    small.Begin(12, 1, 80);
    assert(small.Width() == 12 && small.Height() == 1);
    small.Begin(1921, 1080, 240);
    assert(small.Width() == 214 && small.Height() == 120);
    std::cout << "PASS image thumbnail: base64, averaging, scale and sizes\n";
}
