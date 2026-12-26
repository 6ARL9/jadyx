// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <string>

/// Writes the files of captures and dumps on a thread of its own. The console's storage can take
/// long over a write, or never finish it: on the thread that draws, that stopped the game and the
/// menu for good, holding the locks of the caches.
namespace D3D12::FileSaver {

/// Whether little enough waits to be written to add more. Check it before copying a capture out of
/// GPU memory, and leave that for a later frame if not.
[[nodiscard]] bool HasRoom();

/// Writes `bytes` to `path`, over what is there, making its directory. In the order asked for.
void Save(std::filesystem::path path, std::string bytes);

} // namespace D3D12::FileSaver
