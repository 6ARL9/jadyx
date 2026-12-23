// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "core/file_sys/actor_distance.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys::ActorDistance {

/// Breath of the Wild. No other game keeps this file.
inline constexpr u64 TITLE_ID = 0x01007EF00011E000;

/// Set before the game starts (boot.cfg "actor_distance=" and "actor_first_px="); it reads the
/// file once, while loading.
void Configure(const Settings& settings);

/// `romfs` with the actors' distances scaled, or `romfs` itself when that is off, the title is
/// another one or the file is not as expected.
[[nodiscard]] VirtualFile Wrap(VirtualFile romfs, u64 title_id);

} // namespace FileSys::ActorDistance
