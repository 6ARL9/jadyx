// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <type_traits>

#include "common/thread_worker.h"

namespace Core {
struct DeviceCopyRun;
}

namespace Tegra::Texture {

Common::ThreadWorker& GetThreadWorkers();

/// For a worker task about to read guest memory where it is: the worker is paused like the GPU
/// thread while the guest swap fills pages (Common::Permafrost::ScopedMemoryThread), from its
/// first such task to its exit, so it never reads a page half filled.
void RegisterMemoryWorker();

/// Runs the copies of a read (MemoryManager::ReadBlockRuns), split over the workers when they add
/// up to a few MiB; returns when all are done.
void RunCopies(std::span<const Core::DeviceCopyRun> runs);

/// "image_tasks_shared=1": ParallelTasks lets the calling thread take every task no worker has
/// begun (otherwise the work goes to the workers and the caller waits for all of it).
void SetSharedImageTasks(bool enabled);
[[nodiscard]] bool SharedImageTasks();

namespace Detail {
struct ParallelState {
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    size_t count{};
    void (*invoke)(void* context, size_t index){};
    void* context{};
};
/// Takes and runs tasks until none is left; the one finishing the last wakes the caller.
void RunParallelTasks(ParallelState& state);
/// Queues `helpers` worker jobs that take tasks as RunParallelTasks does. A job that starts after
/// the last task was taken does nothing: it touches only the state it shares.
void QueueParallelHelpers(const std::shared_ptr<ParallelState>& state, size_t helpers);
/// Until every task taken has finished.
void WaitParallelTasks(const ParallelState& state);
} // namespace Detail

/// Runs task(0) .. task(count - 1) on the image workers and the calling thread together. The
/// caller takes whatever task no worker has begun, so it never waits on a worker that has not got
/// a processor, only for the tasks a worker is running. Room loads in Metroid Prime Remastered
/// (0.4.4.33) spent 229 ms of GPU-thread-bound hitches in the ASTC alpha scan, whose GPU thread
/// handed every chunk to the workers and waited for them while the guest cores held the processors.
template <typename F>
void ParallelTasks(size_t count, F&& task, size_t max_helpers = 4) {
    if (count == 0) {
        return;
    }
    if (count == 1 || max_helpers == 0) {
        for (size_t index = 0; index < count; ++index) {
            task(index);
        }
        return;
    }
    using Task = std::remove_reference_t<F>;
    const auto state = std::make_shared<Detail::ParallelState>();
    state->count = count;
    state->context = const_cast<void*>(static_cast<const void*>(std::addressof(task)));
    state->invoke = [](void* context, size_t index) { (*static_cast<Task*>(context))(index); };
    Detail::QueueParallelHelpers(state, (std::min)(count - 1, max_helpers));
    if (SharedImageTasks()) {
        Detail::RunParallelTasks(*state);
    }
    Detail::WaitParallelTasks(*state);
}

} // namespace Tegra::Texture
