// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

#include "common/common_types.h"

namespace VideoCommon::PresentDiag {

/// One thing the game did to an image it shows.
struct PictureDraw {
    enum class Kind : u8 {
        Draw,
        LeftOut, ///< not drawn: its pipeline was still being built, or was refused
        Clear,
    };

    u64 vertex_shader{};
    u64 pixel_shader{};
    u32 vertices{};
    u32 instances{};
    std::array<float, 4> clear_color{};
    Kind kind{};
    bool blend{};
};

/// What it did for one picture.
struct PictureFrame {
    static constexpr u32 KEPT = 6;

    u64 vsync{};
    u64 address{};
    u32 draws{};
    u32 left_out{};
    u32 clears{};
    u64 frame_draws{};    ///< on any image, since the picture before
    u64 frame_left_out{};
    u32 kept{};
    std::array<PictureDraw, KEPT> last{}; ///< the last ones on the picture, in order
};

/// The draws on the images the game shows, picture by picture, for the log of black screens
/// (D3D12::BlackWatch). A game that fades out covers the picture itself or stops drawing the scene;
/// a fault of ours leaves something out of a frame the game drew in full. GPU thread only.
class PictureDraws {
public:
    /// An image shown: everything noted on it until now made this picture.
    /// total_draws and total_left_out count since the game began.
    void Shown(u64 address, u64 vsync, u64 total_draws, u64 total_left_out) {
        Screen* screen = Find(address);
        if (!screen) {
            screen = &*std::ranges::min_element(screens, {}, &Screen::last_shown);
            *screen = {};
            screen->address = address;
        }
        screen->last_shown = ++shown;
        PictureFrame& frame = screen->frame;
        const bool touched = frame.draws != 0 || frame.left_out != 0 || frame.clears != 0;
        if (!touched && count != 0 && Newest().address == address) {
            return; // the same picture again
        }
        frame.vsync = vsync;
        frame.address = address;
        frame.frame_draws = total_draws - last_draws;
        frame.frame_left_out = total_left_out - last_left_out;
        last_draws = total_draws;
        last_left_out = total_left_out;
        history[count++ % history.size()] = frame;
        frame = {};
    }

    /// Whether the image at this address was shown lately.
    [[nodiscard]] bool IsPicture(u64 address) const noexcept {
        return address != 0 && std::ranges::any_of(screens, [address](const Screen& screen) {
                   return screen.address == address;
               });
    }

    void Note(u64 address, const PictureDraw& draw) {
        Screen* const screen = Find(address);
        if (!screen) {
            return;
        }
        PictureFrame& frame = screen->frame;
        switch (draw.kind) {
        case PictureDraw::Kind::Draw:
            ++frame.draws;
            break;
        case PictureDraw::Kind::LeftOut:
            ++frame.left_out;
            break;
        case PictureDraw::Kind::Clear:
            ++frame.clears;
            break;
        }
        if (frame.kept == PictureFrame::KEPT) {
            std::move(frame.last.begin() + 1, frame.last.end(), frame.last.begin());
            --frame.kept;
        }
        frame.last[frame.kept++] = draw;
    }

    /// The picture on screen at a vsync; null when it is too long ago.
    [[nodiscard]] const PictureFrame* At(u64 vsync) const noexcept {
        const size_t stored = std::min(count, history.size());
        for (size_t back = 1; back <= stored; ++back) {
            const PictureFrame& frame = history[(count - back) % history.size()];
            if (frame.vsync <= vsync) {
                return &frame;
            }
        }
        return nullptr;
    }

private:
    struct Screen {
        u64 address{};
        u64 last_shown{};
        PictureFrame frame{};
    };

    [[nodiscard]] Screen* Find(u64 address) noexcept {
        const auto it = std::ranges::find(screens, address, &Screen::address);
        return address != 0 && it != screens.end() ? &*it : nullptr;
    }
    [[nodiscard]] const PictureFrame& Newest() const noexcept {
        return history[(count - 1) % history.size()];
    }

    std::array<Screen, 4> screens{};
    std::array<PictureFrame, 32> history{};
    size_t count{};
    u64 shown{};
    u64 last_draws{};
    u64 last_left_out{};
};

inline PictureDraws picture_draws;

} // namespace VideoCommon::PresentDiag
