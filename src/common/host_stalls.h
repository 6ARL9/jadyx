// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>

#include "common/common_types.h"

/// Host work outside the renderer that can hold up the game, counted always so the renderer's
/// hitch report can name it. Only slow paths (a file read is a system call) are timed, so the two
/// clock reads and atomic adds per event cost nothing measurable. Totals only grow; the reader
/// diffs them per frame.
namespace Common::HostStalls {

enum class Counter : size_t {
    FileReads,     ///< reads of game files (local or external storage)
    FileReadBytes,
    FileReadUs,
    GuestCallUs,    ///< guest system calls that neither wait nor ask a service
    GuestRequests,  ///< guest requests to a service (SendSyncRequest and its variants)
    GuestRequestUs, ///< from the request to its reply, the wait for the service included
    // The file service: one host thread answers every file request of the game in turn.
    FsRequests,     ///< requests the file service answered
    FsQueueUs,      ///< from a request's arrival to its handler: the thread busy or asleep
    FsHandleUs,     ///< in the handlers (reads, decryption and the pacing sleep included)
    FsReads,        ///< storage and file reads among them
    FsReadBytes,
    FsPaceUs,       ///< sleeping in the storage read pacing (a cap on the read rate)
    FsDecryptUs,    ///< decrypting what was read (AES-CTR)
    // Host trim: emulated DRAM pages found all zero are given back to the OS.
    TrimReleasedBytes,
    TrimBusyUs,     ///< the trim thread inside a pass slice
    // Emulated DRAM committed on its first touch (the demand-commit handler): each is a fault, an
    // exception and a commit, then a page fault for every page of it the guest touches.
    GuestCommits,
    GuestCommitBytes,
    Count,
};

inline std::array<std::atomic<u64>, static_cast<size_t>(Counter::Count)> counters{};

inline void Add(Counter counter, u64 value) {
    counters[static_cast<size_t>(counter)].fetch_add(value, std::memory_order_relaxed);
}

[[nodiscard]] inline u64 Read(Counter counter) {
    return counters[static_cast<size_t>(counter)].load(std::memory_order_relaxed);
}

/// What each emulated core did, for the per core split of a hitch.
inline constexpr size_t NUM_CORES = 4;
/// Time each core spent with no guest thread to run, credited when the idle wait ends.
inline std::array<std::atomic<u64>, NUM_CORES> core_idle_us{};
/// When the idle wait each core is in began (NowUs), 0 while it runs. With core_idle_us under a
/// per core sequence (one writer, the core's thread), so IdleUs adds an idle wait still in
/// progress: one that spanned a hitch was otherwise credited to the frame after it, and the
/// hitch showed the core "held" for the time it was idle (0.4.4.30: core 1 held 88 ms in a
/// 109 ms frame, idle 120 ms in the 36 ms frame after it).
inline std::array<std::atomic<u64>, NUM_CORES> core_idle_since_us{};
inline std::array<std::atomic<u32>, NUM_CORES> core_idle_sequence{};

[[nodiscard]] inline u64 NowUs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

inline void BeginIdle(size_t core, u64 now_us) noexcept {
    if (core >= NUM_CORES) {
        return;
    }
    const u32 sequence = core_idle_sequence[core].load(std::memory_order_relaxed);
    core_idle_sequence[core].store(sequence + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    core_idle_since_us[core].store(now_us == 0 ? 1 : now_us, std::memory_order_relaxed);
    core_idle_sequence[core].store(sequence + 2, std::memory_order_release);
}

inline void EndIdle(size_t core, u64 idle_us) noexcept {
    if (core >= NUM_CORES) {
        return;
    }
    const u32 sequence = core_idle_sequence[core].load(std::memory_order_relaxed);
    core_idle_sequence[core].store(sequence + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    core_idle_us[core].store(core_idle_us[core].load(std::memory_order_relaxed) + idle_us,
                             std::memory_order_relaxed);
    core_idle_since_us[core].store(0, std::memory_order_relaxed);
    core_idle_sequence[core].store(sequence + 2, std::memory_order_release);
}

/// Idle time of the core up to now_us, the wait it is in included.
[[nodiscard]] inline u64 IdleUs(size_t core, u64 now_us) noexcept {
    for (int attempt = 0;; ++attempt) {
        const u32 before = core_idle_sequence[core].load(std::memory_order_acquire);
        const u64 idle = core_idle_us[core].load(std::memory_order_relaxed);
        const u64 since = core_idle_since_us[core].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const u32 after = core_idle_sequence[core].load(std::memory_order_relaxed);
        if (((before & 1) == 0 && before == after) || attempt >= 64) {
            return idle + (since != 0 && now_us > since ? now_us - since : 0);
        }
    }
}
/// Handle of each core's host thread (Common::DuplicateCurrentThreadHandle), for its CPU time.
inline std::array<std::atomic<void*>, NUM_CORES> core_threads{};

/// The longest guest system call and service request since the reader last took them, packed
/// as (microseconds << 8) | system call number.
inline std::atomic<u64> longest_guest_call{};
inline std::atomic<u64> longest_guest_request{};

inline void RaiseLongest(std::atomic<u64>& longest, u32 number, u64 us) {
    const u64 packed = (us << 8) | (number & 0xff);
    u64 previous = longest.load(std::memory_order_relaxed);
    while (previous < packed &&
           !longest.compare_exchange_weak(previous, packed, std::memory_order_relaxed)) {
    }
}

/// A guest system call that returned after us microseconds of wall time. Calls whose job is to
/// wait (sleeps, locks, waits on objects) are not passed here.
inline void RecordGuestCall(u32 number, u64 us, bool request) {
    if (request) {
        Add(Counter::GuestRequests, 1);
        Add(Counter::GuestRequestUs, us);
        RaiseLongest(longest_guest_request, number, us);
    } else {
        Add(Counter::GuestCallUs, us);
        RaiseLongest(longest_guest_call, number, us);
    }
}

/// The longest wait of a file request for its handler since the reader last took it, in us.
inline std::atomic<u64> longest_fs_queue_us{};
/// On the file service's thread: how long the request being handled waited for it, in us.
inline thread_local u64 fs_request_queue_us{};

inline void RaiseLongestUs(std::atomic<u64>& longest, u64 us) {
    u64 previous = longest.load(std::memory_order_relaxed);
    while (previous < us &&
           !longest.compare_exchange_weak(previous, us, std::memory_order_relaxed)) {
    }
}

/// Microseconds since `start`, for the counters above.
[[nodiscard]] inline u64 UsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

/// Adds the time from construction to destruction to a counter.
class ScopedUs {
public:
    explicit ScopedUs(Counter counter_) : counter{counter_} {}
    ~ScopedUs() {
        Add(counter, UsSince(start));
    }
    ScopedUs(const ScopedUs&) = delete;
    ScopedUs& operator=(const ScopedUs&) = delete;

private:
    Counter counter;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

/// Times one file read; Done passes the bytes it returned.
class FileReadTimer {
public:
    void Done(size_t bytes) const {
        Add(Counter::FileReads, 1);
        Add(Counter::FileReadBytes, bytes);
        Add(Counter::FileReadUs,
            static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count()));
    }

private:
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

} // namespace Common::HostStalls
