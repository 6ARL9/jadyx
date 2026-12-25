// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace Common {

/// Vsyncs since the running game showed its first frame, 0 until then. The composer counts them;
/// they stand still while the game is paused.
inline std::atomic<u64> game_age_vsyncs{0};

} // namespace Common
