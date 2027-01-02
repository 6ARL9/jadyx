// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What the screen shows while a game goes black (host_shaders/d3d12_picture_keep.comp), on the
// CPU: picture-keep.py turns the shader into the C++ this includes.
// python3 -I tools/xbox/tests/picture-keep.py

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

using uint = std::uint32_t;
struct vec3 {
    float r{}, g{}, b{};
    vec3() = default;
    explicit vec3(float v) : r{v}, g{v}, b{v} {}
    vec3(float r_, float g_, float b_) : r{r_}, g{g_}, b{b_} {}
};
vec3 operator*(vec3 v, float s) { return {v.r * s, v.g * s, v.b * s}; }
vec3 operator+(vec3 v, vec3 w) { return {v.r + w.r, v.g + w.g, v.b + w.b}; }
vec3 operator-(vec3 v, vec3 w) { return {v.r - w.r, v.g - w.g, v.b - w.b}; }
struct vec4 {
    union {
        struct {
            float x, y, z, w;
        };
        vec3 rgb;
    };
    vec4(vec3 c, float a_) : x{c.r}, y{c.g}, z{c.b}, w{a_} {}
    vec4(float x_, float y_, float z_, float w_) : x{x_}, y{y_}, z{z_}, w{w_} {}
};
struct ivec2 {
    int x{}, y{};
    ivec2(int x_, int y_) : x{x_}, y{y_} {}
};
struct uvec3 {
    uint x{}, y{}, z{};
};

constexpr uint W = 200, H = 116;
struct Image {
    std::vector<vec3> texels = std::vector<vec3>(W * H);
    vec3& At(uint x, uint y) { return texels[y * W + x]; }
};
using sampler2D = Image*;
using image2D = Image*;
vec4 texelFetch(sampler2D image, ivec2 p, int) {
    if (p.x < 0 || p.y < 0 || p.x >= int(W) || p.y >= int(H)) std::abort();
    return {image->texels[p.y * W + p.x], 1.0f};
}
float levels = 255.0f; ///< of the image written: 1023 when gradients are made smooth
float Unorm(float v) { return std::floor(std::clamp(v, 0.0f, 1.0f) * levels + 0.5f) / levels; }
void imageStore(image2D image, ivec2 p, vec4 v) {
    image->texels[p.y * W + p.x] = {Unorm(v.rgb.r), Unorm(v.rgb.g), Unorm(v.rgb.b)};
}
void atomicAdd(uint& word, uint value) { word += value; }
float uintBitsToFloat(uint v) { return std::bit_cast<float>(v); }
uint floatBitsToUint(float v) { return std::bit_cast<uint>(v); }
using std::max;
using std::min;
using std::abs;
using std::pow;
using std::exp2;
using std::floor;
using std::log2;
int clamp(int v, int low, int high) { return min(max(v, low), high); }
float clamp(float v, float low, float high) { return min(max(v, low), high); }
vec3 clamp(vec3 v, vec3 low, vec3 high) {
    return {clamp(v.r, low.r, high.r), clamp(v.g, low.g, high.g), clamp(v.b, low.b, high.b)};
}
float smoothstep(float a, float b, float v) {
    const float t = clamp((v - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
uvec3 gl_GlobalInvocationID;

namespace Shader {
#include "picture_keep_shader.inc"
}

int failures = 0;
#define CHECK(condition, ...)                                                                      \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("FAIL line %d: %s | ", __LINE__, #condition);                              \
            std::printf(__VA_ARGS__);                                                              \
            std::printf("\n");                                                                     \
            ++failures;                                                                            \
        }                                                                                          \
    } while (false)

float Mean(const Image& image) {
    double sum = 0;
    for (const vec3& t : image.texels) sum += 255.0 * (0.21 * t.r + 0.71 * t.g + 0.08 * t.b);
    return float(sum / image.texels.size());
}
float Differ(const Image& a, const Image& b) {
    float most = 0;
    for (size_t i = 0; i < a.texels.size(); ++i) {
        most = std::max({most, std::fabs(a.texels[i].r - b.texels[i].r),
                         std::fabs(a.texels[i].g - b.texels[i].g),
                         std::fabs(a.texels[i].b - b.texels[i].b)});
    }
    return most * 255.0f;
}

constexpr float FLOOR = 0.65f;
constexpr float CHANGE = 900.0f;

struct Screen {
    float floor = FLOOR;
    bool smooth = false;
    std::vector<uint> state = std::vector<uint>(Shader::STATE_END);
    Image shown[2], kept, leaving;
    uint current = 0;
    bool first = true;
    float ms = 16.7f;
    /// One picture of the game: what the console runs for it.
    Image& Picture(Image& after, Image* before = nullptr) {
        using namespace Shader;
        words = state.data();
        width = W;
        height = H;
        elapsed_ms = ms;
        limit_ms = 12000.0f;
        sparse_share = 0.10f;
        floor_level = floor;
        change_ms = CHANGE;
        flags = (before ? HAS_BEFORE : 0u) | (first ? RESET : 0u) | (smooth ? SMOOTH : 0u);
        first = false;
        after_layer = &after;
        before_layer = before ? before : nullptr;
        last_shown = &shown[current];
        Shader::kept = &kept;
        Shader::leaving = nullptr;
        const auto run = [](uint which, uint x_count, uint y_count) {
            stage = which;
            for (uint y = 0; y < y_count; ++y)
                for (uint x = 0; x < x_count; ++x) {
                    gl_GlobalInvocationID = {x, y, 0};
                    Shader::main_();
                }
        };
        run(STAGE_MEASURE, (W + 63) / 64 * 8, (H + 63) / 64 * 8);
        run(STAGE_SETTLE, 8, 8);
        dest = &leaving;
        run(STAGE_LEAVE, W, H);
        Shader::leaving = &leaving;
        dest = &shown[1 - current];
        levels = smooth ? 1023.0f : 255.0f;
        run(STAGE_SHOW, W, H);
        levels = 255.0f;
        dest = &kept;
        Shader::kept = nullptr;
        run(STAGE_KEEP, W, H);
        current = 1 - current;
        return shown[current];
    }
    uint Mode() const { return state[Shader::MODE]; }
    float Float(uint index) const { return std::bit_cast<float>(state[index]); }
};

/// A lit scene that moves: a gradient, stripes and noise, of this brightness.
Image Scene(int seed, int frame, float bright) {
    Image image;
    uint noise = uint(seed) * 7919u + uint(frame) * 104729u + 1u;
    for (uint y = 0; y < H; ++y)
        for (uint x = 0; x < W; ++x) {
            noise = noise * 1664525u + 1013904223u;
            const float stripes = ((x + uint(frame) * 2 + uint(seed) * 13) / 16 + y / 12) % 2 ? 1.0f : 0.35f;
            const float v = bright * stripes * (0.5f + 0.5f * y / H) + 0.03f * bright * ((noise >> 24) / 255.0f);
            image.At(x, y) = {Unorm(v), Unorm(v * (seed % 2 ? 0.8f : 0.6f)), Unorm(v * 0.9f)};
        }
    return image;
}
Image Layered(const Image& under, vec3 color, float alpha) {
    Image image = under;
    for (vec3& t : image.texels) {
        t = {Unorm(t.r * (1 - alpha) + color.r * alpha), Unorm(t.g * (1 - alpha) + color.g * alpha),
             Unorm(t.b * (1 - alpha) + color.b * alpha)};
    }
    return image;
}
/// The same in linear light, as a game with an sRGB target blends.
Image Darkened(const Image& under, float left) {
    const auto one = [left](float v) {
        const float linear = left * (v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f));
        return Unorm(linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1 / 2.4f) - 0.055f);
    };
    Image image = under;
    for (vec3& t : image.texels) t = {one(t.r), one(t.g), one(t.b)};
    return image;
}
/// Lines of text on pure black, covering about this share of the picture.
Image Text(float share) {
    Image image;
    const uint wanted = uint(share * W * H);
    uint lit = 0;
    for (uint y = 20; y < H - 10 && lit < wanted; ++y) {
        if (y % 14 > 8) continue;
        for (uint x = 30; x < W - 30 && lit < wanted; x += 1) {
            if ((x * 7 + y * 3) % 11 < 5) {
                image.At(x, y) = vec3(230.0f / 255.0f);
                ++lit;
            }
        }
    }
    return image;
}

const vec3 BLACK{};

int main() {
    Image nothing;
    for (const float ms : {16.7f, 33.4f}) { // a game at 60 and at 30
        Screen screen;
        screen.ms = ms;
        const auto pictures = [ms](float duration) { return int(duration / ms + 0.5f); };
        // Boot: black, a logo, black, another: the first one stays up in between.
        for (int i = 0; i < pictures(500); ++i) screen.Picture(nothing);
        CHECK(screen.Mode() == Shader::RELEASED, "mode %u", screen.Mode());
        Image logo = Text(0.03f), logo2 = Text(0.05f);
        for (int i = 0; i < pictures(1000); ++i) screen.Picture(logo);
        CHECK(Differ(screen.shown[screen.current], logo) == 0, "logo");
        for (int i = 0; i < pictures(1000); ++i) {
            const float luma = Mean(screen.Picture(nothing));
            CHECK(luma > 0.97f * FLOOR * Mean(logo), "between logos %f", luma);
        }
        for (int i = 0; i < pictures(1200); ++i) screen.Picture(logo2);
        CHECK(Differ(screen.shown[screen.current], logo2) == 0, "logo2");

        // A scene: shown as it is, to the last bit.
        for (int i = 0; i < 40; ++i) {
            Image scene = Scene(1, i, 0.6f);
            Image& out = screen.Picture(scene, &scene);
            if (i >= 2) CHECK(Differ(out, scene) == 0, "scene %d %f", i, Differ(out, scene));
        }
        // Its own fade under a layer, over the running scene: as dark as the floor, no darker.
        const float lit = Mean(Scene(1, 40, 0.6f));
        const int fade = pictures(250);
        for (int i = 1; i <= fade; ++i) {
            Image scene = Scene(1, 40 + i, 0.6f);
            const float left = 1.0f - float(i) / fade;
            Image after = Layered(scene, BLACK, 1.0f - left);
            Image& out = screen.Picture(after, &scene);
            const Image wanted = Layered(scene, BLACK, (1.0f - FLOOR) * (1.0f - left));
            if (i < fade) CHECK(Differ(out, wanted) <= 2, "fade out %d %f", i, Differ(out, wanted));
        }
        // 4.9 s black, with the next scene half made under it: the last good picture, still.
        for (int i = 0; i < pictures(4900); ++i) {
            Image scene = Scene(2, i, 0.2f);
            const float luma = Mean(screen.Picture(nothing, i % 3 ? &scene : &nothing));
            CHECK(luma > 0.95f * FLOOR * lit && luma < 1.1f * FLOOR * lit, "held %d %f", i, luma);
        }
        // The next scene fades in: over it little by little, from its first picture on.
        float weight = 0;
        for (int i = 1; i <= pictures(1100); ++i) {
            Image scene = Scene(3, i, 0.5f);
            Image after = Layered(scene, BLACK, std::max(0.0f, 1.0f - float(i) / fade));
            Image& out = screen.Picture(after, &scene);
            if (i > 1) CHECK(screen.Mode() == Shader::LIVE, "next scene %d hidden", i);
            const float now = screen.Float(Shader::WEIGHT);
            if (i > 2) CHECK(now > weight || now == 1, "next scene stops at %d: %f", i, now);
            weight = now;
            CHECK(Mean(out) > 0.95f * FLOOR * std::min(lit, Mean(scene)), "fade in %d %f", i, Mean(out));
            if (i * ms > CHANGE + 3 * ms) CHECK(Differ(out, scene) == 0, "new scene %d %f", i, Differ(out, scene));
        }
        // A cut through two black pictures with no layer.
        for (int i = 0; i < 2; ++i) CHECK(Mean(screen.Picture(nothing)) > 30, "cut %d", i);
        // A fade in without a layer to tell.
        float least = 255;
        for (int i = 1; i <= pictures(1000); ++i) {
            Image scene = Layered(Scene(4, i, 0.6f), BLACK, std::max(0.0f, 1.0f - float(i) / fade));
            least = std::min(least, Mean(screen.Picture(scene)));
        }
        CHECK(least > 20, "bare fade in, least %f", least);
        for (int i = 0; i < 40; ++i) {
            Image scene = Scene(4, 100 + i, 0.6f);
            Image& out = screen.Picture(scene);
            if (i > 25) CHECK(Differ(out, scene) == 0, "after it %d", i);
        }
        // A loading screen: text on black goes over the dimmed last picture.
        Image loading = Text(0.05f);
        for (int i = 0; i < pictures(5000); ++i) {
            Image& out = screen.Picture(loading, i % 2 ? &loading : nullptr);
            CHECK(Mean(out) > 20, "loading %d %f", i, Mean(out));
            if (i * ms > 900) {
                for (uint p = 0; p < W * H; ++p) {
                    if (loading.texels[p].r > 0.5f && std::fabs(out.texels[p].r - loading.texels[p].r) > 0.01f) {
                        CHECK(false, "text lost at %u", p);
                        break;
                    }
                }
            }
        }
        CHECK(screen.Mode() == Shader::SPARSE, "mode %u", screen.Mode());
        // It fades out too, then black, then a scene.
        for (int i = 0; i < pictures(800); ++i) CHECK(Mean(screen.Picture(nothing)) > 20, "after loading");
        for (int i = 0; i < 60; ++i) {
            Image scene = Scene(5, i, 0.6f);
            screen.Picture(scene, &scene);
        }
        // A white flash, a tint and bars are the game's. (The dark purple stops before it is as
        // good as a fade to black.)
        for (const vec3 color : {vec3(1, 1, 1), vec3(0.4f, 0, 0.6f), vec3(0.15f, 0, 0.2f)}) {
            for (int i = 0; i < 17; ++i) {
                Image scene = Scene(5, 20 + i, 0.6f);
                Image after = Layered(scene, color, 0.3f + 0.02f * i);
                Image& out = screen.Picture(after, &scene);
                if (i > 10) CHECK(Differ(out, after) == 0, "tint %d %f", i, Differ(out, after));
            }
        }
        for (int i = 0; i < 20; ++i) {
            Image scene = Scene(5, 60 + i, 0.6f);
            Image after = scene;
            for (uint y = 0; y < H; ++y)
                for (uint x = 0; x < W; ++x)
                    if (y < 20 || y >= H - 20) after.At(x, y) = BLACK;
            Image& out = screen.Picture(after, &scene);
            if (i > 10) CHECK(Differ(out, after) == 0, "bars %d %f", i, Differ(out, after));
        }
        // A background the game darkens and leaves so is shown so in the end.
        for (int i = 0; i < pictures(4000); ++i) {
            Image scene = Scene(6, i, 0.6f);
            Image after = Layered(scene, BLACK, 0.4f);
            Image& out = screen.Picture(after, &scene);
            if (i * ms > 2000) CHECK(Differ(out, after) == 0, "resting %d %f", i, Differ(out, after));
        }
        // Every other picture black: no flicker.
        for (int i = 0; i < 40; ++i) {
            Image scene = Scene(6, i, 0.6f);
            const float luma = Mean(screen.Picture(i % 2 ? nothing : scene));
            CHECK(i < 20 || luma > 0.9f * FLOOR * Mean(scene), "flicker %d %f", i, luma);
        }
        // A dark cave is a scene.
        for (int i = 0; i < pictures(3000); ++i) {
            Image cave = Scene(7, i, 0.045f);
            Image& out = screen.Picture(cave, &cave);
            if (i * ms > 700) CHECK(Differ(out, cave) == 0, "cave %d %f", i, Differ(out, cave));
        }
        // Zelda's fades, 103 91 75 52 27 black, blended in linear light: with its layer seen and
        // without, and the next scene the same way. Nothing darkens on the screen.
        for (const bool layer : {true, false}) {
            for (int i = 0; i < 40; ++i) {
                Image scene = Scene(9, i / 4, 0.8f);
                screen.Picture(scene, &scene);
            }
            const float bright = Mean(Scene(9, 10, 0.8f));
            int step = 0;
            for (const float left : {0.77f, 0.5f, 0.22f, 0.05f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}) {
                Image scene = Scene(9, 10 + step / 4, 0.8f);
                Image after = Darkened(scene, left);
                const float luma = Mean(screen.Picture(after, layer ? &scene : nullptr));
                CHECK(luma > 0.93f * FLOOR * bright, "linear fade %d step %d: %f of %f", layer, step, luma, bright);
                ++step;
            }
            least = 255;
            for (int i = 0; i < 60; ++i) {
                Image scene = Scene(10, i / 4, 0.7f);
                const float left = std::min(1.0f, 0.03f * (i + 1) * (i + 1));
                Image after = Darkened(scene, left);
                Image& out = screen.Picture(after, layer ? &scene : nullptr);
                least = std::min(least, Mean(out));
                if (i > 57) CHECK(Differ(out, scene) == 0, "linear fade in %d %f", i, Differ(out, scene));
            }
            CHECK(least > 0.4f * bright, "linear fade in %d least %f of %f", layer, least, bright);
        }
        // Lights that go out and stay so, and a slow nightfall: the game's, soon after.
        for (int i = 0; i < 40; ++i) {
            Image scene = Scene(11, i / 4, 0.8f);
            Image after = Layered(scene, BLACK, i < 10 ? 0.0f : 0.5f);
            Image& out = screen.Picture(after);
            if (i > 22) CHECK(Differ(out, after) == 0, "lights out %d %f", i, Differ(out, after));
        }
        for (int i = 0; i < 100; ++i) {
            Image scene = Layered(Scene(11, i / 4, 0.8f), BLACK, 0.5f + 0.004f * i);
            Image& out = screen.Picture(scene);
            CHECK(Differ(out, scene) == 0, "nightfall %d %f", i, Differ(out, scene));
        }
        // A place so dark that little of it is lit, reached on foot: no still picture over it.
        for (int i = 0; i < 120; ++i) {
            Image scene = Scene(12, i, 0.5f);
            const float reach = std::max(0.02f, 1.0f - 0.01f * i); // the lit part of it shrinks
            for (uint y = 0; y < H; ++y)
                for (uint x = 0; x < W; ++x)
                    if (x > reach * W) scene.At(x, y) = BLACK;
            Image& out = screen.Picture(scene);
            if (i > 20) CHECK(Differ(out, scene) == 0, "dark place %d %f", i, Differ(out, scene));
        }
        for (int i = 0; i < 30; ++i) {
            Image scene = Scene(12, i, 0.5f);
            screen.Picture(scene);
        }
        // A game that stays black ends up black.
        for (int i = 0; i < pictures(12600); ++i) screen.Picture(nothing);
        CHECK(Mean(screen.shown[screen.current]) < 0.5f, "released %f", Mean(screen.shown[screen.current]));
        for (int i = 0; i < 60; ++i) {
            Image scene = Scene(8, i, 0.6f);
            Image& out = screen.Picture(scene);
            if (i > 55) CHECK(Differ(out, scene) == 0, "back %d", i);
        }
    }
    // The game's fades as they are (floor 0): every picture to the last bit, black and all. Only a
    // black out of nowhere is covered.
    for (const float ms : {16.7f, 33.4f}) {
        for (const bool layer : {true, false}) {
            Screen screen;
            screen.ms = ms;
            screen.floor = 0;
            int at = 0;
            const auto same = [&](Image& after, Image* before, const char* what) {
                Image& out = screen.Picture(after, before);
                CHECK(Differ(out, after) == 0, "%s %d at %.0f ms: %f", what, at, ms, Differ(out, after));
                ++at;
            };
            const int fade = int(300 / ms);
            for (int round = 0; round < 3; ++round) {
                for (int i = 0; i < 30; ++i) { Image a = Scene(1, i, 0.6f); same(a, &a, "scene"); }
                for (int i = 1; i <= fade; ++i) {
                    Image a = Scene(1, 30 + i, 0.6f), after = Layered(a, BLACK, float(i) / fade);
                    same(after, layer ? &a : nullptr, "fade out");
                }
                for (int i = 0; i < int((round == 1 ? 4900 : 200) / ms); ++i) same(nothing, nullptr, "black");
                for (int i = 1; i <= fade; ++i) {
                    Image b = Scene(2, i, 0.5f), after = Layered(b, BLACK, 1 - float(i) / fade);
                    same(after, layer ? &b : nullptr, "fade in");
                }
                // A loading screen: text on black, black, text again, black, the scene.
                for (int i = 1; i <= fade; ++i) { Image b = Layered(Scene(2, i, 0.5f), BLACK, float(i) / fade); same(b, nullptr, "fade out"); }
                Image text = Text(0.03f);
                for (int i = 0; i < 20; ++i) same(text, nullptr, "text");
                for (int i = 0; i < 5; ++i) same(nothing, nullptr, "black");
                for (int i = 0; i < 20; ++i) same(text, nullptr, "text");
                for (int i = 0; i < 9; ++i) same(nothing, nullptr, "black");
            }
            // A short fade of a game that shows each picture twice, still lit at its last step.
            for (int i = 0; i < 20; ++i) { Image a = Scene(3, i, 0.6f); same(a, &a, "scene"); }
            for (int i = 1; i <= 8; ++i) {
                Image a = Layered(Scene(3, 19, 0.6f), BLACK, float((i + 1) / 2) / 5);
                same(a, nullptr, "short fade");
            }
            for (int i = 0; i < 12; ++i) same(nothing, nullptr, "black after a short fade");
            // Black from one picture to the next in a lit scene.
            for (const int blacks : {1, 2, 5, 40}) {
                for (int i = 0; i < 30; ++i) { Image a = Scene(3, i, 0.6f); same(a, &a, "scene"); }
                const float lit = Mean(Scene(3, 29, 0.6f));
                for (int i = 0; i < blacks; ++i) {
                    const float luma = Mean(screen.Picture(nothing));
                    CHECK(luma > 0.95f * lit, "sudden black %d of %d: %f of %f", i, blacks, luma, lit);
                }
                for (int i = 0; i < 20; ++i) {
                    Image a = Scene(3, 30 + i, 0.6f);
                    Image& out = screen.Picture(a, &a);
                    CHECK(Mean(out) > 0.9f * lit, "back from it %d: %f", i, Mean(out));
                    if (i > 14) CHECK(Differ(out, a) == 0, "back from it %d: %f", i, Differ(out, a));
                }
            }
        }
    }
    // How smoothly a scene gives way to another, both still: the largest change of one picture, as
    // a share of the change in all. 0.13 s took 13% a picture, and was felt as a jump.
    for (const float ms : {16.7f, 33.4f}) {
        for (const float black_ms : {67.0f, 300.0f, 2500.0f}) {
            for (const bool layer : {true, false}) {
                Screen screen;
                screen.ms = ms;
                Image a = Scene(1, 0, 0.6f), b = Scene(4, 50, 0.6f);
                for (int i = 0; i < 20; ++i) screen.Picture(a, &a);
                Image last = screen.shown[screen.current];
                float most = 0, darkest = 255;
                const auto step = [&](Image& after, Image* before) {
                    Image& out = screen.Picture(after, before);
                    double sum = 0;
                    for (size_t p = 0; p < last.texels.size(); ++p) sum += std::fabs(out.texels[p].r - last.texels[p].r);
                    most = std::max(most, float(sum / last.texels.size()));
                    darkest = std::min(darkest, Mean(out));
                    last = out;
                };
                const int fade = int(300 / ms);
                for (int i = 1; i < fade; ++i) { Image after = Layered(a, BLACK, float(i) / fade); step(after, layer ? &a : nullptr); }
                for (int i = 0; i < int(black_ms / ms + 0.5f); ++i) step(nothing, nullptr);
                for (int i = 1; i < fade; ++i) { Image after = Layered(b, BLACK, 1 - float(i) / fade); step(after, layer ? &b : nullptr); }
                for (int i = 0; i < 70; ++i) step(b, &b);
                double whole = 0;
                for (size_t p = 0; p < a.texels.size(); ++p) whole += std::fabs(a.texels[p].r - b.texels[p].r);
                const float share = most / float(whole / a.texels.size());
                std::printf("black %4.0f ms, %2.0f fps, %s: largest step %4.1f%%, darkest %2.0f%%\n", black_ms, 1000 / ms,
                            layer ? "layer   " : "no layer", 100 * share, 100 * darkest / std::min(Mean(a), Mean(b)));
                CHECK(share < (ms > 20 ? 0.16f : 0.085f), "jump %f", share);
                CHECK(Differ(last, b) == 0, "end %f", Differ(last, b));
            }
        }
    }
    // Soft gradients (picture_smooth=1): the purple sky of Bayonetta 3's loading screens, put
    // together in R11G11B10F. The steps go, and what has more to it than a gradient stays.
    {
        const auto packed = [](float v, int bits) {
            const float step = std::exp2(std::floor(std::log2(v)) - float(bits));
            return Unorm(std::round(v / step) * step);
        };
        Image sky, game;
        for (uint y = 0; y < H; ++y) {
            for (uint x = 0; x < W; ++x) {
                const float near_ = std::exp(-(std::pow((x - 100.0f) / 90, 2.0f) + std::pow((y - 70.0f) / 70, 2.0f)));
                sky.At(x, y) = {(50 + 5 * near_) / 255, 6.0f / 255, (65 + 5 * near_) / 255};
                const vec3 t = sky.At(x, y);
                game.At(x, y) = {packed(t.r, 6), packed(t.g, 6), packed(t.b, 5)};
            }
        }
        const auto steps = [&](const Image& image) { // what an eye sees of them: means of 8x8
            double sum = 0;
            int count = 0;
            for (uint y = 8; y + 16 <= H; y += 4)
                for (uint x = 8; x + 16 <= W; x += 4, ++count) {
                    double off = 0;
                    for (uint i = 0; i < 64; ++i)
                        off += image.texels[(y + i / 8) * W + x + i % 8].b - sky.texels[(y + i / 8) * W + x + i % 8].b;
                    sum += off / 64 * off / 64;
                }
            return 255 * std::sqrt(sum / count);
        };
        for (const float floor : {0.0f, FLOOR}) {
            Screen screen;
            screen.floor = floor;
            screen.smooth = true;
            Image a = game;
            a.At(30, 30) = vec3(1.0f); // a star
            for (int i = 0; i < 3; ++i) screen.Picture(a);
            const Image once = screen.shown[screen.current];
            Image& out = screen.Picture(a);
            CHECK(Differ(once, out) == 0, "a still picture moves: %f", Differ(once, out));
            CHECK(out.At(30, 30).g == 1.0f, "star %f", out.At(30, 30).g);
            out.At(30, 30) = a.At(30, 30) = game.At(30, 30);
            std::printf("gradient: blue off by %.2f of 255 before, %.2f after; no texel by more than %.1f\n",
                        steps(a), steps(out), Differ(out, a));
            CHECK(steps(out) < 0.4 * steps(a), "steps %f of %f", steps(out), steps(a));
            CHECK(Differ(out, a) < 2.6f, "off %f", Differ(out, a));
            // A texture with little contrast, and an edge: as they are, to the rounding of 10 bits.
            for (uint y = 0; y < H; ++y)
                for (uint x = 0; x < W; ++x)
                    a.At(x, y) = vec3(Unorm(((x / 2 + y / 3) % 2 ? 60.0f : 66.0f) / 255 + (x > 120 ? 0.3f : 0.0f)));
            for (int i = 0; i < 3; ++i) screen.Picture(a);
            CHECK(Differ(screen.Picture(a), a) < 0.13f, "texture %f", Differ(screen.Picture(a), a));
        }
    }
    std::printf(failures ? "picture-keep: %d failures\n" : "picture-keep: OK\n", failures);
    return failures != 0;
}
