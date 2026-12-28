// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include "common/common_types.h"
#include "video_core/texture_cache/gc_policy.h"
namespace D3D12 {
struct CacheMemorySnapshot {
    u64 app_used{}, app_limit{}, gpu_used{}, gpu_budget{};
    [[nodiscard]] bool Known() const { return app_limit != 0 || gpu_budget != 0; }
    [[nodiscard]] u64 AppFree() const { return app_limit > app_used ? app_limit - app_used : 0; }
};
enum class CachePressure : u8 { Normal, Pressure, Critical, Emergency };
/// Free app memory (MiB) at and under which idle clean textures go (CachePressure::Pressure); the
/// level ends 128 MiB above it. The default leaves room for the load bursts of large games. A game
/// whose working set never leaves that much free lives in Pressure: Breath of the Wild had 502-713
/// MiB free for a whole session, dropped every texture unused for 120 frames and decoded 3 GiB of
/// them again within 600 frames, from guest memory Permafrost had to read back from disk first.
/// Set before the renderer starts (boot.cfg "texture_pressure_mib=N").
inline std::atomic<u32> texture_pressure_mib{768};
/// Never down to the Critical level (384 MiB), which stays.
inline void SetTexturePressureMib(u32 mib) {
    texture_pressure_mib.store(std::clamp<u32>(mib, 448, 1536), std::memory_order_relaxed);
}
/// Free app memory (MiB) at which the system starts to empty the app's working set (0: unknown; boot.cfg
/// "system_trim_free_mib=N"). In 14 sessions of 3 games it took 150 to 1000 MiB away at once, over and
/// over, whenever the app had less than about 320 MiB of its 5120 left, and hardly ever with more:
/// each time the game then waited for tens of thousands of page faults, half a second and more.
/// The Critical and Emergency levels move up with it, so the textures give way before.
inline std::atomic<u32> system_trim_free_mib{0};
inline void SetSystemTrimFreeMib(u32 mib) {
    system_trim_free_mib.store(std::min<u32>(mib, 640), std::memory_order_relaxed);
}
/// boot.cfg "texture_critical_keep=1": at the Critical level, too, a texture that had to be decoded
/// again soon after it was dropped stays for texture_reload_keep_s. Tears of the Kingdom lived at
/// that level: 142,000 textures dropped in 37 minutes, 87,000 of them back within 600 frames, 15 ms
/// of each 50 ms frame. The Emergency level still takes them.
inline std::atomic<bool> texture_critical_keep{false};
inline void SetTextureCriticalKeep(bool enabled) {
    texture_critical_keep.store(enabled, std::memory_order_relaxed);
}
/// GPU-thread-owned controller. Keep app and GPU domains separate; apply the worse pressure.
/// Missing queries retain the preceding level instead of silently relaxing an emergency.
class CachePressureController {
public:
    CachePressure Update(const CacheMemorySnapshot& s) {
        constexpr u64 MiB = 1024 * 1024;
        if (s.app_limit) {
            // A loading screen of a large game added 500 MiB of textures, buffers and DRAM in
            // ten seconds and exhausted 410 MiB of headroom before the old 256 MiB critical level
            // could evict the previous area's textures. Each level now starts 50% earlier.
            const u64 free = s.AppFree();
            const u64 trim = system_trim_free_mib.load(std::memory_order_relaxed) * MiB;
            const u64 emergency = std::max(192*MiB, trim);
            const u64 critical = std::max(384*MiB, trim + 128*MiB);
            const u64 pressure =
                std::max(texture_pressure_mib.load(std::memory_order_relaxed) * MiB, critical);
            auto next = free <= emergency ? CachePressure::Emergency :
                        free <= critical ? CachePressure::Critical :
                        free <= pressure ? CachePressure::Pressure : CachePressure::Normal;
            const u64 exit = app == CachePressure::Emergency ? emergency + 64*MiB :
                             app == CachePressure::Critical ? critical + 128*MiB : pressure + 128*MiB;
            if (next >= app || free >= exit) app = next;
        }
        if (s.gpu_budget) {
            // Subtraction avoids overflow when comparing large budgets.
            const u64 budget = s.gpu_budget;
            auto next = s.gpu_used >= budget - (budget/100)*3 ? CachePressure::Emergency :
                        s.gpu_used >= budget - budget/10 ? CachePressure::Critical :
                        s.gpu_used >= budget - budget/5 ? CachePressure::Pressure : CachePressure::Normal;
            const u64 exit = gpu == CachePressure::Emergency ? budget - (budget/100)*8 :
                             gpu == CachePressure::Critical ? budget - (budget/100)*15 :
                             budget - budget/4;
            if (next >= gpu || s.gpu_used <= exit) gpu = next;
        }
        return std::max(app, gpu);
    }
    [[nodiscard]] static bool RequiresImmediateRecovery(const CacheMemorySnapshot& s) {
        return (s.app_limit != 0 && s.AppFree() < 64ULL * 1024 * 1024) ||
               (s.gpu_budget != 0 && s.gpu_used >= s.gpu_budget);
    }
    [[nodiscard]] static VideoCommon::TextureGcPolicy Policy(CachePressure level, bool second_pass,
                                                            bool immediate_recovery = false) {
        if (second_pass && level == CachePressure::Emergency) {
            // Hysteresis may retain Emergency with ample headroom. Only actual
            // exhaustion justifies unbounded recovery on the gameplay thread.
            return immediate_recovery ? VideoCommon::TextureGcPolicy{true, true, 10, 40, 0, 40}
                                      : VideoCommon::TextureGcPolicy{true, true, 10, 40, 1000, 1};
        }
        if (second_pass && level == CachePressure::Critical) {
            VideoCommon::TextureGcPolicy policy{true, true, 60, 16, 1000, 1};
            policy.keep_reloads = texture_critical_keep.load(std::memory_order_relaxed);
            // What is kept must not use up the pass: the walk goes on to what can go.
            policy.count_kept = !policy.keep_reloads;
            return policy;
        }
        if (level != CachePressure::Normal)
            return {true, false, 120, 8, 1000, 0};
        return {false, false, 120, 4, 1000, 0};
    }
    /// The memory coordinator asked the textures to give way: guest memory is going to disk and
    /// coming straight back. Clean textures unused for a second go, more of them per frame; render
    /// targets stay, a download would write into the guest memory that is short.
    [[nodiscard]] static VideoCommon::TextureGcPolicy YieldPolicy() {
        return {true, false, 60, 16, 1000, 0};
    }
private:
    CachePressure app{}, gpu{};
};
/// boot.cfg "texture_age_by_time=1": the ages of a TextureGcPolicy, counted in frames for a game at
/// 30 fps, follow the clock in a slower one, and each frame evicts more. Tears of the Kingdom ran
/// at 7-19 fps short of memory: 60-120 frames unused were 8-17 seconds there, so the textures grew
/// to twice their cap, the guest's memory went to disk to make room for them, and the frames got
/// slower still.
inline std::atomic<bool> texture_age_by_time{false};
inline void SetTextureAgeByTime(bool enabled) {
    texture_age_by_time.store(enabled, std::memory_order_relaxed);
}
/// `policy` for frames `frame_us` apart. Unchanged at 30 fps and above.
[[nodiscard]] constexpr VideoCommon::TextureGcPolicy PolicyForFrameTime(
    VideoCommon::TextureGcPolicy policy, u64 frame_us) {
    constexpr u64 REFERENCE_US = 33'334;
    // Past eight times slower (4 fps) the ages stop shrinking.
    constexpr u64 MAX_US = REFERENCE_US * 8;
    // The GPU still reads what the last frames drew.
    constexpr u64 MIN_AGE = 8;
    if (frame_us <= REFERENCE_US) return policy;
    frame_us = std::min(frame_us, MAX_US);
    if (policy.min_age > MIN_AGE) {
        policy.min_age = std::max(MIN_AGE, policy.min_age * REFERENCE_US / frame_us);
    }
    policy.iterations = static_cast<std::size_t>(policy.iterations * frame_us / REFERENCE_US);
    policy.time_budget_us = policy.time_budget_us * frame_us / REFERENCE_US;
    return policy;
}
/// boot.cfg "texture_evict_by_need=1": short of memory, how long a texture must have gone unused to be
/// dropped follows how much is missing: 30 seconds with nothing missing, half of that for each
/// 64 MiB. The policies above drop everything unused for two seconds for as long as the shortage
/// lasts, and it lasts: a game that fills the console never leaves it, and what goes does not come
/// back to the app while its block holds others. In Tears of the Kingdom, 36 minutes: 3900 textures a
/// minute dropped, 2400 of them read again within 30 seconds (540 MiB), 218 MiB empty in the blocks.
inline std::atomic<bool> texture_evict_by_need{false};
inline void SetTextureEvictByNeed(bool enabled) {
    texture_evict_by_need.store(enabled, std::memory_order_relaxed);
}
[[nodiscard]] constexpr u64 UnusedTimeForNeed(u64 missing_bytes) {
    constexpr u64 LONGEST_US = 30'000'000;
    constexpr u64 HALVES_EVERY = 64ULL * 1024 * 1024;
    missing_bytes = std::min(missing_bytes, HALVES_EVERY * 8);
    const u64 longest = LONGEST_US >> (missing_bytes / HALVES_EVERY);
    return longest - longest / 2 * (missing_bytes % HALVES_EVERY) / HALVES_EVERY;
}
/// `policy` with the age for `free` bytes when `wanted` should be; never a shorter one than it had.
[[nodiscard]] constexpr VideoCommon::TextureGcPolicy PolicyForNeed(
    VideoCommon::TextureGcPolicy policy, u64 free, u64 wanted, u64 frame_us) {
    frame_us = frame_us == 0 ? 33'334 : std::clamp<u64>(frame_us, 8'000, 250'000);
    policy.min_age = std::max(policy.min_age,
                              UnusedTimeForNeed(wanted > free ? wanted - free : 0) / frame_us);
    return policy;
}
/// boot.cfg "texture_save_idle_s=N": short of memory or over the textures' cap, images the GPU wrote and
/// nobody used for N seconds are saved to the guest's memory and dropped, as many as fit in the
/// time of a pass (VideoCommon::GcSaves). Tears of the Kingdom draws its ground into such images: in the
/// first minutes some 400 of them, 230 MiB, stayed long after their use because only one or two a
/// second could go, and the game's own memory went to disk for want of the room. 0: off.
inline std::atomic<u32> texture_save_idle_s{0};
inline void SetTextureSaveIdleSeconds(u32 seconds) {
    texture_save_idle_s.store(seconds == 0 ? 0 : std::clamp<u32>(seconds, 3, 600),
                              std::memory_order_relaxed);
}
/// TextureGcPolicy::save_age for that, in frames `frame_us` apart; never few enough for the GPU to be
/// still at work with the image.
[[nodiscard]] constexpr u64 SaveAge(u32 seconds, u64 frame_us) {
    if (seconds == 0) return 0;
    frame_us = frame_us == 0 ? 33'334 : std::clamp<u64>(frame_us, 8'000, 250'000);
    return std::max<u64>(u64{seconds} * 1'000'000 / frame_us, 12);
}
/// boot.cfg "texture_idle_s=N": clean textures nobody used for N seconds go although nothing is
/// short yet, a few at a time. Free memory never stays free: the guest's went to disk to keep some,
/// the textures grew into it, and in a session of Breath of the Wild they went from 770 to 1440
/// MiB while the game's own memory in RAM went from 1765 to 800. 0: only under pressure.
inline std::atomic<u32> texture_idle_s{0};
inline void SetTextureIdleSeconds(u32 seconds) {
    texture_idle_s.store(seconds == 0 ? 0 : std::clamp<u32>(seconds, 30, 3600),
                         std::memory_order_relaxed);
}
/// The policy for that, one frame of every IDLE_EVERY. With this much free there is no use for the memory.
constexpr u64 IDLE_PLENTY = 1280ULL * 1024 * 1024;
constexpr u64 IDLE_EVERY = 8;
[[nodiscard]] constexpr VideoCommon::TextureGcPolicy IdleTexturePolicy(u32 seconds, u64 frame_us,
                                                                      const CacheMemorySnapshot& s,
                                                                      u64 frame) {
    // Before the first measure, as at 30 fps. Limits as for one long frame or a menu at 120.
    frame_us = frame_us == 0 ? 33'334 : std::clamp<u64>(frame_us, 8'000, 250'000);
    VideoCommon::TextureGcPolicy policy{false, false, u64{seconds} * 1'000'000 / frame_us, 4, 600, 0};
    policy.count_kept = false;
    if (frame % IDLE_EVERY != 0 || (s.app_limit != 0 && s.AppFree() > IDLE_PLENTY)) {
        policy.iterations = 0;
    }
    return policy;
}
/// The frame time PolicyForFrameTime follows: a slow average, so that one long frame (a load, a
/// pipeline build) does not evict what the next one draws.
class FrameTimeAverage {
public:
    void Frame(u64 frame_us) {
        constexpr u64 LONGEST_US = 500'000;
        frame_us = std::min(frame_us, LONGEST_US);
        average_us = average_us == 0 ? frame_us : (average_us * 15 + frame_us) / 16;
    }
    [[nodiscard]] u64 Microseconds() const { return average_us; }
private:
    u64 average_us{};
};
/// Texture heap bytes over which clean idle textures are evicted this frame. The heaps may grow
/// into whatever headroom the app has above `line` (and the GPU above a quarter of its budget, the
/// Normal exit), never below `floor`. Heaps plus headroom barely move while textures come and go,
/// so the cap holds still: textures only take memory nothing else is using, and give it back as
/// soon as another consumer pushes the headroom under the line. 0 line or an unknown limit: floor.
[[nodiscard]] constexpr u64 TextureCapForHeadroom(u64 floor, u64 line, u64 heap_bytes,
                                                  const CacheMemorySnapshot& s) {
    if (floor == 0 || line == 0 || s.app_limit == 0) return floor;
    // Headroom left once the heaps are given back, minus the line: what they may hold.
    const u64 app_room = heap_bytes + s.AppFree();
    u64 cap = app_room > line ? app_room - line : 0;
    if (s.gpu_budget != 0) {
        const u64 gpu_free = s.gpu_budget > s.gpu_used ? s.gpu_budget - s.gpu_used : 0;
        const u64 gpu_room = heap_bytes + gpu_free;
        const u64 gpu_line = s.gpu_budget / 4;
        cap = std::min(cap, gpu_room > gpu_line ? gpu_room - gpu_line : 0);
    }
    return std::max(floor, cap);
}
}
