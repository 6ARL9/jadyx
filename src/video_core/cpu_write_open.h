// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>

#include "common/common_types.h"

/// "cpu_write_open=1", with cpu_write_defer=1: the first queued store into a page a cache watches
/// lets the game's next stores to that page go through as plain stores.
///
/// A queued write (VideoCommon::CpuWriteQueue) leaves its page watched until the GPU thread drains
/// the queue, and every store to it meanwhile leaves the JIT for the emulator's memory callbacks.
/// Hyrule Warriors: Age of Calamity fills its buffers while the GPU thread draws: 28 900 such
/// stores a frame in battle with 0.4.4.52, some 70 for each range the GPU thread then applied
/// (Breath of the Wild: 450 stores a frame, Tears of the Kingdom: 2 200).
///
/// The core opens the page (the JIT's store entry gets its pointer back) and queues the store here,
/// in that order, so an opened page always has a drain ahead of it. The GPU thread then applies the
/// store as OnCPUWrite would. Nearly always that makes the caches stop watching the page: they
/// watch whole 4 KiB pages or whole images, so the stores made meanwhile are covered. Where
/// something still watches the page afterwards (an image next to the bytes written), the drain
/// closes it, takes the whole page as written, and the page is not opened again for a while.
///
/// Only pages no cache holds GPU data for are opened (VideoCommon::GpuWrittenPages clear): taking
/// the whole page as written loses nothing there, guest memory holds what the caches do.
namespace VideoCommon::CpuWriteOpen {

inline constexpr size_t QUEUES = 4; ///< as VideoCommon::CpuWriteQueue
inline constexpr u64 CAPACITY = 2048;
static_assert((CAPACITY & (CAPACITY - 1)) == 0);
inline constexpr u64 PAGE_BITS = 12;
inline constexpr u64 PAGE_BYTES = u64{1} << PAGE_BITS;
inline constexpr u64 ADDRESS_BITS = 34; ///< device memory, as VideoCommon::GpuWrittenPages
/// Larger writes are the emulator's own (a service's copy): no stores follow them.
inline constexpr u64 LARGEST_STORE = 16;

struct Store {
    u64 address;
    u64 size;
};

/// One producer (an emulated core, or the system core under its guard), one consumer (the GPU
/// thread).
struct Queue {
    std::array<Store, CAPACITY> stores{};
    alignas(64) std::atomic<u64> tail{};
    /// Odd while the producer is between opening a page and queueing the store that did.
    std::atomic<u64> opening{};
    alignas(64) std::atomic<u64> head{};
};

inline std::atomic<bool> enabled{false};
inline std::array<Queue, QUEUES> queues{};
/// Pages something still watched after their store was applied, one bit each.
inline std::array<std::atomic<u64>, (u64{1} << (ADDRESS_BITS - PAGE_BITS)) / 64> kept_closed{};

inline void SetEnabled(bool value) noexcept {
    enabled.store(value, std::memory_order_relaxed);
}

[[nodiscard]] inline bool Enabled() noexcept {
    return enabled.load(std::memory_order_relaxed);
}

/// Whether the JIT looks the page up once for a run of stores (jit_page_reuse_stores). A run that
/// started before its page closed ends as plain stores: a few dozen instructions.
inline std::atomic<bool> stores_in_runs{false};

inline void SetStoresInRuns(bool value) noexcept {
    stores_in_runs.store(value, std::memory_order_relaxed);
}

/// Consumer, between closing a page and taking all of it as written: until the runs that began
/// with it open are over. Far longer than one takes, and only once for a page in half a minute
/// (KeepClosed).
inline void WaitForRuns() noexcept {
    if (!stores_in_runs.load(std::memory_order_relaxed)) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds{3};
    while (std::chrono::steady_clock::now() < end) {
    }
}

[[nodiscard]] inline bool IsKeptClosed(u64 address) noexcept {
    const u64 page = address >> PAGE_BITS;
    const u64 word = page / 64;
    return word >= kept_closed.size() ||
           ((kept_closed[static_cast<size_t>(word)].load(std::memory_order_relaxed) >>
             (page % 64)) & 1) != 0;
}

inline void KeepClosed(u64 address) noexcept {
    const u64 page = address >> PAGE_BITS;
    const u64 word = page / 64;
    if (word < kept_closed.size()) {
        kept_closed[static_cast<size_t>(word)].fetch_or(u64{1} << (page % 64),
                                                        std::memory_order_relaxed);
    }
}

/// The game reuses its memory: a page kept closed may be opened again later.
inline void ForgetKeptClosed() noexcept {
    for (auto& word : kept_closed) {
        if (word.load(std::memory_order_relaxed) != 0) {
            word.store(0, std::memory_order_relaxed);
        }
    }
}

/// Producer. Whether a store here may open its page; the caller has checked GpuWrittenPages.
[[nodiscard]] inline bool MayOpen(u64 address, u64 size) noexcept {
    return size <= LARGEST_STORE && (address & (PAGE_BYTES - 1)) + size <= PAGE_BYTES &&
           !IsKeptClosed(address);
}

/// Producer: calls open() and queues the store. False, with open() not called, when the queue is
/// full: the caller takes VideoCommon::CpuWriteQueue instead.
template <typename Open>
[[nodiscard]] inline bool OpenAndPush(size_t queue, u64 address, u64 size, Open&& open) noexcept {
    Queue& q = queues[queue];
    const u64 tail = q.tail.load(std::memory_order_relaxed);
    if (tail - q.head.load(std::memory_order_acquire) >= CAPACITY) {
        return false;
    }
    // Another core may store through the open page, and send the GPU work that reads it, before
    // the store below is queued. Drain waits this out: whoever sees the page open sees it odd.
    const u64 opening = q.opening.load(std::memory_order_relaxed);
    q.opening.store(opening + 1, std::memory_order_seq_cst);
    open();
    q.stores[static_cast<size_t>(tail & (CAPACITY - 1))] = {address, size};
    q.tail.store(tail + 1, std::memory_order_release);
    q.opening.store(opening + 2, std::memory_order_release);
    return true;
}

/// Consumer: whether no page is open that Drain has not seen.
[[nodiscard]] inline bool Empty() noexcept {
    for (const Queue& q : queues) {
        if ((q.opening.load(std::memory_order_acquire) & 1) != 0 ||
            q.tail.load(std::memory_order_acquire) != q.head.load(std::memory_order_relaxed)) {
            return false;
        }
    }
    return true;
}

/// Consumer: calls func(address, size) for each store that opened a page, oldest first per queue.
/// Returns how many.
template <typename Func>
inline u64 Drain(Func&& func) {
    u64 stores = 0;
    for (Queue& q : queues) {
        // Another opening after this one is for a later Drain: wait for the one seen only.
        if (const u64 opening = q.opening.load(std::memory_order_acquire); (opening & 1) != 0) {
            for (u32 spins = 0; q.opening.load(std::memory_order_acquire) == opening; ++spins) {
                if (spins >= 256) {
                    std::this_thread::yield(); // The core was taken off its processor.
                }
            }
        }
        const u64 tail = q.tail.load(std::memory_order_acquire);
        u64 head = q.head.load(std::memory_order_relaxed);
        for (; head != tail; ++head) {
            const Store store = q.stores[static_cast<size_t>(head & (CAPACITY - 1))];
            func(store.address, store.size);
            ++stores;
        }
        q.head.store(head, std::memory_order_release);
    }
    return stores;
}

} // namespace VideoCommon::CpuWriteOpen
