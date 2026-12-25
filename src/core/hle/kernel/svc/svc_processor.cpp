// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>

#include "common/logging.h"
#include "core/core.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/svc.h"

namespace Kernel::Svc {

/// Get which CPU core is executing the current thread
int32_t GetCurrentProcessorNumber(Core::System& system) {
    LOG_TRACE(Kernel_SVC, "called");
    const auto core = static_cast<int32_t>(system.CurrentPhysicalCore().CoreIndex());
    // On a core lent to it (core_lending.h) a thread still sees its own: games index their
    // per-core tables with this, and those have no entry for core 3.
    const u64 asked = GetCurrentThread(system.Kernel()).GetVirtualAffinityMask();
    if (core == CoreLending::LENT_CORE && asked != 0 && ((asked >> core) & 1) == 0) {
        return static_cast<int32_t>(std::countr_zero(asked));
    }
    return core;
}

int32_t GetCurrentProcessorNumber64(Core::System& system) {
    return GetCurrentProcessorNumber(system);
}

int32_t GetCurrentProcessorNumber64From32(Core::System& system) {
    return GetCurrentProcessorNumber(system);
}

} // namespace Kernel::Svc
