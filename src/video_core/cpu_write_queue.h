// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>

#include "common/common_types.h"
#include "video_core/frame_pipeline.h"
#include "video_core/gpu_fast_paths.h"

/// "cpu_write_defer=0|1|check": guest CPU writes into rasterizer-cached memory no cache holds GPU
/// data for (VideoCommon::GpuWrittenPages clear) skip RasterizerInterface::OnCPUWrite and its two
/// cache locks. The write is queued here, one queue per emulated core, and the GPU thread applies
/// the queue (the same cache invalidation OnCPUWrite does) before it next uses a cache: a draw, a
/// dispatch, a copy, a DMA, a composite or a frame tick. The GPU thread holds those locks through
/// every draw, so a guest core no longer waits a draw out for each page it writes.
///
/// OnCPUWrite only defers (returns true) where the buffer cache holds GPU-modified data, and every
/// such range is marked in GpuWrittenPages first: a write the bitmap lets through never needed it.
/// A range that became GPU-modified while queued is invalidated at the next InvalidateGPUCache,
/// as OnCPUWrite's deferred writes are. A full queue falls back to OnCPUWrite.
///
/// Check: OnCPUWrite runs as always; writes that would be queued are counted, and those OnCPUWrite
/// then deferred are mismatches (VideoCore::Perf).
namespace VideoCommon::CpuWriteQueue {

using Mode = VideoCore::FramePipeline::Mode;

inline constexpr size_t QUEUES = 4; // Core::Hardware::NUM_CPU_CORES: the last one is guarded
/// Slots per queue; how many of them are used is SetCapacity's.
inline constexpr u64 MAX_CAPACITY = 32768;
inline constexpr u64 DEFAULT_CAPACITY = 4096;
static_assert((MAX_CAPACITY & (MAX_CAPACITY - 1)) == 0);
/// cpu_write_merge: the most one queued write grows to.
inline constexpr u64 MERGE_LIMIT = 1ULL << 20;

struct WriteRange {
    u64 address;
    u64 size;
};

/// Atomic only for cpu_write_merge, where the producer may still grow the last write it queued.
struct Write {
    std::atomic<u64> address;
    std::atomic<u64> size;
};

/// One producer (an emulated core, or the system core under its guard), one consumer (the GPU
/// thread).
struct Queue {
    std::array<Write, MAX_CAPACITY> writes{};
    alignas(64) std::atomic<u64> tail{};
    alignas(64) std::atomic<u64> head{};
    /// The consumer's tail when it began reading: the writes below it are being read and the
    /// producer no longer grows them (cpu_write_merge).
    alignas(64) std::atomic<u64> claimed{};
};

inline std::atomic<Mode> mode{Mode::Off};
inline std::array<Queue, QUEUES> queues{};

/// "cpu_write_queue_entries=N" (1024-32768, a power of two): writes each queue holds before
/// the producer takes OnCPUWrite. Metroid Prime Remastered queued some 500 000 writes a second
/// and found the 4096 of 0.4.4.30 full some 2000 times a second, each time taking the cache
/// locks: 4.8 s of guest core time waited for them in a 19 minute session (0.4.4.30).
inline std::atomic<u64> capacity{DEFAULT_CAPACITY};

inline void SetCapacity(u64 entries) noexcept {
    entries = std::clamp<u64>(entries, 1024, MAX_CAPACITY);
    u64 power = 1024;
    while (power < entries) {
        power <<= 1;
    }
    capacity.store(power, std::memory_order_relaxed);
}

[[nodiscard]] inline u64 Capacity() noexcept {
    return capacity.load(std::memory_order_relaxed);
}

/// "cpu_write_merge=1": a write that touches or overlaps the last one still queued and not yet
/// being read grows it instead of taking a slot of its own (a game fills a buffer in many
/// small stores; the drain merged such runs already, after they had filled the queue).
inline std::atomic<bool> merge_writes{false};

inline void SetMergeWrites(bool value) noexcept {
    merge_writes.store(value, std::memory_order_relaxed);
}

[[nodiscard]] inline bool MergeWrites() noexcept {
    return merge_writes.load(std::memory_order_relaxed);
}

/// "cpu_write_try_first=1": a write takes OnCPUWrite at once when the cache locks are free and
/// is queued only when the GPU thread holds them. OnCPUWrite stops the caches tracking the page,
/// so the game's next stores to it are plain stores again; a queued write leaves it tracked until
/// the GPU thread drains it, and every store to it meanwhile goes through the emulator. With a
/// queue that never filled (0.4.4.31) Metroid Prime Remastered sent four times as many stores
/// through the emulator as with the 4096 of 0.4.4.30, whose overflow took OnCPUWrite.
inline std::atomic<bool> try_first{false};

inline void SetTryFirst(bool value) noexcept {
    try_first.store(value, std::memory_order_relaxed);
}

[[nodiscard]] inline bool TryFirst() noexcept {
    return try_first.load(std::memory_order_relaxed);
}

/// Settings > Graphics and the game's own Graphics (on by default): with the queue on, writes into granules a cache may hold
/// GPU data for (GpuWrittenPages set, never cleared) are queued too. The drain runs the whole
/// OnCPUWrite on them, and those it defers are invalidated at the next InvalidateGPUCache, as
/// the ones a guest core gathers are. Without it each such write waits for the buffer cache
/// lock, which the GPU thread holds through every draw.
inline std::atomic<bool> all_writes{false};

inline void SetAllWrites(bool value) noexcept {
    all_writes.store(value, std::memory_order_relaxed);
}

[[nodiscard]] inline bool AllWrites() noexcept {
    return all_writes.load(std::memory_order_relaxed);
}

inline void SetMode(Mode value) noexcept {
    mode.store(value, std::memory_order_relaxed);
}

[[nodiscard]] inline Mode GetMode() noexcept {
    return mode.load(std::memory_order_relaxed);
}

/// "cpu_write_test=1": one session compares three ways of handling these writes, one phase per
/// pacing window, and logs what each costs. Off, nothing below changes the drain.
enum class TestPhase : u8 { Current, Merged, Off, Count };

inline std::atomic<bool> test_enabled{false};
inline std::atomic<TestPhase> test_phase{TestPhase::Current};

inline void EnableTest(bool enabled) noexcept {
    test_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        SetMode(Mode::On); // The first phase is Current, whatever the settings say.
    }
}

[[nodiscard]] inline bool Testing() noexcept {
    return test_enabled.load(std::memory_order_relaxed);
}

[[nodiscard]] inline TestPhase CurrentTestPhase() noexcept {
    return test_phase.load(std::memory_order_relaxed);
}

/// The next phase. Only the mode changes here: writes already queued drain as usual.
inline void NextTestPhase() noexcept {
    const auto next = static_cast<TestPhase>((static_cast<u8>(CurrentTestPhase()) + 1) %
                                             static_cast<u8>(TestPhase::Count));
    test_phase.store(next, std::memory_order_relaxed);
    SetMode(next == TestPhase::Off ? Mode::Off : Mode::On);
}

/// Producer. False when the queue is full: the caller takes OnCPUWrite instead.
[[nodiscard]] inline bool Push(size_t queue, u64 address, u64 size) noexcept {
    Queue& q = queues[queue];
    const u64 tail = q.tail.load(std::memory_order_relaxed);
    const u64 head = q.head.load(std::memory_order_acquire);
    if (tail != head) {
        // Covered by the last write still queued (games write a page in many small stores).
        Write& last = q.writes[(tail - 1) & (MAX_CAPACITY - 1)];
        const u64 last_address = last.address.load(std::memory_order_relaxed);
        const u64 last_end = last_address + last.size.load(std::memory_order_relaxed);
        const u64 end = address + size;
        if (address >= last_address && end <= last_end) {
            return true;
        }
        // Touching or overlapping it: grow it while the consumer has not begun reading it. The
        // consumer stores its claim before it reads, the producer stores the range before it
        // checks the claim again (all sequentially consistent): either the consumer reads the
        // grown range, or the producer sees the claim and queues the grown range anew.
        if (MergeWrites() && address <= last_end && end >= last_address &&
            q.claimed.load(std::memory_order_seq_cst) < tail) {
            const u64 merged_address = (std::min)(address, last_address);
            const u64 merged_end = (std::max)(end, last_end);
            if (merged_end - merged_address <= MERGE_LIMIT) {
                last.address.store(merged_address, std::memory_order_seq_cst);
                last.size.store(merged_end - merged_address, std::memory_order_seq_cst);
                if (q.claimed.load(std::memory_order_seq_cst) < tail) {
                    return true;
                }
                address = merged_address;
                size = merged_end - merged_address;
            }
        }
    }
    if (tail - head >= Capacity()) {
        return false;
    }
    Write& slot = q.writes[tail & (MAX_CAPACITY - 1)];
    slot.address.store(address, std::memory_order_relaxed);
    slot.size.store(size, std::memory_order_relaxed);
    q.tail.store(tail + 1, std::memory_order_release);
    return true;
}

/// Consumer: whether any write is queued.
[[nodiscard]] inline bool Empty() noexcept {
    for (const Queue& q : queues) {
        if (q.tail.load(std::memory_order_acquire) != q.head.load(std::memory_order_relaxed)) {
            return false;
        }
    }
    return true;
}

struct DrainResult {
    u64 writes{};
    u64 ranges{}; ///< cpu_write_test: runs of writes that touch or overlap
    u64 pages{};  ///< cpu_write_test: runs of writes inside one 4 KiB page, gaps included
};

/// Consumer: calls func(address, size) for each queued write, oldest first per queue. Writes that
/// touch or overlap the run before them reach func as one range (VideoCore::FastPaths): a game
/// fills a page in many small stores, and each call costs lookups in both caches.
template <typename Func>
inline DrainResult Drain(Func&& func) {
    DrainResult result{};
    const bool testing = Testing();
    const bool merging = testing ? CurrentTestPhase() == TestPhase::Merged
                                 : VideoCore::FastPaths::Enabled();
    for (Queue& q : queues) {
        const u64 tail = q.tail.load(std::memory_order_acquire);
        u64 head = q.head.load(std::memory_order_relaxed);
        if (head == tail) {
            continue;
        }
        // Before the reads: the producer stops growing the writes below tail (Push).
        q.claimed.store(tail, std::memory_order_seq_cst);
        result.writes += tail - head;
        u64 run_start = 0;
        u64 run_end = 0;
        u64 page = ~u64{0};
        for (; head != tail; ++head) {
            const Write& slot = q.writes[head & (MAX_CAPACITY - 1)];
            const WriteRange write{slot.address.load(std::memory_order_seq_cst),
                                   slot.size.load(std::memory_order_seq_cst)};
            if (!merging && !testing) {
                func(write.address, write.size);
                continue;
            }
            const u64 write_end = write.address + write.size;
            if (testing && ((write.address >> 12) != page || ((write_end - 1) >> 12) != page)) {
                ++result.pages;
                page = write.address >> 12;
            }
            // Only ranges that touch: a gap could hold GPU data this write never reached.
            if (run_start != run_end && write.address <= run_end && write_end >= run_start) {
                run_start = (std::min)(run_start, write.address);
                run_end = (std::max)(run_end, write_end);
            } else {
                ++result.ranges;
                if (merging && run_start != run_end) {
                    func(run_start, run_end - run_start);
                }
                run_start = write.address;
                run_end = write_end;
            }
            if (!merging) {
                func(write.address, write.size);
            }
        }
        if (merging && run_start != run_end) {
            func(run_start, run_end - run_start);
        }
        q.head.store(head, std::memory_order_release);
    }
    return result;
}

} // namespace VideoCommon::CpuWriteQueue
