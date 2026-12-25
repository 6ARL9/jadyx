// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

#include <windows.h>

#include "jadyx/app/alloc_watch.h"

namespace Jadyx::AllocWatch {
namespace {

std::array<std::atomic<std::size_t>, MAX_SIZES> g_sizes{};
std::atomic<std::size_t> g_count{};
/// Captures per watched size, so a frequent size cannot use up the slots of a rare one.
std::array<std::atomic<unsigned>, MAX_SIZES> g_per_size{};
constexpr unsigned CAPTURES_PER_SIZE = 2;

std::array<Capture, MAX_CAPTURES> g_captures{};
std::atomic<std::size_t> g_reserved{}; ///< Slots handed out.
std::array<std::atomic<bool>, MAX_CAPTURES> g_ready{};
std::size_t g_taken{}; ///< Slots already returned by TakeNew (one reader).

// Lock-free and allocation-free: it runs inside operator new.
void Check(std::size_t size) noexcept {
    const std::size_t count = g_count.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < count; ++i) {
        if (g_sizes[i].load(std::memory_order_relaxed) != size) {
            continue;
        }
        if (g_per_size[i].fetch_add(1, std::memory_order_relaxed) >= CAPTURES_PER_SIZE) {
            return;
        }
        const std::size_t slot = g_reserved.fetch_add(1, std::memory_order_relaxed);
        if (slot >= MAX_CAPTURES) {
            return;
        }
        Capture& capture = g_captures[slot];
        capture.size = size;
        capture.frame_count = RtlCaptureStackBackTrace(1, static_cast<DWORD>(MAX_FRAMES),
                                                       capture.frames, nullptr);
        g_ready[slot].store(true, std::memory_order_release);
        return;
    }
}

/// One live large block. MAX_LARGE is several times what a session has; more are not kept.
struct LargeSlot {
    void* pointer;
    std::size_t size;
    unsigned short frame_count;
    void* frames[LARGE_FRAMES];
};
constexpr std::size_t MAX_LARGE = 512;
constexpr std::size_t FILTER_SIZE = 16384;

std::atomic<bool> g_track_large{};
std::array<LargeSlot, MAX_LARGE> g_large{}; ///< g_large_lock
std::atomic_flag g_large_lock{};
/// Kept blocks by the page they start in: a delete looks for its block only where one may be.
std::array<std::atomic<std::uint16_t>, FILTER_SIZE> g_filter{};

struct LargeLock {
    LargeLock() noexcept {
        while (g_large_lock.test_and_set(std::memory_order_acquire)) {
            YieldProcessor();
        }
    }
    ~LargeLock() {
        g_large_lock.clear(std::memory_order_release);
    }
};

std::atomic<std::uint16_t>& Filter(const void* pointer) noexcept {
    return g_filter[(reinterpret_cast<std::uintptr_t>(pointer) >> 12) % FILTER_SIZE];
}

// Allocation-free like Check: both run inside the allocation functions.
void Track(void* pointer, std::size_t size) noexcept {
    if (size < LARGE_MIN || !g_track_large.load(std::memory_order_relaxed)) {
        return;
    }
    LargeSlot taken{pointer, size, 0, {}};
    taken.frame_count = RtlCaptureStackBackTrace(2, static_cast<DWORD>(LARGE_FRAMES),
                                                 taken.frames, nullptr);
    const LargeLock lock;
    for (LargeSlot& slot : g_large) {
        if (slot.pointer == nullptr) {
            slot = taken;
            Filter(pointer).fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

/// Before the memory goes back: right after, another thread may be given the same address.
void Untrack(void* pointer) noexcept {
    if (Filter(pointer).load(std::memory_order_relaxed) == 0) [[likely]] {
        return;
    }
    const LargeLock lock;
    for (LargeSlot& slot : g_large) {
        if (slot.pointer == pointer && pointer != nullptr) {
            slot.pointer = nullptr;
            Filter(pointer).fetch_sub(1, std::memory_order_relaxed);
            return;
        }
    }
}

} // Anonymous namespace

void TrackLarge(bool enabled) noexcept {
    g_track_large.store(enabled, std::memory_order_relaxed);
}

std::vector<LargeBlocks> LiveLarge() {
    std::vector<LargeSlot> live;
    live.reserve(MAX_LARGE); // Not under the lock: this allocation passes the watch as well.
    {
        const LargeLock lock;
        for (const LargeSlot& slot : g_large) {
            if (slot.pointer != nullptr) {
                live.push_back(slot);
            }
        }
    }
    std::vector<LargeBlocks> groups;
    for (const LargeSlot& slot : live) {
        const auto same = std::ranges::find_if(groups, [&slot](const LargeBlocks& group) {
            return group.size == slot.size && group.frame_count == slot.frame_count &&
                   std::equal(group.frames, group.frames + group.frame_count, slot.frames);
        });
        if (same != groups.end()) {
            ++same->count;
            continue;
        }
        LargeBlocks& group = groups.emplace_back(LargeBlocks{slot.size, 1, slot.frame_count, {}});
        std::copy_n(slot.frames, slot.frame_count, group.frames);
    }
    std::ranges::sort(groups, [](const LargeBlocks& a, const LargeBlocks& b) {
        return a.size * a.count > b.size * b.count;
    });
    return groups;
}

void Watch(std::span<const std::size_t> sizes) noexcept {
    const std::size_t count = sizes.size() < MAX_SIZES ? sizes.size() : MAX_SIZES;
    for (std::size_t i = 0; i < count; ++i) {
        g_sizes[i].store(sizes[i], std::memory_order_relaxed);
    }
    g_count.store(count, std::memory_order_release);
}

std::span<const Capture> TakeNew() noexcept {
    const std::size_t begin = g_taken;
    std::size_t end = begin;
    while (end < MAX_CAPTURES && g_ready[end].load(std::memory_order_acquire)) {
        ++end;
    }
    g_taken = end;
    return {g_captures.data() + begin, end - begin};
}

} // namespace Jadyx::AllocWatch

// The replaceable global allocation functions, so every operator new in the executable passes the
// watch. Same behaviour as the MSVC defaults (malloc/free).
void* operator new(std::size_t size) {
    Jadyx::AllocWatch::Check(size);
    if (void* const pointer = std::malloc(size != 0 ? size : 1)) {
        Jadyx::AllocWatch::Track(pointer, size);
        return pointer;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) {
    return operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    Jadyx::AllocWatch::Check(size);
    void* const pointer = std::malloc(size != 0 ? size : 1);
    if (pointer != nullptr) {
        Jadyx::AllocWatch::Track(pointer, size);
    }
    return pointer;
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept {
    return operator new(size, tag);
}

void operator delete(void* pointer) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}

void operator delete(void* pointer, const std::nothrow_t&) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept {
    Jadyx::AllocWatch::Untrack(pointer);
    std::free(pointer);
}
