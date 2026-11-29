// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/textures/workers.h"

#include <cstring>
#include <vector>

#include "common/literals.h"
#include "common/permafrost.h"
#include "core/device_memory_manager.h"

namespace Tegra::Texture {

Common::ThreadWorker& GetThreadWorkers() {
    static Common::ThreadWorker workers{(std::max)(std::thread::hardware_concurrency(), 2U) / 2,
                                        "ImageTranscode"};
    return workers;
}

void RegisterMemoryWorker() {
    thread_local const Common::Permafrost::ScopedMemoryThread registration;
    (void)registration;
}

namespace {
std::atomic<bool> shared_image_tasks{false};
} // Anonymous namespace

void SetSharedImageTasks(bool enabled) {
    shared_image_tasks.store(enabled, std::memory_order_relaxed);
}

bool SharedImageTasks() {
    return shared_image_tasks.load(std::memory_order_relaxed);
}

namespace Detail {

void RunParallelTasks(ParallelState& state) {
    for (;;) {
        const size_t index = state.next.fetch_add(1, std::memory_order_acq_rel);
        if (index >= state.count) {
            return;
        }
        state.invoke(state.context, index);
        if (state.done.fetch_add(1, std::memory_order_acq_rel) + 1 == state.count) {
            state.done.notify_all();
        }
    }
}

void QueueParallelHelpers(const std::shared_ptr<ParallelState>& state, size_t helpers) {
    Common::ThreadWorker& workers = GetThreadWorkers();
    for (size_t helper = 0; helper < helpers; ++helper) {
        workers.QueueWork([state] {
            if (state->next.load(std::memory_order_acquire) >= state->count) {
                return;
            }
            // The tasks may read guest memory where it is.
            RegisterMemoryWorker();
            RunParallelTasks(*state);
        });
    }
}

void WaitParallelTasks(const ParallelState& state) {
    for (size_t done = state.done.load(std::memory_order_acquire); done < state.count;
         done = state.done.load(std::memory_order_acquire)) {
        state.done.wait(done, std::memory_order_acquire);
    }
}

} // namespace Detail

void RunCopies(std::span<const Core::DeviceCopyRun> runs) {
    using namespace Common::Literals;
    // Most textures are about 1 MiB: pieces of 256 KiB, the calling thread copying the last.
    constexpr size_t PARALLEL_MIN = 512_KiB;
    constexpr size_t TASK_BYTES = 256_KiB;
    struct Piece {
        const Core::DeviceCopyRun* run;
        size_t begin;
        size_t size;
    };
    const auto copy = [](const Core::DeviceCopyRun& run, size_t begin, size_t size) {
        if (run.source != nullptr) {
            std::memcpy(run.dest + begin, run.source + begin, size);
        } else {
            std::memset(run.dest + begin, 0, size);
        }
    };
    size_t total = 0;
    for (const Core::DeviceCopyRun& run : runs) {
        total += run.size;
    }
    if (total < PARALLEL_MIN) {
        for (const Core::DeviceCopyRun& run : runs) {
            copy(run, 0, run.size);
        }
        return;
    }
    if (SharedImageTasks()) {
        std::vector<std::vector<Piece>> tasks(1);
        size_t task_bytes = 0;
        for (const Core::DeviceCopyRun& run : runs) {
            for (size_t begin = 0; begin < run.size;) {
                if (task_bytes >= TASK_BYTES) {
                    tasks.emplace_back();
                    task_bytes = 0;
                }
                const size_t amount = (std::min)(run.size - begin, TASK_BYTES - task_bytes);
                tasks.back().push_back({&run, begin, amount});
                task_bytes += amount;
                begin += amount;
            }
        }
        ParallelTasks(tasks.size(), [&](size_t index) {
            for (const Piece& piece : tasks[index]) {
                copy(*piece.run, piece.begin, piece.size);
            }
        });
        return;
    }
    Common::ThreadWorker& workers = GetThreadWorkers();
    std::vector<Piece> pieces;
    size_t bytes = 0;
    const auto queue = [&] {
        if (pieces.empty()) {
            return;
        }
        workers.QueueWork([copy, task = std::move(pieces)] {
            RegisterMemoryWorker();
            for (const Piece& piece : task) {
                copy(*piece.run, piece.begin, piece.size);
            }
        });
        pieces = {};
        bytes = 0;
    };
    size_t remaining = total;
    for (const Core::DeviceCopyRun& run : runs) {
        for (size_t begin = 0; begin < run.size;) {
            const size_t amount = (std::min)(run.size - begin, TASK_BYTES - bytes);
            pieces.push_back({&run, begin, amount});
            bytes += amount;
            begin += amount;
            remaining -= amount;
            if (bytes >= TASK_BYTES && remaining != 0) {
                queue();
            }
        }
    }
    // The last pieces on this thread meanwhile.
    for (const Piece& piece : pieces) {
        copy(*piece.run, piece.begin, piece.size);
    }
    workers.WaitForRequests();
}

} // namespace Tegra::Texture
