// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <vector>
#include "common/common_types.h"
namespace VideoCommon {

/// What it takes to drop an image that the GPU wrote and nobody uses any more.
enum class GcSaveNeed : u8 {
    Save,    ///< Its contents go to the guest's memory first.
    Covered, ///< Another image has them, all of them or newer ones: nothing is lost.
    Wait,    ///< One of the same memory has to go first: an older one would later be written over
             ///< this, or be taken for the newest; and over a newer one that was saved, this would.
};

/// Tears of the Kingdom draws each square of its ground into two images, one for each of the first
/// two sizes, that lie inside the image it then samples. The texture cache keeps all three.
template <class Image, class Get>
[[nodiscard]] GcSaveNeed SaveNeedOf(const Image& image, Get&& get) {
    bool wait = false;
    for (const auto& alias : image.aliased_images) {
        const auto& other = get(alias.id);
        const bool holds_it = other.IsSafeGpuCopy(); // else the guest's memory has what it holds
        if (other.modification_tick < image.modification_tick) {
            wait = true;
        } else if (!holds_it) {
            wait |= other.modification_tick > image.modification_tick;
        } else if (other.channel == image.channel && other.gpu_addr <= image.gpu_addr &&
                   other.gpu_addr + other.guest_size_bytes >=
                       image.gpu_addr + image.guest_size_bytes) {
            return GcSaveNeed::Covered;
        }
    }
    return wait ? GcSaveNeed::Wait : GcSaveNeed::Save;
}

/// What became of one of them in this frame.
enum class GcSave : u8 {
    Waiting, ///< The GPU has not copied it yet.
    Done,    ///< Saved and dropped.
    Off,     ///< No longer to be saved.
};

/// The images whose contents are on their way to the guest's memory. The texture GC used to find
/// each of them again in its walks over thousands of images, one a frame at most: in Tears of the
/// Kingdom one or two a second got through, and hundreds stayed for minutes.
template <class Id>
class GcSaves {
public:
    void Add(Id id) {
        waiting.push_back(id);
    }
    /// It was deleted: its number may be another image's from now on.
    void Forget(Id id) {
        std::erase(waiting, id);
        std::replace(running.begin(), running.end(), id, Id{});
    }
    [[nodiscard]] std::size_t Size() const {
        return waiting.size();
    }
    /// `step(id)` for each, the first asked for first, until `budget_us` microseconds are gone.
    template <class Step>
    void Run(u64 budget_us, Step&& step) {
        if (waiting.empty()) {
            return;
        }
        running.swap(waiting);
        const auto start = std::chrono::steady_clock::now();
        bool stop = false;
        for (std::size_t i = 0; i < running.size(); ++i) {
            const Id id = running[i];
            if (id == Id{}) {
                continue;
            }
            if (stop) {
                waiting.push_back(id);
                continue;
            }
            switch (step(id)) {
            case GcSave::Waiting:
                waiting.push_back(id);
                break;
            case GcSave::Done:
                stop = std::chrono::steady_clock::now() - start >=
                       std::chrono::microseconds{budget_us};
                break;
            case GcSave::Off:
                break;
            }
        }
        running.clear();
    }

private:
    std::vector<Id> waiting;
    std::vector<Id> running; ///< Those of the Run() going on; Id{}: deleted meanwhile.
};

} // namespace VideoCommon
