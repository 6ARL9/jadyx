// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <ranges>
#include <utility>

#include <boost/container/static_vector.hpp>

#include "common/assert.h"
#include "core/core.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"

namespace Kernel {

GlobalSchedulerContext::GlobalSchedulerContext(KernelCore& kernel)
    : m_scheduler_lock{kernel}
{}

GlobalSchedulerContext::~GlobalSchedulerContext() = default;

/// @brief Adds a new thread to the scheduler
void GlobalSchedulerContext::AddThread(KThread* thread) noexcept {
    std::scoped_lock lock{m_global_list_guard};
    m_thread_list.push_back(thread);
}

/// @brief Removes a thread from the scheduler
void GlobalSchedulerContext::RemoveThread(KThread* thread) noexcept {
    std::scoped_lock lock{m_global_list_guard};
    m_thread_list.erase(std::ranges::find(m_thread_list, thread));
    if (m_borrower == thread) {
        m_borrower = nullptr;
    }
}

/// @brief Rotates the scheduling queues of threads at a preemption priority
///  and then does some core rebalancing. Preemption priorities can be found
/// in the array 'preemption_priorities'.
/// @note This operation happens every 10ms.
void GlobalSchedulerContext::PreemptThreads(KernelCore& kernel) noexcept {
    // The priority levels at which the global scheduler preempts threads every 10 ms. They are
    // ordered from Core 0 to Core 3.
    static constexpr std::array<u32, Core::Hardware::NUM_CPU_CORES> per_core{
        59,
        59,
        59,
        63,
    };
    ASSERT(KScheduler::IsSchedulerLockedByCurrentThread(kernel));
    for (u32 core_id = 0; core_id < per_core.size(); core_id++)
        KScheduler::RotateScheduledQueue(kernel, core_id, per_core[core_id]);
    LendCore(kernel);
}

void GlobalSchedulerContext::LendCore(KernelCore& kernel) noexcept {
    const CoreLending::Rules rules = CoreLending::Current();
    const KProcess* const app = kernel.ApplicationProcess();
    std::scoped_lock lock{m_global_list_guard};
    if (app == nullptr || (!rules.Enabled() && m_borrower == nullptr)) {
        return;
    }
    // The front of a core's queue runs there; what follows it waits.
    constexpr u32 DEEPEST = 64;
    const u64 tick = ++m_lend_tick;
    KThread* longest = nullptr;
    u32 longest_wait = 0;
    // Their queues change with them, so not while these are walked.
    boost::container::static_vector<KThread*, 16> sharing;
    const s32 cores = CoreLending::LENT_CORE + (rules.open ? 1 : 0);
    for (s32 core = 0; core < cores; ++core) {
        const KThread* thread = m_priority_queue.GetScheduledFront(core);
        for (u32 depth = 0; thread != nullptr && depth < DEEPEST; ++depth) {
            KThread* const next = m_priority_queue.GetScheduledNext(core, thread);
            if (next != nullptr && next->GetOwnerProcess() == app) {
                const u32 wait = next->LendTrack().Waiting(tick);
                if (!rules.Covers(next->GetPriority()) || !next->CanBorrowCore()) {
                    // Of the frame, or free to use other cores already.
                } else if (rules.open) {
                    if (sharing.size() < sharing.capacity()) {
                        sharing.push_back(next);
                    }
                } else if (wait > longest_wait) {
                    longest = next;
                    longest_wait = wait;
                }
            }
            thread = next;
        }
    }
    if (rules.open) {
        if (KThread* const running = m_priority_queue.GetScheduledFront(CoreLending::LENT_CORE);
            running != nullptr && running->GetOwnerProcess() == app) {
            running->LendTrack().Lent();
        }
        for (KThread* const thread : sharing) {
            thread->ShareCore(kernel, CoreLending::LENT_CORE);
        }
        return;
    }
    if (m_borrower != nullptr && !m_borrower->GetAffinityMask().GetAffinity(CoreLending::LENT_CORE)) {
        m_borrower = nullptr; // The game gave it other cores meanwhile.
    }
    const bool runnable =
        m_borrower != nullptr && m_borrower->GetRawState() == ThreadState::Runnable;
    if (runnable) {
        m_borrower->LendTrack().Lent();
    }
    const bool core_free = m_priority_queue.GetScheduledFront(CoreLending::LENT_CORE) == nullptr;
    switch (m_lend_clock.Tick(rules, m_borrower != nullptr, runnable, longest_wait, core_free)) {
    case CoreLending::Clock::Step::Lend:
        m_borrower = longest;
        m_borrower->BorrowCore(kernel, CoreLending::LENT_CORE);
        break;
    case CoreLending::Clock::Step::Return:
        std::exchange(m_borrower, nullptr)->ReturnCore(kernel, CoreLending::LENT_CORE);
        break;
    case CoreLending::Clock::Step::None:
        break;
    }
}

/// @brief Returns true if the global scheduler lock is acquired
bool GlobalSchedulerContext::IsLocked() const noexcept {
    return m_scheduler_lock.IsLockedByCurrentThread();
}

void GlobalSchedulerContext::RegisterDummyThreadForWakeup(KThread* thread) noexcept {
    ASSERT(this->IsLocked());
    m_woken_dummy_threads.push_back(thread);
}

void GlobalSchedulerContext::UnregisterDummyThreadForWakeup(KThread* thread) noexcept {
    ASSERT(this->IsLocked());
    if(auto it = std::ranges::find(m_woken_dummy_threads, thread); it != m_woken_dummy_threads.end()) {
        *it = m_woken_dummy_threads.back();
        m_woken_dummy_threads.pop_back();
    }
}

void GlobalSchedulerContext::WakeupWaitingDummyThreads(KernelCore& kernel) noexcept {
    ASSERT(this->IsLocked());
    if (m_woken_dummy_threads.size() > 0) {
        for (auto* thread : m_woken_dummy_threads)
            thread->DummyThreadEndWait(kernel);
        m_woken_dummy_threads.clear();
    }
}

} // namespace Kernel
