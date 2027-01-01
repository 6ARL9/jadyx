// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The draws kept for each picture a game shows (video_core/picture_draws.h).
// g++ -std=c++20 -I src tools/xbox/tests/picture-draws.cpp && ./a.out

#include <cstdio>
#include <cstdlib>

#include "video_core/picture_draws.h"

using namespace VideoCommon::PresentDiag;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("picture-draws FAIL line %d: %s\n", __LINE__, #condition);                 \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

int main() {
    PictureDraws pictures;
    using Kind = PictureDraw::Kind;
    const u64 images[3]{0x1000, 0x2000, 0x3000};
    CHECK(!pictures.IsPicture(0));
    CHECK(!pictures.IsPicture(images[0]));
    CHECK(pictures.At(10) == nullptr);
    pictures.Note(images[0], {}); // nothing shown yet: not kept

    u64 total = 0;
    u64 left_out = 0;
    for (u64 vsync = 1; vsync <= 200; ++vsync) {
        const u64 image = images[vsync % 3];
        total += 1400;
        // The game draws the next picture while this one waits to be shown.
        if (vsync > 3) {
            for (u32 draw = 0; draw < 9; ++draw) {
                pictures.Note(image, {.vertex_shader = vsync, .vertices = draw});
            }
            pictures.Note(images[(vsync + 1) % 3], {.kind = Kind::Clear});
        }
        if (vsync == 150) {
            ++left_out;
            pictures.Note(image, {.pixel_shader = 7, .kind = Kind::LeftOut});
        }
        pictures.Shown(image, vsync * 2, total, left_out);
        if (vsync == 150) {
            // Shown again at the next refresh, with nothing new on it.
            pictures.Shown(image, vsync * 2 + 1, total, left_out);
        }
        CHECK(pictures.IsPicture(image));
        const PictureFrame* const now = pictures.At(vsync * 2 + 1);
        CHECK(now && now->vsync == vsync * 2 && now->address == image);
        CHECK(now->frame_draws == 1400);
        if (vsync > 4) {
            CHECK(now->draws == 9 && now->clears == 1);
            CHECK(now->kept == PictureFrame::KEPT);
            const PictureDraw& last = now->last[PictureFrame::KEPT - 1];
            if (vsync == 150) {
                CHECK(now->left_out == 1 && now->frame_left_out == 1);
                CHECK(last.kind == Kind::LeftOut && last.pixel_shader == 7);
            } else {
                CHECK(now->left_out == 0 && now->frame_left_out == 0);
                CHECK(last.vertices == 8 && last.vertex_shader == vsync);
                CHECK(now->last[0].vertices == 3);
            }
        }
        if (vsync > 12) {
            const PictureFrame* const before = pictures.At((vsync - 10) * 2);
            CHECK(before && before->vsync == (vsync - 10) * 2);
        }
        if (vsync > 60) {
            CHECK(pictures.At(vsync * 2 - 100) == nullptr); // too long ago
        }
    }
    // A picture of another size takes the place of the one shown longest ago.
    pictures.Shown(0x4000, 500, total, left_out);
    pictures.Shown(0x5000, 502, total, left_out);
    CHECK(pictures.IsPicture(0x4000) && pictures.IsPicture(0x5000));
    CHECK(pictures.At(502)->address == 0x5000 && pictures.At(501)->address == 0x4000);
    std::printf("picture-draws PASS\n");
}
