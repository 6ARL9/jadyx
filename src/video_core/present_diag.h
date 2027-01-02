// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <mutex>

#include "common/common_types.h"

// What the screen shows: the image presented at a framebuffer's address, and the GPU-written
// images a refresh from guest memory replaced (which is black or stale under GPU rendering, since
// guest memory never receives what the GPU drew without a download).

namespace VideoCommon {

/// What the last TryFindFramebufferImageView found at the framebuffer's address (the black watch
/// and the present hold read it).
struct FramebufferLookup {
    u64 frame{};          ///< the cache's frame tick at the lookup
    u32 candidates{};     ///< images that start at the address
    bool found{};
    bool repicked{};      ///< present_pick showed another image than the one modified last
    u64 gpu_addr{};
    u32 format{};         ///< VideoCore::Surface::PixelFormat
    u32 width{};
    u32 height{};
    u32 flags{};          ///< ImageFlagBits
    u64 created_frame{};  ///< frame tick at its creation
    u64 modified_frame{}; ///< frame tick of its last GPU modification (0 if none)

    [[nodiscard]] bool GpuDrawn() const noexcept {
        return found && (flags & (1U << 3)) != 0; // ImageFlagBits::GpuModified
    }
};

} // namespace VideoCommon

namespace VideoCommon::PresentDiag {

/// boot.cfg "present_pick=1": among the images at a framebuffer's address, a color image the GPU
/// drew that covers the framebuffer is shown before one modified later that is none of these
/// (a depth buffer, a smaller image, an image the GPU never drew).
inline std::atomic<bool> present_pick{false};

/// boot.cfg "present_hold=1": right after frames of GPU-drawn images, an image the GPU never drew
/// (or guest memory, when no image is there) is not shown; the screen keeps the last frame, for
/// at most HOLD_LIMIT composites in a row.
inline std::atomic<bool> present_hold{false};
inline constexpr u32 HOLD_LIMIT = 8;

/// boot.cfg "black_watch=1": samples every composited frame and logs each run of black frames.
inline std::atomic<bool> black_watch{false};

/// boot.cfg "picture_keep=1": a game that goes black between two scenes (a fade, a load) shows the
/// scene without its black layer, then the last good picture, and goes over to the next scene
/// (D3D12::PictureKeeper).
inline std::atomic<bool> picture_keep{false};
/// "picture_keep_s=": the kept picture stands in for a black one for at most this long.
inline std::atomic<u32> picture_keep_s{12};
/// "picture_keep_sparse=": per cent of the picture that may be lit, on pure black, for it to go
/// over the kept one (the text of a loading screen).
inline std::atomic<u32> picture_keep_sparse{10};
/// "picture_keep_level=": per cent of its brightness a scene fades to instead of black.
inline std::atomic<u32> picture_keep_level{65};
/// "picture_keep_change_ms=": longest time the next scene takes to come over the last one.
inline std::atomic<u32> picture_keep_change_ms{900};
/// boot.cfg "picture_smooth=1": soft gradients without the steps the game's own formats leave in
/// them, and a grain of less than one level of 255 at the end so that the screen shows none either.
/// Needs picture_keep.
inline std::atomic<bool> picture_smooth{false};
/// Pictures with something to see the game showed since the run began, while picture_keep is on:
/// the launch screen stays until there is one.
inline std::atomic<u64> lit_pictures{0};
/// Black stretches of this game the screen did not show, for jadyx_diag.txt at its end: the log
/// starts over with every run.
inline std::atomic<u64> kept_stretches{0};
inline std::atomic<u64> kept_ms{0};
inline std::atomic<u64> kept_longest_ms{0};

[[nodiscard]] inline bool PictureKeep() {
    return picture_keep.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool PresentPick() {
    return present_pick.load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool PresentHold() {
    return present_hold.load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool BlackWatch() {
    return black_watch.load(std::memory_order_relaxed);
}

/// An image whose GPU contents a refresh from guest memory replaced.
struct ReplacedImage {
    u64 frame{};
    u64 gpu_addr{};
    u32 format{};
    u32 width{};
    u32 height{};
};

/// The latest images whose GPU contents were replaced, and how many in all.
class ReplacedLog {
public:
    static constexpr size_t SIZE = 16;

    void Note(const ReplacedImage& image) {
        std::scoped_lock lock{mutex};
        entries[total % SIZE] = image;
        ++total;
    }

    /// Calls func for each entry newer than frame (oldest first) and returns how many there were
    /// in all since then, including those that no longer fit.
    template <typename Func>
    u64 Since(u64 frame, Func&& func) const {
        std::scoped_lock lock{mutex};
        u64 count = 0;
        const u64 first = total > SIZE ? total - SIZE : 0;
        for (u64 i = first; i < total; ++i) {
            const ReplacedImage& entry = entries[i % SIZE];
            if (entry.frame >= frame) {
                func(entry);
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] u64 Total() const {
        std::scoped_lock lock{mutex};
        return total;
    }

private:
    mutable std::mutex mutex;
    std::array<ReplacedImage, SIZE> entries{};
    u64 total{};
};

inline ReplacedLog replaced_log;

} // namespace VideoCommon::PresentDiag
