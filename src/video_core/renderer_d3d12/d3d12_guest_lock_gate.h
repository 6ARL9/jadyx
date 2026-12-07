// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#include "common/common_types.h"
#include "video_core/perf_counters.h"
#include "video_core/rasterizer_download_area.h"

/// boot.cfg "guest_lock_first=1": a guest core waiting for a cache lock gets it before the GPU
/// thread's next draw. The GPU thread takes the buffer and texture cache locks once per draw,
/// dispatch and clear and lets them go for a moment between them; the locks are not fair, so it
/// took them back before the woken guest thread ran. In Bayonetta 3 the guest cores waited 1.0-1.5 s
/// of every 7 s window this way (2-4 ms each time) when reading memory the GPU writes, and the
/// windows where they did ran at 41-45 fps against 60 where they did not.
namespace D3D12::GuestLockGate {

/// Guest threads blocked on a cache lock (counted only while they wait).
inline std::atomic<u32> waiters{0};

/// The guest side: blocks on the lock counted as a waiter.
template <typename Mutex>
inline void LockAsGuest(Mutex& mutex) {
    waiters.fetch_add(1, std::memory_order_acq_rel);
    mutex.lock();
    waiters.fetch_sub(1, std::memory_order_release);
}

/// The GPU thread, before it takes the cache locks: while a guest thread waits for one, it lets
/// it in (at most 1.5 ms, should the guest wait for a lock the GPU thread already holds).
inline void LetGuestsIn() {
    if (waiters.load(std::memory_order_acquire) == 0 || !VideoCore::GuestLockFirst()) [[likely]] {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    constexpr auto LIMIT = std::chrono::microseconds{1500};
    auto now = start;
    do {
        std::this_thread::yield();
        now = std::chrono::steady_clock::now();
    } while (waiters.load(std::memory_order_acquire) != 0 && now - start < LIMIT);
    VideoCore::Perf::Add(VideoCore::Perf::Counter::GpuLetGuestsIn, 1);
    VideoCore::Perf::Add(VideoCore::Perf::Counter::GpuLetGuestsInUs,
                         static_cast<u64>(
                             std::chrono::duration_cast<std::chrono::microseconds>(now - start).count()));
}

} // namespace D3D12::GuestLockGate
