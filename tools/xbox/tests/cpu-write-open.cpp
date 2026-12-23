// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// cpu_write_open (video_core/cpu_write_open.h): three cores store into pages two kinds of cache
// watch, while a GPU thread draws from them. Every store a core made before it sent a draw must be
// in what that draw reads, whichever core opened the page and whatever else watches it.
//
// The caches here are models: a buffer cache that watches whole pages and images that watch the
// pages they touch but only hear of writes to their own bytes. What is tested is the header and the
// order RasterizerD3D12::DrainCpuWrites and Memory::HandleRasterizerWrite use it in.
//
//   cpu-write-open [seconds] [no-wait|no-page]
// The second argument breaks one step on purpose: the test must then fail.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "video_core/cpu_write_open.h"

namespace Open = VideoCommon::CpuWriteOpen;

namespace {

constexpr u64 PAGES = 24;
constexpr u64 SLOTS = Open::PAGE_BYTES / 8;
constexpr u64 BASE = 0x40000000;
constexpr int CORES = 3;

bool break_wait = false;
bool break_page = false;

std::array<std::atomic<u64>, PAGES * SLOTS> guest{};
std::array<u64, PAGES * SLOTS> buffer_copy{};
struct Image {
    u64 begin, end; // bytes from BASE
    bool tracked{}, modified{true};
    std::vector<u64> copy;
};
std::vector<Image> images;
std::array<bool, PAGES> buffer_tracked{};
std::array<bool, PAGES> buffer_dirty{};
std::array<std::atomic<u32>, PAGES> watchers{};
std::array<std::atomic<u32>, PAGES> store_entry{}; // the JIT's: nonzero lets plain stores through
std::mutex caches; // the buffer and texture cache locks
// A real store is a load of the entry and then the store: the caches' own marking of a page has
// always raced with one in between. Here marking waits those out, so that only this is tested.
struct alignas(64) Busy {
    std::atomic<u32> value{};
};
std::array<Busy, CORES> storing{};

std::atomic<u64> plain{}, slow{}, opened{}, closed{}, checks{};
std::atomic<bool> stop{}, failed{};

void WaitStores() {
    for (auto& core : storing) {
        while (core.value.load() != 0) {
            std::this_thread::yield();
        }
    }
}

void Watch(u64 page, int delta) {
    const u32 now = watchers[page].fetch_add(static_cast<u32>(delta)) + static_cast<u32>(delta);
    if (now == 0) {
        store_entry[page].store(1);
    } else if (now == 1 && delta > 0) {
        store_entry[page].store(0);
        WaitStores();
    }
}

void ApplyWrite(u64 begin, u64 size) {
    for (u64 page = begin / Open::PAGE_BYTES; page <= (begin + size - 1) / Open::PAGE_BYTES; ++page) {
        buffer_dirty[page] = true;
        if (buffer_tracked[page]) {
            buffer_tracked[page] = false;
            Watch(page, -1);
        }
    }
    for (Image& image : images) {
        if (begin < image.end && begin + size > image.begin && !image.modified) {
            image.modified = true;
            if (image.tracked) {
                image.tracked = false;
                for (u64 p = image.begin / Open::PAGE_BYTES; p <= (image.end - 1) / Open::PAGE_BYTES; ++p) {
                    Watch(p, -1);
                }
            }
        }
    }
}

void Drain() {
    if (Open::Empty() && !break_wait) {
        return;
    }
    std::scoped_lock lock{caches};
    const auto apply = [](u64 address, u64 size) {
        ApplyWrite(address - BASE, size);
        const u64 page = (address - BASE) / Open::PAGE_BYTES;
        if (watchers[page].load() == 0) {
            return;
        }
        Open::KeepClosed(address);
        store_entry[page].store(0);
        WaitStores();
        if (!break_page) {
            ApplyWrite(page * Open::PAGE_BYTES, Open::PAGE_BYTES);
        }
        ++closed;
    };
    if (break_wait) {
        for (auto& q : Open::queues) {
            const u64 tail = q.tail.load();
            u64 head = q.head.load();
            for (; head != tail; ++head) {
                const auto store = q.stores[head & (Open::CAPACITY - 1)];
                apply(store.address, store.size);
            }
            q.head.store(head);
        }
        return;
    }
    Open::Drain(apply);
}

void StoreSlot(int core, u64 slot, u64 value) {
    const u64 page = slot / SLOTS;
    for (;;) {
        storing[core].value.store(1);
        if (store_entry[page].load() != 0) {
            guest[slot].store(value, std::memory_order_relaxed);
            storing[core].value.store(0, std::memory_order_release);
            ++plain;
            return;
        }
        storing[core].value.store(0);
        ++slow;
        const u64 address = BASE + slot * 8;
        if (Open::MayOpen(address, 8) &&
            Open::OpenAndPush(static_cast<size_t>(core), address, 8, [page] {
                store_entry[page].store(1, std::memory_order_release);
                if (break_wait) {
                    std::this_thread::yield(); // widens the gap the wait is for
                }
            })) {
            ++opened;
            continue;
        }
        // OnCPUWrite, with the store in memory before the caches hear of it.
        guest[slot].store(value, std::memory_order_relaxed);
        std::scoped_lock lock{caches};
        ApplyWrite(slot * 8, 8);
        return;
    }
}

struct Draw {
    u64 page;
    std::vector<std::pair<u64, u64>> expected; // slot, version
};
std::mutex draws_mutex;
std::deque<Draw> draws;

void Core(int core, unsigned seed) {
    std::mt19937 random{seed};
    std::vector<u64> version(PAGES * SLOTS);
    u64 next = 1;
    while (!stop && !failed) {
        // The cores share every page: each writes the slots of its own.
        const u64 page = random() % PAGES;
        Draw draw{page, {}};
        const u64 count = 1 + random() % 120;
        u64 slot = page * SLOTS + (random() % SLOTS) / CORES * CORES + static_cast<u64>(core);
        for (u64 i = 0; i < count && slot < (page + 1) * SLOTS; ++i, slot += CORES) {
            StoreSlot(core, slot, next);
            version[slot] = next++;
            draw.expected.emplace_back(slot, version[slot]);
        }
        for (;;) {
            std::unique_lock lock{draws_mutex};
            if (draws.size() < 64) {
                draws.push_back(std::move(draw));
                break;
            }
            lock.unlock();
            if (stop || failed) {
                return;
            }
            std::this_thread::yield();
        }
    }
}

void Gpu() {
    u64 frames = 0;
    while (!stop && !failed) {
        Draw draw;
        {
            std::scoped_lock lock{draws_mutex};
            if (draws.empty()) {
                continue;
            }
            draw = std::move(draws.front());
            draws.pop_front();
        }
        Drain();
        if (++frames % 2000 == 0) {
            Open::ForgetKeptClosed();
        }
        std::scoped_lock lock{caches};
        if (buffer_dirty[draw.page] || !buffer_tracked[draw.page]) {
            if (!buffer_tracked[draw.page]) {
                buffer_tracked[draw.page] = true;
                Watch(draw.page, 1);
            }
            buffer_dirty[draw.page] = false;
            for (u64 i = 0; i < SLOTS; ++i) {
                buffer_copy[draw.page * SLOTS + i] = guest[draw.page * SLOTS + i].load();
            }
        }
        for (Image& image : images) {
            if (image.modified) {
                image.tracked = true;
                for (u64 p = image.begin / Open::PAGE_BYTES; p <= (image.end - 1) / Open::PAGE_BYTES; ++p) {
                    Watch(p, 1);
                }
                image.modified = false;
                for (u64 i = image.begin / 8; i < image.end / 8; ++i) {
                    image.copy[i - image.begin / 8] = guest[i].load();
                }
            }
        }
        for (const auto& [slot, value] : draw.expected) {
            ++checks;
            bool ok = buffer_copy[slot] >= value;
            for (const Image& image : images) {
                if (slot >= image.begin / 8 && slot < image.end / 8) {
                    ok = ok && image.copy[slot - image.begin / 8] >= value;
                }
            }
            if (!ok) {
                std::printf("FAIL: a draw read slot %llu without the store of version %llu\n",
                            static_cast<unsigned long long>(slot),
                            static_cast<unsigned long long>(value));
                failed = true;
                return;
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? std::atoi(argv[1]) : 5;
    if (argc > 2) {
        break_wait = std::strcmp(argv[2], "no-wait") == 0;
        break_page = std::strcmp(argv[2], "no-page") == 0;
    }
    // What may be opened.
    if (Open::MayOpen(BASE + 0xff9, 8) || !Open::MayOpen(BASE + 0xff8, 8) ||
        Open::MayOpen(BASE, 32) || Open::MayOpen(u64{1} << Open::ADDRESS_BITS, 8)) {
        std::printf("FAIL: MayOpen\n");
        return 1;
    }
    // A full queue opens nothing.
    for (u64 i = 0; i < Open::CAPACITY; ++i) {
        if (!Open::OpenAndPush(3, BASE, 8, [] {})) {
            std::printf("FAIL: queue full at %llu\n", static_cast<unsigned long long>(i));
            return 1;
        }
    }
    bool called = false;
    if (Open::OpenAndPush(3, BASE, 8, [&] { called = true; }) || called || Open::Empty() ||
        Open::Drain([](u64, u64) {}) != Open::CAPACITY || !Open::Empty()) {
        std::printf("FAIL: full queue\n");
        return 1;
    }
    for (auto& entry : store_entry) {
        entry = 1;
    }
    // Images that begin and end inside pages the buffers use too, one of them two pages long.
    images.push_back({2 * Open::PAGE_BYTES + 1024, 2 * Open::PAGE_BYTES + 2048, false, true, {}});
    images.push_back({5 * Open::PAGE_BYTES + 3072, 6 * Open::PAGE_BYTES + 512, false, true, {}});
    images.push_back({9 * Open::PAGE_BYTES, 10 * Open::PAGE_BYTES, false, true, {}});
    images.push_back({9 * Open::PAGE_BYTES + 512, 9 * Open::PAGE_BYTES + 1024, false, true, {}});
    for (Image& image : images) {
        image.copy.resize((image.end - image.begin) / 8);
    }
    std::vector<std::thread> threads;
    threads.emplace_back(Gpu);
    for (int core = 0; core < CORES; ++core) {
        threads.emplace_back(Core, core, 1234u + static_cast<unsigned>(core));
    }
    for (int i = 0; i < seconds * 10 && !failed; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    stop = true;
    for (auto& thread : threads) {
        thread.join();
    }
    std::printf("%s: %llu stores checked; %llu plain, %llu slow, %llu pages opened, %llu closed\n",
                failed ? "FAIL" : "PASS", static_cast<unsigned long long>(checks.load()),
                static_cast<unsigned long long>(plain.load()),
                static_cast<unsigned long long>(slow.load()),
                static_cast<unsigned long long>(opened.load()),
                static_cast<unsigned long long>(closed.load()));
    return failed ? 1 : 0;
}
