// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

/// The measuring build (JADYX_PGO=instrument): it counts how often each part of the emulator runs
/// while someone plays, and the linker then lays the program out for that (JADYX_PGO=use). The
/// counts go, compressed, to one file next to the log, jadyx_medicion.bin; tools/xbox/pgo-unpack.py
/// takes the linker's .pgc files out of it. Nothing at all in other builds.
namespace Jadyx::ProfileSweep {

#ifdef JADYX_PGO_INSTRUMENT
/// First thing in the app, before the counts are written for the first time.
void Prepare();
/// From now on what is counted belongs to `name` (a title id): written every few minutes.
void Begin(const std::string& name);
/// Writes what was counted since the last time, and stops writing on its own.
void End();
#else
inline void Prepare() {}
inline void Begin(const std::string&) {}
inline void End() {}
#endif

} // namespace Jadyx::ProfileSweep
