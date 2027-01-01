// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <functional>
#include <optional>
#include <string_view>
#include <stop_token>
#include <string>
#include <vector>
#include <winrt/Windows.Storage.h>
#include "core/file_sys/vfs/vfs_types.h"
#include "jadyx/library/game_library.h"

namespace Jadyx {
// FutureAccessList is the persisted source catalog. Unavailable tokens remain
// there so reconnecting a USB does not silently forget the user's library.
std::string RememberGameFolder(const winrt::Windows::Storage::StorageFolder& folder);
std::string RememberContentFolder(const winrt::Windows::Storage::StorageFolder& folder);
/// The games in the folders the player added and, with `find_on_drives`, anywhere else on the USB
/// drives that are connected.
LibraryScan ScanExternalGameFolders(std::stop_token stop, bool find_on_drives = false);
FileSys::VirtualFilesystem MakeUwpFilesystem();
struct StorageBrowserEntry { std::string path; std::wstring name; bool folder{}; std::uint64_t size{}; };
std::vector<StorageBrowserEntry> ContentFolderSources();
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop);
/// The folders in `path`, and the files `keep` accepts (by their UTF-8 name).
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop,
                                                     const std::function<bool(std::string_view)>& keep);
std::uint64_t StorageFileStamp(std::string_view path);
/// The library identity (jadyx-usb:/<token>/...) of a full host path such as E:\switch\game.nsp,
/// when it lies inside a games folder the player added or on a USB drive the library searches.
/// nullopt otherwise: drive letters are never opened directly.
std::optional<std::string> StoragePathForHostPath(std::wstring_view host_path);
bool ConsumeStorageReadFailure();
/// Whether games on external storage are read through a block cache with read-ahead
/// (boot.cfg "rom_cache=0|1"; off by default: it did worse than the console's own caching).
void SetRomReadCache(bool enabled);
/// Whether that cache also reads 4 MiB ahead of in-order reads (boot.cfg "rom_readahead=0|1";
/// off by default: on a hard drive the game's own reads waited behind it).
void SetRomReadAhead(bool enabled);
/// Whether games on external storage learn which blocks follow which, and have the next ones
/// read ahead on later visits (boot.cfg "rom_learn=0|1"; on by default). Journals are kept in
/// LocalState/rom-learn.
void SetRomLearn(bool enabled);
/// Megabytes of the console's own storage that keep blocks of games on external storage already
/// read (boot.cfg "rom_cache_mib=", 0-2048; 1024 by default, 0 turns it off). Kept in
/// LocalState/rom-cache, started again each run, and off when the storage lacks the room.
void SetRomDiskCacheMiB(std::uint32_t mib);
/// rom_cache_keep=1: the disk cache stays from run to run. Before SetRomDiskCacheMiB.
void SetRomDiskCacheKeep(bool keep);
/// Reads 4 KiB from a game's USB drive after this many seconds without reads, so that it does not go
/// to rest and the game's next read does not wait for it to wake up (boot.cfg "drive_awake_s=0-60";
/// 0, the default, leaves it alone). The reads, and what its rests cost, are logged once a minute.
void SetDriveAwake(std::uint32_t seconds);
/// Drops the folders opened this scan, so the next lookups see a replugged or remounted drive.
void ForgetOpenedFolders();
/// Watches for USB drives connected while the app runs; idempotent.
void WatchRemovableStorage();
/// True once after a drive arrived, for the library to rescan sources that were unavailable.
bool ConsumeRemovableStorageArrival();
// Bounded preflight, run on an MTA worker before starting the guest. Reports
// access/removal errors in the library instead of closing the application.
std::string CheckExternalGame(std::string_view path);
// Opt-in AppContainer gate against a sparse fixture prepared by rom-storage-gate.ps1.
bool RunRomStorageGate(bool restore, const std::function<void(std::string)>& diagnostic);
} // namespace Jadyx
