// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace D3D12 {

/// A dumped image averaged down to a small RGB picture and written as text, so a log shows it
/// without the .bmp files. Bytes are RGB, rows top to bottom, base64 in lines of LINE characters;
/// byte b holds low + (high - low) * (b / 255)^2, with the range Scale() names (squared: most
/// images are dark, and a linear depth buffer is darker still).
class ImageThumbnail {
public:
    static constexpr std::size_t LINE = 3000; // a multiple of 4: each line decodes alone

    /// Adds expect a width x height image; the picture is at most max_side texels a side.
    void Begin(std::uint32_t width_, std::uint32_t height_, std::uint32_t max_side) {
        if (width_ == 0 || height_ == 0 || max_side == 0) {
            return;
        }
        const std::uint32_t side = std::max(width_, height_);
        step = std::max(1u, (side + max_side - 1) / max_side);
        width = (width_ + step - 1) / step;
        height = (height_ + step - 1) / step;
        sums.assign(std::size_t{width} * height, {});
    }

    [[nodiscard]] bool Active() const noexcept { return !sums.empty(); }
    [[nodiscard]] std::uint32_t Width() const noexcept { return width; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height; }

    void Add(std::uint32_t x, std::uint32_t y, const std::array<float, 4>& rgba) {
        if (sums.empty()) {
            return;
        }
        Cell& cell = sums[std::size_t{y / step} * width + x / step];
        for (std::size_t c = 0; c < 3; ++c) {
            cell.rgb[c] += rgba[c];
        }
        ++cell.count;
    }

    /// The lines of the picture; sets Scale().
    [[nodiscard]] std::vector<std::string> Encode() {
        std::vector<std::array<float, 3>> texels(sums.size());
        low = INFINITY;
        high = -INFINITY;
        for (std::size_t i = 0; i < sums.size(); ++i) {
            for (std::size_t c = 0; c < 3; ++c) {
                const float value =
                    sums[i].count ? static_cast<float>(sums[i].rgb[c] / sums[i].count) : 0.0f;
                texels[i][c] = value;
                low = std::min(low, value);
                high = std::max(high, value);
            }
        }
        const float range = high > low ? high - low : 1.0f;
        std::string bytes;
        bytes.reserve(texels.size() * 3);
        for (const auto& texel : texels) {
            for (const float value : texel) {
                const float unit = std::clamp((value - low) / range, 0.0f, 1.0f);
                bytes.push_back(static_cast<char>(
                    static_cast<unsigned char>(std::sqrt(unit) * 255.0f + 0.5f)));
            }
        }
        std::vector<std::string> lines;
        const std::string text = Base64(bytes);
        for (std::size_t at = 0; at < text.size(); at += LINE) {
            lines.push_back(text.substr(at, LINE));
        }
        return lines;
    }

    /// "low high" of the last Encode().
    [[nodiscard]] std::string Scale() const {
        std::array<char, 64> text{};
        std::snprintf(text.data(), text.size(), "%.6g %.6g", static_cast<double>(low),
                      static_cast<double>(high));
        return text.data();
    }

    [[nodiscard]] static std::string Base64(std::string_view bytes) {
        static constexpr std::string_view digits =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string text;
        text.reserve((bytes.size() + 2) / 3 * 4);
        for (std::size_t i = 0; i < bytes.size(); i += 3) {
            const std::size_t left = std::min<std::size_t>(3, bytes.size() - i);
            std::uint32_t word = 0;
            for (std::size_t b = 0; b < 3; ++b) {
                word = (word << 8) |
                       (b < left ? static_cast<unsigned char>(bytes[i + b]) : 0u);
            }
            for (std::size_t d = 0; d < 4; ++d) {
                text.push_back(d <= left ? digits[(word >> (18 - 6 * d)) & 63] : '=');
            }
        }
        return text;
    }

private:
    struct Cell {
        std::array<double, 3> rgb{};
        std::uint32_t count{};
    };
    std::vector<Cell> sums;
    std::uint32_t width{}, height{}, step{1};
    float low{}, high{};
};

} // namespace D3D12
