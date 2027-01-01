// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/storage/uwp_rom_storage.h"
#include "jadyx/storage/drive_rest.h"
#include "jadyx/storage/storage_path.h"
#include "jadyx/storage/rom_read_learner.h"
#include "jadyx/storage/rom_disk_cache.h"
#include "jadyx/i18n/localization.h"
#include "common/permafrost.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>
#include <objbase.h>
#include <fileapifromapp.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Storage.Search.h>
#include <winrt/Windows.Storage.FileProperties.h>
#include <winrt/Windows.System.h>
#include "common/cityhash.h"
#include "common/fs/path_util.h"
#include "common/host_stalls.h"
#include "common/logging.h"
#include "common/storage_trace.h"
#include "common/thread.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/nro.h"
#include "jadyx/app/boot_diag.h"
#include "jadyx/library/library_cache.h"

namespace Jadyx {
namespace {
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Streams;
using winrt::Windows::Storage::AccessCache::StorageApplicationPermissions;
constexpr unsigned PageSize = 64;
constexpr unsigned MaxSources = 16;
constexpr unsigned MaxEntries = 10000;
std::atomic<bool> storage_read_failure{};
// Why this thread's last external open failed: a file the drive's permissions refuse is not a
// missing drive, and connecting it again does not help.
thread_local winrt::hresult last_open_error{S_OK};
constexpr unsigned ReadChunk = 1024 * 1024;

void EnsureStorageApartment() {
    // Core filesystem workers are ordinary std::threads. Initialize their MTA
    // lazily, once per thread; never block a picker/UI STA on a WinRT .get().
    struct Apartment {
        Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~Apartment() { winrt::uninit_apartment(); }
    };
    thread_local Apartment apartment;
}

std::string ErrorText(const winrt::hresult_error& e) {
    return I18n::ToUtf8(I18n::Format(I18n::Text::StorageUnavailable, {e.message()}));
}
void AddError(LibraryScan& scan, std::string_view error) {
    // Bound diagnostic/UI text even if every source is unavailable.
    if (scan.error.size() < 1500) {
        if (!scan.error.empty()) scan.error += " | ";
        scan.error += error;
    }
}
// Opening a saved folder. Right after sign-in or a resume, Windows can answer "file not found" for
// a USB folder whose grant is fine: the drive is still mounting. Each attempt also tries the path
// the folder was added from (removableStorage) and renews the grant from it. Such errors are retried
// for one shared grace period after launch or a drive arrival, so a drive that is really gone costs
// a few seconds once, not per folder. Opened folders are kept until the next scan, so every file a
// game opens does not go through the access list again.
constexpr auto SourceWait = std::chrono::seconds{8};
constexpr auto SourceRetry = std::chrono::milliseconds{500};
constexpr auto DriveSearchTime = std::chrono::seconds{10}; ///< All the drives of one scan together.
std::mutex source_mutex;
std::map<std::wstring, StorageFolder> source_folders;
std::optional<std::chrono::steady_clock::time_point> source_grace_end;

bool TransientStorageError(winrt::hresult code) {
    switch (static_cast<std::uint32_t>(code.value)) {
    case 0x80070002: // ERROR_FILE_NOT_FOUND
    case 0x80070003: // ERROR_PATH_NOT_FOUND
    case 0x80070015: // ERROR_NOT_READY
    case 0x80070037: // ERROR_DEV_NOT_EXIST
    case 0x8007045D: // ERROR_IO_DEVICE
    case 0x800701B1: // ERROR_NO_SUCH_DEVICE
        return true;
    default:
        return false;
    }
}
// Test hook: a file named rom_storage_fault_fal in the config folder makes every access-list lookup
// fail as a missing drive would, so the path fallback can be checked on the console at will.
bool AccessListFaultInjected() {
    static const bool injected = [] {
        std::error_code ec;
        return std::filesystem::exists(
            Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "rom_storage_fault_fal", ec);
    }();
    return injected;
}
std::string HresultText(const winrt::hresult_error& e) {
    char code[16];
    std::snprintf(code, sizeof(code), "%08X", static_cast<std::uint32_t>(e.code().value));
    return std::string{code} + " " + winrt::to_string(e.message());
}
std::wstring SourceAddedPath(const AccessCache::StorageItemAccessList& list, const winrt::hstring& token) {
    for (const auto& entry : list.Entries())
        if (entry.Token == token) return std::wstring{entry.Metadata};
    return {};
}
// The folder a source was added from, opened without its grant. By path first; if the broker refuses
// a path, through the removable drive whose root it starts with.
StorageFolder OpenAddedPath(const std::wstring& added) {
    try {
        return StorageFolder::GetFolderFromPathAsync(added).get();
    } catch (const winrt::hresult_error&) {
        const std::filesystem::path path{added};
        const auto root = path.root_path().wstring();
        if (root.empty()) throw;
        for (const auto& drive : KnownFolders::RemovableDevices().GetFoldersAsync().get()) {
            if (_wcsicmp(drive.Path().c_str(), root.c_str()) != 0) continue;
            auto folder = drive;
            for (const auto& part : path.relative_path())
                if (!part.empty()) folder = folder.GetFolderAsync(part.wstring()).get();
            return folder;
        }
        throw;
    }
}
StorageFolder OpenSource(const winrt::hstring& token) {
    const std::wstring key{token};
    std::chrono::steady_clock::time_point deadline;
    {
        std::scoped_lock lock{source_mutex};
        if (const auto found = source_folders.find(key); found != source_folders.end()) return found->second;
        if (!source_grace_end) source_grace_end = std::chrono::steady_clock::now() + SourceWait;
        deadline = *source_grace_end;
    }
    auto list = StorageApplicationPermissions::FutureAccessList();
    const auto name = winrt::to_string(token);
    const auto path = SourceAddedPath(list, token);
    winrt::hresult_error failure;
    const auto keep = [&](const StorageFolder& folder) {
        std::scoped_lock lock{source_mutex};
        source_folders.insert_or_assign(key, folder);
        return folder;
    };
    for (unsigned attempt = 1;; ++attempt) {
        try {
            if (AccessListFaultInjected())
                throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), L"injected by rom_storage_fault_fal");
            auto folder = list.GetFolderAsync(token).get();
            if (attempt > 1) WriteDiag("storage: " + name + " opened on attempt " + std::to_string(attempt));
            return keep(folder);
        } catch (const winrt::hresult_error& e) {
            failure = e;
            if (attempt == 1)
                WriteDiag("storage: " + name + " (" + winrt::to_string(path) + ") access list failed: " + HresultText(e));
        }
        if (!path.empty()) {
            try {
                auto folder = OpenAddedPath(path);
                list.AddOrReplace(token, folder, path);
                WriteDiag("storage: " + name + " reopened from " + winrt::to_string(path) +
                          " on attempt " + std::to_string(attempt) + "; access renewed");
                return keep(folder);
            } catch (const winrt::hresult_error& e) {
                if (attempt == 1) WriteDiag("storage: " + name + " path fallback failed: " + HresultText(e));
            }
        }
        if (!TransientStorageError(failure.code()) || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(SourceRetry);
    }
    WriteDiag("storage: " + name + " unavailable: " + HresultText(failure));
    throw failure;
}

StorageFolder ResolveFolder(const StoragePath& path, std::string_view relative) {
    auto folder = OpenSource(winrt::to_hstring(path.token));
    while (!relative.empty()) {
        const auto slash = relative.find('/');
        folder = folder.GetFolderAsync(winrt::to_hstring(relative.substr(0, slash))).get();
        if (slash == std::string_view::npos) break;
        relative.remove_prefix(slash + 1);
    }
    return folder;
}

/// Off by default: on a USB hard drive the console already keeps recently read data in memory,
/// so the cache only added its own 192 MiB to the app's commit (peak 4309 -> 4594 MiB) and read
/// whole 256 KiB blocks on a miss. Metroid Prime Remastered: file read hitches over 100 ms took
/// 54 ms a minute without it and 109 with it (read-ahead off).
std::atomic<bool> rom_cache_enabled{false};
/// Off by default: reading 4 MiB ahead of every in-order read took 6.75 GB off a USB hard drive
/// in 23 minutes of Metroid Prime Remastered, 18% of it used, and the game's own reads waited
/// behind it (file read hitches 62 -> 158 ms a minute).
std::atomic<bool> rom_readahead_enabled{false};
/// Learned read-ahead (RomReadLearner): blocks the game read next the last time it was at the
/// same block are read ahead, at low I/O priority; the game's other reads go to the disk as
/// before. On by default; boot.cfg rom_learn=0 turns it off.
std::atomic<bool> rom_learn_enabled{true};

/// Megabytes of the console's own storage for blocks of games on external storage already read
/// (RomDiskCache; boot.cfg rom_cache_mib=, 0 turns it off).
std::atomic<u32> rom_disk_cache_mib{1024};
/// SetRomDiskCacheMiB ran: the library reads the game files' headers before boot.cfg is applied,
/// and a cache made then had the default size for the whole run (0.4.4.29 asked for 3 GiB and
/// got 1 GiB). Files opened earlier read without it.
std::atomic<bool> rom_disk_cache_configured{false};
/// rom_cache_keep=1: the cache and its index stay from run to run (RomDiskCache::LoadIndex).
std::atomic<bool> rom_disk_cache_keep{false};

/// The cache file: one handle to write and one to read, so a background write never waits
/// behind a read of the game or the other way round.
class WindowsCacheFile final : public RomDiskCache::File {
public:
    WindowsCacheFile(HANDLE reader_, HANDLE writer_) : reader{reader_}, writer{writer_} {}
    ~WindowsCacheFile() override {
        CloseHandle(reader);
        CloseHandle(writer);
    }
    bool Read(u64 at, u8* data, size_t size) override {
        return Transfer(reader, at, data, size, false);
    }
    bool Write(u64 at, const u8* data, size_t size) override {
        return Transfer(writer, at, const_cast<u8*>(data), size, true);
    }

private:
    static bool Transfer(HANDLE handle, u64 at, u8* data, size_t size, bool writing) {
        size_t done = 0;
        while (done < size) {
            const DWORD count = static_cast<DWORD>(std::min<size_t>(ReadChunk, size - done));
            OVERLAPPED position{};
            position.Offset = static_cast<DWORD>((at + done) & 0xffffffffULL);
            position.OffsetHigh = static_cast<DWORD>((at + done) >> 32);
            DWORD moved{};
            const BOOL ok = writing ? WriteFile(handle, data + done, count, &moved, &position)
                                  : ReadFile(handle, data + done, count, &moved, &position);
            if (!ok || moved == 0) {
                return false;
            }
            done += moved;
        }
        return true;
    }
    HANDLE reader;
    HANDLE writer;
};

/// The cache, made the first time a large game file is opened with it on; null while off or
/// when the console's storage has no room for it.
RomDiskCache* DiskCache() {
    static std::mutex mutex;
    static std::unique_ptr<RomDiskCache> cache;
    static bool tried = false;
    std::scoped_lock lock{mutex};
    if (tried) {
        return cache.get();
    }
    if (!rom_disk_cache_configured.load(std::memory_order_acquire)) {
        return nullptr;
    }
    tried = true;
    const u64 wanted = u64{rom_disk_cache_mib.load(std::memory_order_relaxed)} << 20;
    if (wanted == 0) {
        LOG_INFO(Frontend, "ROM disk cache: off");
        return nullptr;
    }
    try {
        EnsureStorageApartment();
        const std::wstring folder =
            std::wstring{ApplicationData::Current().LocalFolder().Path()} + L"\\rom-cache";
        CreateDirectoryFromAppW(folder.c_str(), nullptr);
        // Leave 1 GiB to everything else on the console's storage; below 256 MiB it is not worth
        // it and the cache stays off.
        constexpr u64 MARGIN = 1ULL << 30;
        constexpr u64 MINIMUM = 256ULL << 20;
        ULARGE_INTEGER available{}, total{};
        if (!GetDiskFreeSpaceExW(folder.c_str(), &available, &total, nullptr)) {
            LOG_WARNING(Frontend, "ROM disk cache: off, free space unknown ({})", GetLastError());
            return nullptr;
        }
        const u64 room = available.QuadPart > MARGIN ? available.QuadPart - MARGIN : 0;
        const u64 capacity = std::min(wanted, room) / RomDiskCache::BLOCK * RomDiskCache::BLOCK;
        if (capacity < MINIMUM) {
            LOG_INFO(Frontend, "ROM disk cache: off, {} MiB free on the console's storage",
                     available.QuadPart >> 20);
            return nullptr;
        }
        const std::wstring path = folder + L"\\blocks.bin";
        const std::wstring index_path = folder + L"\\index.bin";
        const bool keep = rom_disk_cache_keep.load(std::memory_order_relaxed);
        if (!keep) {
            DeleteFileFromAppW(index_path.c_str());
        }
        // Kept from run to run with rom_cache_keep: its blocks are only used where the saved
        // index (index.bin) still names them and they read back as written.
        const HANDLE writer = CreateFile2FromAppW(path.c_str(), GENERIC_WRITE,
                                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                  keep ? OPEN_ALWAYS : CREATE_ALWAYS, nullptr);
        if (writer == INVALID_HANDLE_VALUE) {
            LOG_WARNING(Frontend, "ROM disk cache: off, cannot create its file ({})",
                        GetLastError());
            return nullptr;
        }
        const HANDLE reader = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
                                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                  OPEN_EXISTING, nullptr);
        if (reader == INVALID_HANDLE_VALUE) {
            LOG_WARNING(Frontend, "ROM disk cache: off, cannot read its file ({})",
                        GetLastError());
            CloseHandle(writer);
            return nullptr;
        }
        // The background writes go behind anything else on the console's storage.
        FILE_IO_PRIORITY_HINT_INFO hint{};
        hint.PriorityHint = IoPriorityHintLow;
        SetFileInformationByHandle(writer, FileIoPriorityHintInfo, &hint, sizeof(hint));
        cache = std::make_unique<RomDiskCache>(
            std::make_unique<WindowsCacheFile>(reader, writer), capacity,
            [](const u8* data, size_t size) {
                return Common::CityHash64(reinterpret_cast<const char*>(data), size);
            },
            [] {
                return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                            std::chrono::steady_clock::now().time_since_epoch())
                                            .count());
            });
        LOG_INFO(Frontend,
                 "ROM disk cache: {} MiB in LocalState\\rom-cache ({} MiB free), {} KiB blocks",
                 capacity >> 20, available.QuadPart >> 20, RomDiskCache::BLOCK >> 10);
        if (keep) {
            std::vector<u8> saved;
            const HANDLE index_file = CreateFile2FromAppW(index_path.c_str(), GENERIC_READ,
                                                          FILE_SHARE_READ, OPEN_EXISTING, nullptr);
            if (index_file != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER bytes{};
                if (GetFileSizeEx(index_file, &bytes) && bytes.QuadPart > 0 &&
                    bytes.QuadPart < (64LL << 20)) {
                    saved.resize(static_cast<size_t>(bytes.QuadPart));
                    DWORD got{};
                    if (!ReadFile(index_file, saved.data(), static_cast<DWORD>(saved.size()),
                                  &got, nullptr) ||
                        got != saved.size()) {
                        saved.clear();
                    }
                }
                CloseHandle(index_file);
            }
            const bool restored = !saved.empty() && cache->LoadIndex(saved);
            LOG_INFO(Frontend, "ROM disk cache: {}", restored
                         ? fmt::format("{} blocks restored from the last run, waiting for "
                                       "their files", cache->GetStats().waiting)
                         : std::string{saved.empty() ? "no saved index" : "saved index unusable"});
            cache->SetSaver([folder](std::vector<u8> bytes) {
                // Written beside it, then put in its place: a cut write leaves the old one or
                // none, never half of one.
                const std::wstring temporary = folder + L"\\index.tmp";
                const std::wstring target = folder + L"\\index.bin";
                const HANDLE out = CreateFile2FromAppW(temporary.c_str(), GENERIC_WRITE, 0,
                                                       CREATE_ALWAYS, nullptr);
                if (out == INVALID_HANDLE_VALUE) {
                    return;
                }
                DWORD written{};
                const bool ok = WriteFile(out, bytes.data(), static_cast<DWORD>(bytes.size()),
                                          &written, nullptr) &&
                                written == bytes.size();
                CloseHandle(out);
                if (!ok) {
                    DeleteFileFromAppW(temporary.c_str());
                    return;
                }
                DeleteFileFromAppW(target.c_str());
                MoveFileFromAppW(temporary.c_str(), target.c_str());
            });
        }
    } catch (const winrt::hresult_error& e) {
        LOG_WARNING(Frontend, "ROM disk cache: off ({})", winrt::to_string(e.message()));
    }
    return cache.get();
}

/// A line about the cache every 30 s, from whichever thread reads then.
void MaybeLogDiskCache(RomDiskCache& cache) {
    static std::atomic<u64> last_us{0};
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    u64 previous = last_us.load(std::memory_order_relaxed);
    if (now - previous < 30'000'000 ||
        !last_us.compare_exchange_strong(previous, now, std::memory_order_relaxed)) {
        return;
    }
    const RomDiskCache::Stats s = cache.GetStats();
    LOG_INFO(Frontend,
             "ROM disk cache: {} reads from it ({:.1f} MiB, {:.2f} ms each), {} to the drive; "
             "{} blocks written ({:.1f} MiB), {} not taken (queue full), {} evicted; "
             "{} read back wrong, {} read failures, {} write failures; {} of {} MiB used; "
             "{} blocks from the last run taken back (of {}), index saved {} times",
             s.hits, static_cast<double>(s.hit_bytes) / (1024.0 * 1024.0),
             s.hits ? static_cast<double>(s.hit_us) / 1000.0 / static_cast<double>(s.hits) : 0.0,
             s.misses, s.blocks_written, static_cast<double>(s.bytes_written) / (1024.0 * 1024.0),
             s.dropped, s.evicted, s.mismatches, s.read_failures, s.write_failures,
             s.used_bytes >> 20, s.capacity_bytes >> 20, s.restored, s.waiting, s.saves);
}

std::vector<u8> ReadWholeFile(const std::wstring& file_path, u64 max_bytes) {
    std::vector<u8> bytes;
    const HANDLE file = CreateFile2FromAppW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                            OPEN_EXISTING, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return bytes;
    }
    LARGE_INTEGER file_size{};
    if (GetFileSizeEx(file, &file_size) && file_size.QuadPart > 0 &&
        static_cast<u64>(file_size.QuadPart) <= max_bytes) {
        bytes.resize(static_cast<size_t>(file_size.QuadPart));
        size_t done = 0;
        while (done < bytes.size()) {
            DWORD read{};
            const auto count = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, ReadChunk));
            if (!ReadFile(file, bytes.data() + done, count, &read, nullptr) || read == 0) {
                bytes.clear();
                break;
            }
            done += read;
        }
    }
    CloseHandle(file);
    return bytes;
}

/// Writes through a temporary file, so a crash mid-write leaves the previous one.
bool WriteWholeFile(const std::wstring& file_path, std::span<const u8> bytes) {
    const std::wstring temporary = file_path + L".tmp";
    const HANDLE file = CreateFile2FromAppW(temporary.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS,
                                            nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    size_t done = 0;
    bool written = true;
    while (done < bytes.size()) {
        DWORD wrote{};
        const auto count = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, ReadChunk));
        if (!WriteFile(file, bytes.data() + done, count, &wrote, nullptr) || wrote == 0) {
            written = false;
            break;
        }
        done += wrote;
    }
    CloseHandle(file);
    if (!written) {
        DeleteFileFromAppW(temporary.c_str());
        return false;
    }
    DeleteFileFromAppW(file_path.c_str());
    return MoveFileFromAppW(temporary.c_str(), file_path.c_str()) != FALSE;
}

/// Reads [offset, offset + length) of an open file handle at that position. The file pointer
/// is set and read under the caller's lock, if the handle is shared.
bool ReadAt(HANDLE handle, u8* data, size_t length, u64 offset) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
        return false;
    }
    size_t done = 0;
    while (done < length) {
        const DWORD count = static_cast<DWORD>(std::min<size_t>(ReadChunk, length - done));
        DWORD read{};
        if (!ReadFile(handle, data + done, count, &read, nullptr) || read == 0) {
            return false;
        }
        done += read;
    }
    return true;
}

/// Keeps the drive of the game being played awake (SetDriveAwake).
class DriveAwake {
public:
    static DriveAwake& Instance() {
        static DriveAwake instance;
        return instance;
    }

    void Configure(u32 seconds) {
        std::scoped_lock lock{mutex};
        every_ms = u64{seconds} * 1000;
        StartWorker();
        wake.notify_all();
    }

    /// A large file of a game, read straight from the drive, is open.
    void Opened(const std::wstring& path, u64 size) {
        std::scoped_lock lock{mutex};
        ++files.try_emplace(path, File{.size = size}).first->second.users;
        StartWorker();
        wake.notify_all();
    }

    void Closed(const std::wstring& path) {
        std::scoped_lock lock{mutex};
        if (const auto it = files.find(path); it != files.end() && --it->second.users == 0) {
            files.erase(it);
        }
    }

    /// One read of the game's from the drive.
    class GameRead {
    public:
        explicit GameRead(bool counted_) : counted{counted_}, began{NowMs()} {
            if (counted) {
                DriveAwake& self = Instance();
                std::scoped_lock lock{self.mutex};
                self.rest.BeginRead();
            }
        }
        ~GameRead() {
            if (counted) {
                DriveAwake& self = Instance();
                std::scoped_lock lock{self.mutex};
                self.rest.EndRead(began, NowMs());
            }
        }
        GameRead(const GameRead&) = delete;
        GameRead& operator=(const GameRead&) = delete;

    private:
        bool counted;
        u64 began;
    };

private:
    /// A sector of any drive, and the alignment unbuffered reads ask for.
    static constexpr DWORD TOUCH_BYTES = 4096;
    static constexpr u64 REPORT_MS = 60'000;

    struct File {
        u64 size{};
        u32 users{};
        bool failed{}; ///< a read of ours failed: left alone until it is opened again
    };

    static u64 NowMs() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }

    /// Under the lock.
    void StartWorker() {
        if (every_ms != 0 && !files.empty() && !worker.joinable()) {
            worker = std::jthread{[this](std::stop_token stop) { Work(stop); }};
        }
    }

    /// Under the lock: the game itself, and not its update, when both are on the drive.
    [[nodiscard]] std::map<std::wstring, File>::iterator Largest() {
        auto best = files.end();
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (!it->second.failed && (best == files.end() || it->second.size > best->second.size)) {
                best = it;
            }
        }
        return best;
    }

    static HANDLE Open(const std::wstring& path) {
        // Past the system's cache, or the same few sectors would never reach the drive.
        CREATEFILE2_EXTENDED_PARAMETERS parameters{};
        parameters.dwSize = sizeof(parameters);
        parameters.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        parameters.dwFileFlags = FILE_FLAG_NO_BUFFERING;
        const HANDLE unbuffered = CreateFile2FromAppW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                                      OPEN_EXISTING, &parameters);
        if (unbuffered != INVALID_HANDLE_VALUE) {
            return unbuffered;
        }
        return CreateFile2FromAppW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING,
                                   nullptr);
    }

    void Work(std::stop_token stop) {
        Common::SetCurrentThreadName("DriveAwake");
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::wstring opened;
        u64 seed = 0x9E3779B97F4A7C15ULL;
        const auto drop_handle = [&] {
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            }
            opened.clear();
        };
        std::unique_lock lock{mutex};
        while (!stop.stop_requested()) {
            const auto file = every_ms != 0 ? Largest() : files.end();
            if (file == files.end()) {
                drop_handle();
                wake.wait(lock, stop, [this] { return every_ms != 0 && Largest() != files.end(); });
                continue;
            }
            Report();
            if (const u64 due = rest.DueIn(NowMs(), every_ms); due != 0) {
                wake.wait_for(lock, stop, std::chrono::milliseconds{due}, [] { return false; });
                continue;
            }
            const std::wstring path = file->first;
            const u64 sectors = file->second.size / TOUCH_BYTES;
            lock.unlock();
            if (opened != path) {
                drop_handle();
                handle = Open(path);
                opened = path;
            }
            // Anywhere in the file: what it holds does not matter, only that the drive reads.
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            const u64 began = NowMs();
            const bool read = handle != INVALID_HANDLE_VALUE && sectors != 0 &&
                              ReadAt(handle, sector.data(), TOUCH_BYTES,
                                     seed % sectors * TOUCH_BYTES);
            const DWORD error = read ? ERROR_SUCCESS : GetLastError();
            const u64 ended = NowMs();
            if (!read) {
                drop_handle();
            }
            lock.lock();
            rest.Touched(began, ended);
            if (!read) {
                if (const auto it = files.find(path); it != files.end()) {
                    it->second.failed = true;
                }
                LOG_WARNING(Frontend, "USB drive: a read to keep it awake failed (error {}); left alone",
                            error);
            }
        }
        drop_handle();
    }

    /// Under the lock.
    void Report() {
        const u64 now = NowMs();
        if (now - last_report_ms < REPORT_MS) {
            return;
        }
        last_report_ms = now;
        const DriveRest::Stats& s = rest.GetStats();
        LOG_INFO(Frontend,
                 "USB drive: {} small reads kept it awake ({} took {} ms or more, the longest {} ms); "
                 "the game read from it {} times, {} of them after {} s without, and {} of those took "
                 "{} ms or more (the longest {} ms)",
                 s.touches, s.slow_touches, DriveRest::WAKING_MS, s.longest_touch_ms, s.reads,
                 s.quiet_reads, DriveRest::QUIET_MS / 1000, s.slow_quiet_reads, DriveRest::WAKING_MS,
                 s.longest_quiet_ms);
    }

    std::mutex mutex;
    std::condition_variable_any wake;
    std::map<std::wstring, File> files;
    DriveRest rest{NowMs()};
    u64 every_ms{};
    u64 last_report_ms{NowMs()};
    alignas(TOUCH_BYTES) std::array<u8, TOUCH_BYTES> sector{};
    std::jthread worker; ///< last: stopped before the rest goes
};

/// Games on external storage (a USB hard drive) are read through this: blocks already read
/// come from memory (77% of them in Metroid Prime Remastered), and with rom_readahead=1 a reader
/// going through a file in order has the next blocks read ahead by a background thread. Metroid Prime Remastered on a USB hard drive: reads took 1 to 110 ms
/// each, 2.4 s of the hitches over 100 ms in 39 minutes. Off by default; boot.cfg rom_cache=1
/// turns it on.
class RomReadCache {
public:
    static constexpr size_t BLOCK = 256 * 1024;
    static constexpr size_t CAPACITY = 192ULL << 20;
    /// While the app has less than this free, the cache keeps a quarter of its capacity.
    static constexpr u64 LOW_FREE = 384ULL << 20;
    static constexpr u64 PREFETCH_BLOCKS = 16; ///< 4 MiB ahead of an in-order reader
    static constexpr size_t MAX_QUEUED = 8;
    /// Evicted blocks kept for the next ones: fresh 256 KiB allocations fault their pages in.
    static constexpr size_t MAX_SPARE = 32;
    /// With only the learned read-ahead on, the cache holds just what was read ahead.
    static constexpr size_t LEARN_CAPACITY = 96ULL << 20;
    static constexpr size_t MAX_QUEUED_LEARN = 160;
    /// Read ahead only after the game's own disk reads left the disk alone this long: a hard
    /// drive serving both seeks back and forth between them.
    static constexpr u64 IDLE_US = 20'000;
    /// Blocks read ahead in one disk read: the game waits for a block being read ahead, and a
    /// short read keeps that wait short.
    static constexpr u64 MAX_RUN = 4;
    /// Journals are saved this often while they grow (and when the worker stops).
    static constexpr auto SAVE_EVERY = std::chrono::seconds{60};

    static RomReadCache& Instance() {
        static RomReadCache cache;
        return cache;
    }

    /// One id per file path, shared by every handle opened on it.
    u32 FileId(const std::wstring& file_path) {
        std::scoped_lock lock{mutex};
        return file_ids.try_emplace(file_path, static_cast<u32>(file_ids.size())).first->second;
    }

    /// Fills data with [offset, offset + length) of the file, from memory where it can and
    /// through read_disk (positional) for the rest. False when a disk read failed.
    bool Read(u32 file, u64 file_size, u8* data, size_t length, u64 offset,
              const std::function<bool(u8*, size_t, u64)>& read_disk) {
        requests.fetch_add(1, std::memory_order_relaxed);
        const u64 end = offset + length;
        u64 block = offset / BLOCK;
        const u64 last = (end - 1) / BLOCK;
        while (block <= last) {
            u64 run = 0;
            {
                std::unique_lock lock{mutex};
                auto it = blocks.find(Key{file, block});
                if (it != blocks.end() && !it->second.ready) {
                    // Being read ahead: wait for it rather than seek the same disk twice.
                    waits.fetch_add(1, std::memory_order_relaxed);
                    cv.wait_for(lock, std::chrono::seconds{2}, [&] {
                        it = blocks.find(Key{file, block});
                        return it == blocks.end() || it->second.ready;
                    });
                    if (it != blocks.end() && !it->second.ready) {
                        it = blocks.end(); // Still not there: read it here.
                    }
                }
                if (it != blocks.end() && it->second.ready) {
                    Block& cached = it->second;
                    CopyOut(block, cached.bytes.get(), cached.size, data, offset, end);
                    lru.splice(lru.begin(), lru, cached.lru);
                    hits.fetch_add(1, std::memory_order_relaxed);
                    if (std::exchange(cached.prefetched, false)) {
                        prefetch_hits.fetch_add(1, std::memory_order_relaxed);
                    }
                    ++block;
                    continue;
                }
                // The run of blocks from here that nobody has or is reading.
                while (block + run <= last && !blocks.contains(Key{file, block + run})) {
                    blocks.emplace(Key{file, block + run}, Block{});
                    ++run;
                }
                if (run == 0) {
                    // A block that was being read ahead and did not come: read it alone.
                    run = 1;
                }
            }
            const u64 first_byte = block * BLOCK;
            const size_t run_bytes =
                static_cast<size_t>(std::min<u64>(run * BLOCK, file_size - first_byte));
            // A run inside the request is read straight into it; one sticking out of it goes
            // through a buffer kept by the thread (it only grows, so its pages stay in).
            const bool direct = first_byte >= offset && first_byte + run_bytes <= end;
            thread_local std::vector<u8> run_buffer;
            if (!direct && run_buffer.size() < run_bytes) {
                run_buffer.resize(run_bytes);
            }
            u8* const target = direct ? data + (first_byte - offset) : run_buffer.data();
            const auto disk_begin = std::chrono::steady_clock::now();
            const bool read = read_disk(target, run_bytes, first_byte);
            disk_reads.fetch_add(1, std::memory_order_relaxed);
            disk_bytes.fetch_add(run_bytes, std::memory_order_relaxed);
            disk_us.fetch_add(static_cast<u64>(
                                  std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - disk_begin)
                                      .count()),
                              std::memory_order_relaxed);
            misses.fetch_add(run, std::memory_order_relaxed);
            Insert(file, block, run, target, run_bytes, read, false);
            if (!read) {
                return false;
            }
            for (u64 i = 0; i < run && !direct; ++i) {
                const size_t in_run = static_cast<size_t>(i * BLOCK);
                CopyOut(block + i, target + in_run,
                        static_cast<u32>(std::min<size_t>(BLOCK, run_bytes - in_run)), data,
                        offset, end);
            }
            block += run;
        }
        MaybeLog();
        return true;
    }

    /// Reads [first, first + count) blocks of the file ahead, on the background thread, with a
    /// handle of its own on file_path.
    void Prefetch(u32 file, const std::wstring& file_path, u64 file_size, u64 first,
                  u64 count) {
        const u64 file_blocks = (file_size + BLOCK - 1) / BLOCK;
        if (first >= file_blocks) {
            return;
        }
        count = std::min(count, file_blocks - first);
        {
            std::scoped_lock lock{mutex};
            // Nothing to do when the first and last are there or on their way.
            if (blocks.contains(Key{file, first}) &&
                blocks.contains(Key{file, first + count - 1})) {
                return;
            }
            if (queue.size() >= MAX_QUEUED) {
                return;
            }
            queue.push_back({file, file_path, file_size, first, count});
            StartWorker();
        }
        cv.notify_all();
    }

    /// Loads the learned journal of a file (by name and size, from LocalState/rom-learn), once
    /// per file. False when it cannot be kept.
    bool AttachLearner(u32 file, const std::wstring& file_path, u64 file_size,
                       const std::string& file_name) {
        {
            std::scoped_lock lock{learn_mutex};
            if (learners.contains(file)) {
                return true;
            }
        }
        std::wstring journal_path;
        try {
            EnsureStorageApartment();
            const std::wstring folder =
                std::wstring{ApplicationData::Current().LocalFolder().Path()} + L"\\rom-learn";
            CreateDirectoryFromAppW(folder.c_str(), nullptr);
            // FNV-1a over the name and size: the same game file found again on any drive.
            u64 key = 0xcbf29ce484222325ULL;
            const auto mix = [&key](u8 byte) { key = (key ^ byte) * 0x100000001b3ULL; };
            for (const char c : file_name) {
                mix(static_cast<u8>(c));
            }
            for (int shift = 0; shift < 64; shift += 8) {
                mix(static_cast<u8>(file_size >> shift));
            }
            wchar_t name[32]{};
            swprintf_s(name, std::size(name), L"\\%016llx.jrl",
                       static_cast<unsigned long long>(key));
            journal_path = folder + name;
        } catch (...) {
            return false;
        }
        auto learned = std::make_unique<Learned>();
        learned->path = file_path;
        learned->journal_path = journal_path;
        learned->file_size = file_size;
        learned->start = std::chrono::steady_clock::now();
        learned->saved_at = learned->start;
        const std::vector<u8> saved = ReadWholeFile(journal_path, 64ULL << 20);
        const bool loaded = learned->learner.Load(saved);
        LOG_INFO(Frontend, "ROM learn: {} journal for {} ({} entries)",
                 loaded ? "loaded the" : "no usable", file_name,
                 learned->learner.LoadedEntries());
        {
            std::scoped_lock lock{learn_mutex};
            learners.try_emplace(file, std::move(learned));
        }
        learners_attached.store(true, std::memory_order_relaxed);
        std::scoped_lock lock{mutex};
        StartWorker();
        return true;
    }

    /// Like Read, without caching what the game reads itself: blocks read ahead come from
    /// memory (waiting for one being read), the rest straight from the disk as asked.
    bool ReadLearned(u32 file, u64 file_size, u8* data, size_t length, u64 offset,
                     const std::function<bool(u8*, size_t, u64)>& read_disk) {
        requests.fetch_add(1, std::memory_order_relaxed);
        const u64 end = offset + length;
        const u64 last = (end - 1) / BLOCK;
        u64 pending_from = 0;
        bool pending = false;
        // Reads [pending_from, to) of the request from the disk.
        const auto flush = [&](u64 to) {
            if (!pending) {
                return true;
            }
            pending = false;
            if (to <= pending_from) {
                return true;
            }
            const auto disk_begin = std::chrono::steady_clock::now();
            demand_reads_active.fetch_add(1, std::memory_order_relaxed);
            const bool read = read_disk(data + (pending_from - offset),
                                        static_cast<size_t>(to - pending_from), pending_from);
            demand_reads_active.fetch_sub(1, std::memory_order_relaxed);
            last_demand_us.store(NowUs(), std::memory_order_relaxed);
            disk_reads.fetch_add(1, std::memory_order_relaxed);
            disk_bytes.fetch_add(to - pending_from, std::memory_order_relaxed);
            disk_us.fetch_add(static_cast<u64>(
                                  std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - disk_begin)
                                      .count()),
                              std::memory_order_relaxed);
            return read;
        };
        for (u64 block = offset / BLOCK; block <= last; ++block) {
            bool served = false;
            {
                std::unique_lock lock{mutex};
                auto it = blocks.find(Key{file, block});
                if (it != blocks.end() && !it->second.ready) {
                    // Being read ahead right now: a short wait beats a second seek.
                    waits.fetch_add(1, std::memory_order_relaxed);
                    cv.wait_for(lock, std::chrono::seconds{1}, [&] {
                        it = blocks.find(Key{file, block});
                        return it == blocks.end() || it->second.ready;
                    });
                }
                if (it != blocks.end() && it->second.ready) {
                    Block& cached = it->second;
                    if (cached.size == std::min<u64>(BLOCK, file_size - block * BLOCK)) {
                        CopyOut(block, cached.bytes.get(), cached.size, data, offset, end);
                        lru.splice(lru.begin(), lru, cached.lru);
                        hits.fetch_add(1, std::memory_order_relaxed);
                        if (std::exchange(cached.prefetched, false)) {
                            prefetch_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        served = true;
                    }
                }
            }
            if (served) {
                if (!flush(std::max(offset, block * BLOCK))) {
                    return false;
                }
                continue;
            }
            misses.fetch_add(1, std::memory_order_relaxed);
            if (!pending) {
                pending = true;
                pending_from = std::max(offset, block * BLOCK);
            }
        }
        if (!flush(end)) {
            return false;
        }
        MaybeLog();
        return true;
    }

    /// Records a read in the file's journal and queues what the game read next last time.
    void Learn(u32 file, u64 offset, size_t length) {
        std::vector<u32> ahead;
        std::wstring file_path;
        u64 file_size{};
        {
            std::scoped_lock lock{learn_mutex};
            const auto found = learners.find(file);
            if (found == learners.end()) {
                return;
            }
            Learned& learned = *found->second;
            const auto now_ms = static_cast<u32>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - learned.start)
                    .count());
            ahead = learned.learner.OnRead(static_cast<u32>(offset / BLOCK),
                                           static_cast<u32>((offset + length - 1) / BLOCK),
                                           now_ms);
            if (ahead.empty()) {
                return;
            }
            file_path = learned.path;
            file_size = learned.file_size;
        }
        predicted_blocks.fetch_add(ahead.size(), std::memory_order_relaxed);
        {
            std::scoped_lock lock{mutex};
            // Runs of consecutive blocks, in the order the game read them.
            for (size_t at = 0; at < ahead.size();) {
                size_t next = at + 1;
                while (next < ahead.size() && ahead[next] == ahead[next - 1] + 1 &&
                       next - at < MAX_RUN) {
                    ++next;
                }
                if (queue.size() >= MAX_QUEUED_LEARN) {
                    dropped_blocks.fetch_add(ahead.size() - at, std::memory_order_relaxed);
                    break;
                }
                if (!blocks.contains(Key{file, ahead[at]})) {
                    queue.push_back({file, file_path, file_size, ahead[at], next - at});
                }
                at = next;
            }
            StartWorker();
        }
        cv.notify_all();
    }

    /// With both the cache and the learned read-ahead off: gives back every block and forgets
    /// what was still to be read ahead. A run being read meanwhile goes when it is inserted.
    void DropUnused() {
        std::scoped_lock lock{mutex};
        if (rom_cache_enabled.load(std::memory_order_relaxed)) {
            return;
        }
        queue.clear();
        Evict();
        spare.clear();
    }

private:
    struct Learned {
        RomReadLearner learner;
        std::wstring path;
        std::wstring journal_path;
        u64 file_size{};
        std::chrono::steady_clock::time_point start;
        std::chrono::steady_clock::time_point saved_at;
    };

    static u64 NowUs() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }

    /// Waits until the game's own disk reads left the disk alone for IDLE_US. False to stop.
    bool WaitForIdleDisk(std::stop_token stop) {
        while (!stop.stop_requested()) {
            const u64 since = NowUs() - last_demand_us.load(std::memory_order_relaxed);
            if (demand_reads_active.load(std::memory_order_relaxed) == 0 && since >= IDLE_US) {
                return true;
            }
            idle_waits.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return false;
    }

    /// Under the lock.
    void StartWorker() {
        if (!worker.joinable()) {
            worker = std::jthread{[this](std::stop_token stop) { Work(stop); }};
        }
    }

    /// Saves the journals that grew, every SAVE_EVERY (all of them when forced).
    void SaveJournals(bool force) {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::pair<std::wstring, std::vector<u8>>> writes;
        {
            std::scoped_lock lock{learn_mutex};
            for (auto& entry : learners) {
                Learned& learned = *entry.second;
                if (!learned.learner.Dirty() || (!force && now - learned.saved_at < SAVE_EVERY)) {
                    continue;
                }
                writes.emplace_back(learned.journal_path, learned.learner.Serialize());
                learned.learner.MarkSaved();
                learned.saved_at = now;
            }
        }
        for (const auto& [journal_path, bytes] : writes) {
            if (!WriteWholeFile(journal_path, bytes)) {
                save_failures.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    struct Key {
        u32 file;
        u64 block;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key& key) const noexcept {
            return std::hash<u64>{}((key.block * 0x9E3779B97F4A7C15ULL) ^ key.file);
        }
    };
    struct Block {
        std::unique_ptr<u8[]> bytes;
        u32 size{};
        bool ready{};
        bool prefetched{}; ///< read ahead and not asked for yet
        std::list<Key>::iterator lru;
    };
    struct Request {
        u32 file;
        std::wstring path;
        u64 file_size;
        u64 first;
        u64 count;
    };

    RomReadCache() = default;
    ~RomReadCache() {
        if (worker.joinable()) {
            worker.request_stop();
            cv.notify_all();
            worker.join();
        }
    }

    static void CopyOut(u64 block, const u8* bytes, u32 size, u8* data, u64 offset, u64 end) {
        const u64 block_begin = block * BLOCK;
        const u64 from = std::max(offset, block_begin);
        const u64 to = std::min(end, block_begin + size);
        if (to > from) {
            std::memcpy(data + (from - offset), bytes + (from - block_begin),
                        static_cast<size_t>(to - from));
        }
    }

    /// Fills the placeholders of [block, block + run) from buffer, or drops them if the read
    /// failed, and wakes whoever waits for them.
    void Insert(u32 file, u64 block, u64 run, const u8* bytes, size_t bytes_size, bool read,
                bool prefetched) {
        {
            std::scoped_lock lock{mutex};
            for (u64 i = 0; i < run; ++i) {
                const auto it = blocks.find(Key{file, block + i});
                if (it == blocks.end() || it->second.ready) {
                    continue;
                }
                if (!read) {
                    blocks.erase(it);
                    continue;
                }
                const size_t in_run = static_cast<size_t>(i * BLOCK);
                const u32 block_size =
                    static_cast<u32>(std::min<size_t>(BLOCK, bytes_size - in_run));
                Block& entry = it->second;
                if (block_size == BLOCK && !spare.empty()) {
                    entry.bytes = std::move(spare.back());
                    spare.pop_back();
                } else {
                    entry.bytes = std::make_unique_for_overwrite<u8[]>(block_size);
                }
                std::memcpy(entry.bytes.get(), bytes + in_run, block_size);
                entry.size = block_size;
                entry.ready = true;
                entry.prefetched = prefetched;
                lru.push_front(Key{file, block + i});
                entry.lru = lru.begin();
                cached_bytes += block_size;
            }
            Evict();
        }
        cv.notify_all();
    }

    /// Drops the least recently used blocks over the capacity, a quarter of it while the app
    /// is short of memory. Under the lock.
    void Evict() {
        const auto now = std::chrono::steady_clock::now();
        if (now - memory_checked > std::chrono::seconds{2}) {
            memory_checked = now;
            try {
                EnsureStorageApartment();
                const u64 limit = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
                const u64 usage = winrt::Windows::System::MemoryManager::AppMemoryUsage();
                short_of_memory = limit != 0 && (usage >= limit || limit - usage < LOW_FREE);
            } catch (...) {
                short_of_memory = false;
            }
        }
        const size_t full = rom_cache_enabled.load(std::memory_order_relaxed)   ? CAPACITY
                            : rom_learn_enabled.load(std::memory_order_relaxed) ? LEARN_CAPACITY
                                                                                : 0;
        const size_t capacity = short_of_memory ? full / 4 : full;
        while (cached_bytes > capacity && !lru.empty()) {
            const auto it = blocks.find(lru.back());
            lru.pop_back();
            if (it != blocks.end()) {
                cached_bytes -= it->second.size;
                if (it->second.prefetched) {
                    unused_evicted.fetch_add(1, std::memory_order_relaxed);
                }
                if (full != 0 && it->second.size == BLOCK && spare.size() < MAX_SPARE) {
                    spare.push_back(std::move(it->second.bytes));
                }
                blocks.erase(it);
            }
        }
    }

    void Work(std::stop_token stop) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::unordered_map<std::wstring, HANDLE> handles;
        std::vector<u8> prefetch_buffer;
        while (!stop.stop_requested()) {
            Request request;
            {
                std::unique_lock lock{mutex};
                const bool woken = cv.wait_for(lock, std::chrono::seconds{5}, [&] {
                    return stop.stop_requested() || !queue.empty();
                });
                if (stop.stop_requested()) {
                    break;
                }
                if (!woken) {
                    lock.unlock();
                    SaveJournals(false);
                    continue;
                }
                request = std::move(queue.front());
                queue.pop_front();
            }
            HANDLE& file_handle = handles[request.path];
            if (!file_handle) {
                file_handle = CreateFile2FromAppW(request.path.c_str(), GENERIC_READ,
                                                  FILE_SHARE_READ, OPEN_EXISTING, nullptr);
                if (file_handle != INVALID_HANDLE_VALUE) {
                    // Behind the game's own reads on the same disk.
                    FILE_IO_PRIORITY_HINT_INFO hint{};
                    hint.PriorityHint = IoPriorityHintLow;
                    SetFileInformationByHandle(file_handle, FileIoPriorityHintInfo, &hint,
                                               sizeof(hint));
                }
            }
            if (file_handle == INVALID_HANDLE_VALUE) {
                continue;
            }
            u64 block = request.first;
            const u64 stop_block = request.first + request.count;
            while (block < stop_block && !stop.stop_requested()) {
                // Before claiming the blocks: the game must not wait on a read that waits for it.
                if (learners_attached.load(std::memory_order_relaxed) && !WaitForIdleDisk(stop)) {
                    break;
                }
                u64 run = 0;
                {
                    std::scoped_lock lock{mutex};
                    while (block < stop_block && blocks.contains(Key{request.file, block})) {
                        ++block;
                    }
                    while (block + run < stop_block && run < MAX_RUN &&
                           !blocks.contains(Key{request.file, block + run})) {
                        blocks.emplace(Key{request.file, block + run}, Block{});
                        ++run;
                    }
                }
                if (run == 0) {
                    break;
                }
                const u64 first_byte = block * BLOCK;
                const size_t run_bytes = static_cast<size_t>(
                    std::min<u64>(run * BLOCK, request.file_size - first_byte));
                if (prefetch_buffer.size() < run_bytes) {
                    prefetch_buffer.resize(run_bytes);
                }
                const bool read = ReadAt(file_handle, prefetch_buffer.data(), run_bytes,
                                         first_byte);
                prefetched_blocks.fetch_add(read ? run : 0, std::memory_order_relaxed);
                Insert(request.file, block, run, prefetch_buffer.data(), run_bytes, read, true);
                block += run;
            }
        }
        for (const auto& entry : handles) {
            if (entry.second && entry.second != INVALID_HANDLE_VALUE) {
                CloseHandle(entry.second);
            }
        }
        SaveJournals(true);
    }

    void MaybeLog() {
        const u64 now_ms = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        u64 logged_ms = last_log_ms.load(std::memory_order_relaxed);
        if (now_ms - logged_ms < 30'000 ||
            !last_log_ms.compare_exchange_strong(logged_ms, now_ms, std::memory_order_relaxed)) {
            return;
        }
        const u64 reads = disk_reads.load(std::memory_order_relaxed);
        size_t held{};
        bool short_now{};
        {
            std::scoped_lock lock{mutex};
            held = cached_bytes;
            short_now = short_of_memory;
        }
        size_t journal_loaded{}, journal_new{};
        u64 matched{};
        {
            std::scoped_lock lock{learn_mutex};
            for (const auto& entry : learners) {
                journal_loaded += entry.second->learner.LoadedEntries();
                journal_new += entry.second->learner.SessionEntries();
                matched += entry.second->learner.MatchedReads();
            }
        }
        if (!rom_cache_enabled.load(std::memory_order_relaxed)) {
            LOG_INFO(Frontend,
                     "ROM learn: {} reads; blocks {} read ahead and used, {} from disk ({} disk "
                     "reads, {} MiB, {:.1f} ms each), {} waits for one being read; {} blocks "
                     "predicted, {} read ahead, {} dropped unused, {} not queued; journal {} "
                     "loaded + {} this run, {} reads matched; {} MiB held{}{}",
                     requests.load(std::memory_order_relaxed),
                     prefetch_hits.load(std::memory_order_relaxed),
                     misses.load(std::memory_order_relaxed), reads,
                     disk_bytes.load(std::memory_order_relaxed) >> 20,
                     reads ? static_cast<double>(disk_us.load(std::memory_order_relaxed)) /
                                 1000.0 / static_cast<double>(reads)
                           : 0.0,
                     waits.load(std::memory_order_relaxed),
                     predicted_blocks.load(std::memory_order_relaxed),
                     prefetched_blocks.load(std::memory_order_relaxed),
                     unused_evicted.load(std::memory_order_relaxed),
                     dropped_blocks.load(std::memory_order_relaxed), journal_loaded, journal_new,
                     matched, held >> 20, short_now ? " (short of memory)" : "",
                     save_failures.load(std::memory_order_relaxed) ? " (journal not saved)" : "");
            return;
        }
        LOG_INFO(Frontend,
                 "ROM cache: {} reads; blocks {} from memory ({} read ahead), {} from disk; "
                 "{} disk reads, {} MiB, {:.1f} ms each; {} blocks read ahead, {} waits for "
                 "one; {} MiB held{}",
                 requests.load(std::memory_order_relaxed), hits.load(std::memory_order_relaxed),
                 prefetch_hits.load(std::memory_order_relaxed),
                 misses.load(std::memory_order_relaxed), reads,
                 disk_bytes.load(std::memory_order_relaxed) >> 20,
                 reads ? static_cast<double>(disk_us.load(std::memory_order_relaxed)) / 1000.0 /
                             static_cast<double>(reads)
                       : 0.0,
                 prefetched_blocks.load(std::memory_order_relaxed),
                 waits.load(std::memory_order_relaxed), held >> 20,
                 short_now ? " (short of memory)" : "");
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<Key, Block, KeyHash> blocks;
    std::list<Key> lru;
    std::vector<std::unique_ptr<u8[]>> spare;
    size_t cached_bytes{};
    std::unordered_map<std::wstring, u32> file_ids;
    std::deque<Request> queue;
    std::chrono::steady_clock::time_point memory_checked{};
    bool short_of_memory{};
    std::atomic<u64> requests{}, hits{}, misses{}, prefetch_hits{}, prefetched_blocks{},
        disk_reads{}, disk_bytes{}, disk_us{}, waits{}, last_log_ms{}, predicted_blocks{},
        unused_evicted{}, dropped_blocks{}, save_failures{}, idle_waits{}, last_demand_us{};
    std::atomic<int> demand_reads_active{};
    std::atomic<bool> learners_attached{};
    std::mutex learn_mutex; ///< guards learners; never held together with mutex
    std::unordered_map<u32, std::unique_ptr<Learned>> learners;
    std::jthread worker; ///< last: stopped before the rest goes
};

class StorageDirectory;
FileSys::VirtualDir MakeDirectory(StorageFolder folder, std::string path);

class StorageGameFile final : public FileSys::VfsFile {
public:
    StorageGameFile(StorageFile file, FileSys::VirtualDir parent, std::string path,
                    bool force_stream = false)
        : item(std::move(file)), parent(std::move(parent)), path(std::move(path)),
          name(winrt::to_string(item.Name())) {
        if (!force_stream && !item.Path().empty()) {
            handle = CreateFile2FromAppW(item.Path().c_str(), GENERIC_READ, FILE_SHARE_READ,
                                        OPEN_EXISTING, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                LOG_INFO(Frontend, "ROM storage: direct open failed error={}, trying WinRT: {}",
                         GetLastError(), this->path);
            } else {
                wide_path = std::wstring{item.Path()};
                cache_id = RomReadCache::Instance().FileId(wide_path);
                LARGE_INTEGER bytes{};
                if (!GetFileSizeEx(handle, &bytes) || bytes.QuadPart < 0) {
                    CloseHandle(handle);
                    handle = INVALID_HANDLE_VALUE;
                } else {
                    size = static_cast<size_t>(bytes.QuadPart);
                    // Large game files only: a library scan opens many small ones.
                    if (size >= (64ULL << 20)) {
                        on_drive = true;
                        DriveAwake::Instance().Opened(wide_path, size);
                    }
                    disk_cached = size >= (64ULL << 20) && DiskCache() != nullptr;
                    if (disk_cached) {
                        // Its blocks from earlier runs, when it is the same file: path, size
                        // and modification time.
                        FILETIME written{};
                        GetFileTime(handle, nullptr, nullptr, &written);
                        const u64 stamp = (u64{written.dwHighDateTime} << 32) |
                                          written.dwLowDateTime;
                        DiskCache()->Adopt(cache_id, fmt::format("{}|{}|{}",
                                                                 winrt::to_string(wide_path),
                                                                 size, stamp));
                    }
                    // Large game files only: small ones are read once.
                    learning = rom_learn_enabled.load(std::memory_order_relaxed) &&
                               size >= (64ULL << 20) &&
                               RomReadCache::Instance().AttachLearner(cache_id, wide_path, size,
                                                                      name);
                }
            }
        }
        if (handle == INVALID_HANDLE_VALUE) {
            stream = item.OpenReadAsync().get();
            size = static_cast<size_t>(stream.Size());
        }
        LOG_INFO(Frontend, "ROM storage: opened backend={} size={} path={}",
                 handle != INVALID_HANDLE_VALUE ? "FromApp" : "WinRT", size, this->path);
    }
    ~StorageGameFile() override {
        if (on_drive) DriveAwake::Instance().Closed(wide_path);
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (stream) { try { stream.Close(); } catch (...) {} }
    }
    std::string GetName() const override { return name; }
    std::string GetFullPath() const override { return path; }
    size_t GetSize() const override { return size; }
    FileSys::VirtualDir GetContainingDirectory() const override { return parent; }
    bool IsReadable() const override { return true; }
    bool IsDirect() const { return handle != INVALID_HANDLE_VALUE; }
    bool IsWritable() const override { return false; }
    bool Resize(size_t) override { return false; }
    bool Rename(std::string_view) override { return false; }
    size_t Write(const u8*, size_t, size_t) override { return 0; }
    size_t Read(u8* data, size_t length, size_t offset) const override {
        if (offset >= size || !length || !data) return 0;
        length = std::min(length, size - offset);
        // The reads land in the file service's buffers, never in guest memory: a read back's
        // pause need not wait for this thread to stop while the drive answers (pause_skip_io).
        const Common::Permafrost::ScopedBlockingIo blocking_io;
        const Common::HostStalls::FileReadTimer read_timer;
        const u64 trace_us = Common::StorageTrace::NowUs();
        const auto trace_start = std::chrono::steady_clock::now();
        if (handle != INVALID_HANDLE_VALUE && rom_cache_enabled.load(std::memory_order_relaxed)) {
            RomReadCache& cache = RomReadCache::Instance();
            const bool read = cache.Read(cache_id, size, data, length, offset,
                                         [this](u8* bytes, size_t count, u64 at) {
                                             // Serialize seek+read on this handle.
                                             std::scoped_lock lock{mutex};
                                             return ReadAt(handle, bytes, count, at);
                                         });
            if (!read) {
                LogReadFailure(GetLastError());
                read_timer.Done(0);
                return 0;
            }
            // In order with the previous read of this file: read the next blocks ahead.
            const u64 previous_end =
                last_end.exchange(offset + length, std::memory_order_relaxed);
            if (rom_readahead_enabled.load(std::memory_order_relaxed) &&
                offset + RomReadCache::BLOCK >= previous_end &&
                offset <= previous_end + RomReadCache::BLOCK) {
                cache.Prefetch(cache_id, wide_path, size,
                               (offset + length + RomReadCache::BLOCK - 1) / RomReadCache::BLOCK,
                               RomReadCache::PREFETCH_BLOCKS);
            }
            if (learning) {
                cache.Learn(cache_id, offset, length);
            }
            read_timer.Done(length);
            Trace(trace_us, trace_start, offset, length);
            return length;
        }
        if (learning && rom_learn_enabled.load(std::memory_order_relaxed)) {
            RomReadCache& cache = RomReadCache::Instance();
            const bool read = cache.ReadLearned(cache_id, size, data, length, offset,
                                                [this](u8* bytes, size_t count, u64 at) {
                                                    std::scoped_lock lock{mutex};
                                                    return ReadAt(handle, bytes, count, at);
                                                });
            if (!read) {
                LogReadFailure(GetLastError());
                read_timer.Done(0);
                return 0;
            }
            cache.Learn(cache_id, offset, length);
            read_timer.Done(length);
            Trace(trace_us, trace_start, offset, length);
            return length;
        }
        if (disk_cached) {
            RomDiskCache& cache = *DiskCache();
            if (cache.Read(cache_id, offset, data, length, size)) {
                read_timer.Done(length);
                Trace(trace_us, trace_start, offset, length, 'C');
                MaybeLogDiskCache(cache);
                return length;
            }
            // From the drive, stretched to whole blocks so they can be kept.
            const auto [start, span] = RomDiskCache::Expand(offset, length, size);
            if (span != 0) {
                thread_local std::vector<u8> bounce;
                bounce.resize(span);
                bool read;
                {
                    std::scoped_lock lock{mutex};
                    const DriveAwake::GameRead from_drive{on_drive};
                    read = ReadAt(handle, bounce.data(), span, start);
                }
                if (read) {
                    std::memcpy(data, bounce.data() + (offset - start), length);
                    cache.Offer(cache_id, start, bounce.data(), span, size);
                    read_timer.Done(length);
                    Trace(trace_us, trace_start, start, span);
                    MaybeLogDiskCache(cache);
                    return length;
                }
                // A failed stretched read (past what the drive gives): the exact read below.
            }
        }
        std::scoped_lock lock{mutex}; // Serialize seek+read on this file, not the whole VFS.
        const DriveAwake::GameRead from_drive{on_drive};
        size_t done = 0;
        try {
            if (handle != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER position{};
                position.QuadPart = static_cast<LONGLONG>(offset);
                if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
                    LogReadFailure(GetLastError());
                    return 0;
                }
            } else {
                EnsureStorageApartment();
                stream.Seek(offset);
            }
            // At most 1MiB scratch on the brokered route, independent of dump size.
            Buffer buffer{nullptr};
            if (handle == INVALID_HANDLE_VALUE)
                buffer = Buffer{static_cast<unsigned>(std::min<size_t>(ReadChunk, length))};
            while (done < length) {
                const auto count = static_cast<unsigned>(std::min<size_t>(ReadChunk, length - done));
                unsigned received{};
                if (handle != INVALID_HANDLE_VALUE) {
                    DWORD read{};
                    if (!ReadFile(handle, data + done, count, &read, nullptr)) {
                        LogReadFailure(GetLastError());
                        break;
                    }
                    received = read;
                } else {
                    buffer.Length(0);
                    auto result = stream.ReadAsync(buffer, count, InputStreamOptions::None).get();
                    received = result.Length();
                    if (received > count) break;
                    std::memcpy(data + done, result.data(), received);
                }
                done += received;
                if (!received) break;
            }
        } catch (const winrt::hresult_error& e) {
            LogReadFailure(static_cast<unsigned>(e.code().value));
        }
        if (done != length) LogReadFailure(ERROR_READ_FAULT);
        read_timer.Done(done);
        Trace(trace_us, trace_start, offset, done);
        return done;
    }
private:
    /// One read for the storage trace (rom_trace): 'D' from the drive, 'C' from the disk cache.
    void Trace(u64 trace_us, std::chrono::steady_clock::time_point start, size_t offset,
               size_t bytes, char kind = 'D') const {
        if (Common::StorageTrace::enabled.load(std::memory_order_relaxed)) {
            Common::StorageTrace::Record(kind, Common::StorageTrace::IdOf(this), trace_us, offset,
                                         bytes, Common::HostStalls::UsSince(start), 0, 0);
        }
    }
    void LogReadFailure(unsigned error) const {
        storage_read_failure.store(true);
        if (!failed.exchange(true))
            LOG_ERROR(Frontend, "ROM storage: read failed error={} path={} (USB removed/permission?)",
                      error, path);
    }
    StorageFile item;
    FileSys::VirtualDir parent;
    std::string path, name;
    std::wstring wide_path; ///< for the read cache's own handle
    u32 cache_id{};
    bool learning{}; ///< reads go through the learned read-ahead (rom_learn)
    bool disk_cached{}; ///< reads go through the disk cache (rom_cache_mib)
    bool on_drive{}; ///< a large file read straight from the drive (DriveAwake)
    mutable std::atomic<u64> last_end{~0ULL}; ///< end of the previous read, to spot in-order ones
    HANDLE handle{INVALID_HANDLE_VALUE};
    IRandomAccessStreamWithContentType stream{nullptr};
    size_t size{};
    mutable std::mutex mutex;
    mutable std::atomic<bool> failed{};
};

class StorageDirectory final : public FileSys::ReadOnlyVfsDirectory {
public:
    StorageDirectory(StorageFolder folder, std::string path)
        : folder(std::move(folder)), path(std::move(path)), name(winrt::to_string(this->folder.Name())) {}
    std::string GetName() const override { return name; }
    std::string GetFullPath() const override { return path; }
    FileSys::VirtualDir GetParentDirectory() const override {
        const auto parsed = ParseStoragePath(path);
        if (!parsed || parsed->relative.empty()) return {};
        const auto slash = parsed->relative.rfind('/');
        const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
        try {
            EnsureStorageApartment();
            return MakeDirectory(ResolveFolder(*parsed, parent), MakeStoragePath(parsed->token, parent));
        }
        catch (const winrt::hresult_error&) { return {}; }
    }
    FileSys::VirtualFile GetFileRelative(std::string_view relative) const override {
        if (relative.empty() || !ValidStorageRelative(relative)) return {};
        try {
            EnsureStorageApartment();
            const auto slash = relative.rfind('/');
            auto containing = folder;
            std::string parent_path = path;
            if (slash != std::string_view::npos) {
                auto directory = GetDirectoryRelative(relative.substr(0, slash));
                if (!directory) return {};
                return directory->GetFile(relative.substr(slash + 1));
            }
            auto file = containing.GetFileAsync(winrt::to_hstring(relative)).get();
            return std::make_shared<StorageGameFile>(file, MakeDirectory(containing, parent_path),
                                                     path + "/" + std::string{relative});
        } catch (const winrt::hresult_error& e) {
            LOG_WARNING(Frontend, "ROM storage: file unavailable {}: {}", path, winrt::to_string(e.message()));
            return {};
        }
    }
    FileSys::VirtualDir GetDirectoryRelative(std::string_view relative) const override {
        if (!ValidStorageRelative(relative)) return {};
        try {
            EnsureStorageApartment();
            auto next = folder;
            auto remaining = relative;
            while (!remaining.empty()) {
                const auto slash = remaining.find('/');
                next = next.GetFolderAsync(winrt::to_hstring(remaining.substr(0, slash))).get();
                if (slash == std::string_view::npos) break;
                remaining.remove_prefix(slash + 1);
            }
            return MakeDirectory(next, path + (relative.empty() ? "" : "/" + std::string{relative}));
        } catch (const winrt::hresult_error&) { return {}; }
    }
    std::vector<FileSys::VirtualFile> GetFiles() const override {
        std::vector<FileSys::VirtualFile> result;
        try {
            EnsureStorageApartment();
            for (unsigned start = 0; start < MaxEntries; start += PageSize) {
                auto files = folder.GetFilesAsync(Search::CommonFileQuery::DefaultQuery, start, PageSize).get();
                for (const auto& file : files)
                    result.push_back(std::make_shared<StorageGameFile>(file, MakeDirectory(folder, path),
                                      path + "/" + winrt::to_string(file.Name())));
                if (files.Size() < PageSize) break;
            }
        } catch (const winrt::hresult_error&) {}
        return result;
    }
    std::vector<FileSys::VirtualDir> GetSubdirectories() const override {
        std::vector<FileSys::VirtualDir> result;
        try {
            EnsureStorageApartment();
            for (unsigned start = 0; start < MaxEntries; start += PageSize) {
                auto folders = folder.GetFoldersAsync(Search::CommonFolderQuery::DefaultQuery, start, PageSize).get();
                for (const auto& child : folders)
                    result.push_back(MakeDirectory(child, path + "/" + winrt::to_string(child.Name())));
                if (folders.Size() < PageSize) break;
            }
        } catch (const winrt::hresult_error&) {}
        return result;
    }
private:
    StorageFolder folder;
    std::string path, name;
};
FileSys::VirtualDir MakeDirectory(StorageFolder folder, std::string path) {
    return std::make_shared<StorageDirectory>(std::move(folder), std::move(path));
}

class UwpFilesystem final : public FileSys::RealVfsFilesystem {
public:
    FileSys::VirtualFile OpenFile(std::string_view path, FileSys::OpenMode mode) override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::OpenFile(path, mode);
        const auto parsed = ParseStoragePath(path);
        if (!parsed || parsed->relative.empty() || mode != FileSys::OpenMode::Read) return {};
        try {
            EnsureStorageApartment();
            if (!StorageApplicationPermissions::FutureAccessList().ContainsItem(winrt::to_hstring(parsed->token))) return {};
            const auto slash = parsed->relative.rfind('/');
            const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
            const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
            auto folder = ResolveFolder(*parsed, parent);
            auto file = folder.GetFileAsync(winrt::to_hstring(name)).get();
            return std::make_shared<StorageGameFile>(file, MakeDirectory(folder, MakeStoragePath(parsed->token, parent)),
                                                     std::string{path});
        } catch (const winrt::hresult_error& e) {
            last_open_error = e.code();
            LOG_ERROR(Frontend, "ROM storage: open failed {}: {}", path, HresultText(e));
            return {};
        }
    }
    FileSys::VirtualDir OpenDirectory(std::string_view path, FileSys::OpenMode mode) override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::OpenDirectory(path, mode);
        const auto parsed = ParseStoragePath(path);
        if (!parsed || mode != FileSys::OpenMode::Read) return {};
        try {
            EnsureStorageApartment();
            return MakeDirectory(ResolveFolder(*parsed, parsed->relative), std::string{path});
        }
        catch (const winrt::hresult_error&) { return {}; }
    }
    FileSys::VfsEntryType GetEntryType(std::string_view path) const override {
        if (!IsStoragePath(path)) return RealVfsFilesystem::GetEntryType(path);
        const auto parsed = ParseStoragePath(path);
        if (!parsed) return FileSys::VfsEntryType::None;
        try {
            EnsureStorageApartment();
            if (parsed->relative.empty()) {
                ResolveFolder(*parsed, "");
                return FileSys::VfsEntryType::Directory;
            }
            const auto slash = parsed->relative.rfind('/');
            const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
            const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
            auto item = ResolveFolder(*parsed, parent).TryGetItemAsync(winrt::to_hstring(name)).get();
            if (!item) return FileSys::VfsEntryType::None;
            return item.IsOfType(StorageItemTypes::Folder) ? FileSys::VfsEntryType::Directory : FileSys::VfsEntryType::File;
        } catch (const winrt::hresult_error&) { return FileSys::VfsEntryType::None; }
    }
};

void ScanFolder(StorageFolder folder, const std::string& token, const std::wstring& source,
                std::string relative, unsigned depth, unsigned& visited,
                LibraryScan& scan, std::stop_token stop) {
    for (unsigned start = 0; !stop.stop_requested(); start += PageSize) {
        auto items = folder.GetItemsAsync(start, PageSize).get();
        for (const auto& item : items) {
            if (stop.stop_requested()) return;
            if (++visited > MaxEntries) { scan.limited = true; return; }
            const auto name = winrt::to_string(item.Name());
            const auto child = relative.empty() ? name : relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            if (item.IsOfType(StorageItemTypes::Folder)) {
                if (depth < 4) {
                    try { ScanFolder(item.as<StorageFolder>(), token, source, child, depth + 1, visited, scan, stop); }
                    catch (const winrt::hresult_error& e) { AddError(scan, ErrorText(e)); }
                }
            } else {
                const auto p = std::filesystem::path{winrt::to_hstring(child).c_str()};
                auto ext = p.extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (!IsGameExtension(ext)) continue;
                LibraryEntry entry{p, p.stem().wstring()};
                entry.launch_path = MakeStoragePath(token, child);
                entry.source_name = source;
                // Enumerated items carry their dates: no extra call per file.
                try { entry.added = static_cast<std::int64_t>(winrt::clock::to_time_t(item.DateCreated())); }
                catch (const winrt::hresult_error&) {}
                scan.entries.push_back(std::move(entry));
            }
            if (scan.limited) return;
        }
        if (items.Size() < PageSize) break;
    }
}
} // namespace

void SetDriveAwake(std::uint32_t seconds) {
    DriveAwake::Instance().Configure(std::min<u32>(seconds, 60));
}

void SetRomReadCache(bool enabled) {
    rom_cache_enabled.store(enabled, std::memory_order_relaxed);
}

void SetRomReadAhead(bool enabled) {
    rom_readahead_enabled.store(enabled, std::memory_order_relaxed);
}

void SetRomLearn(bool enabled) {
    rom_learn_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        // The game's files are opened before its settings are read: what was read ahead by then
        // (160 blocks, 40 MiB) would stay for the whole session, with nobody to ask for it.
        RomReadCache::Instance().DropUnused();
    }
}

void SetRomDiskCacheKeep(bool keep) {
    rom_disk_cache_keep.store(keep, std::memory_order_relaxed);
}

void SetRomDiskCacheMiB(std::uint32_t mib) {
    // Up to 8 GiB: a 1 GiB cache was refilled by the boot of Metroid Prime Remastered alone, and
    // 645 MiB of its reads went to the drive again in one session (0.4.4.28).
    rom_disk_cache_mib.store(std::min<u32>(mib, 8192), std::memory_order_relaxed);
    rom_disk_cache_configured.store(true, std::memory_order_release);
}

bool ConsumeStorageReadFailure() { return storage_read_failure.exchange(false); }
void ForgetOpenedFolders() {
    std::scoped_lock lock{source_mutex};
    source_folders.clear();
}

namespace {
std::atomic<bool> storage_arrived{};
// How many removable drives the library should find: a volume arrives before it can be listed.
std::atomic<bool> drive_mounting{};
std::atomic<int> known_drives{};
std::mutex watcher_mutex;
winrt::Windows::Devices::Enumeration::DeviceWatcher storage_watcher{nullptr};
} // namespace
void WatchRemovableStorage() {
    using namespace winrt::Windows::Devices::Enumeration;
    std::scoped_lock lock{watcher_mutex};
    if (storage_watcher) return;
    try {
        // Disk volumes (GUID_DEVINTERFACE_VOLUME). Windows.Devices.Portable's StorageDevice selector
        // is not registered on Xbox (0x80040154).
        storage_watcher = DeviceInformation::CreateWatcher(
            L"System.Devices.InterfaceClassGuid:=\"{53F5630D-B6BF-11D0-94F2-00A0C91EFB8B}\" AND "
            L"System.Devices.InterfaceEnabled:=System.StructuredQueryType.Boolean#True");
        // The watcher first reports the drives already there; only later ones are arrivals.
        auto enumerated = std::make_shared<std::atomic<bool>>(false);
        storage_watcher.Added([enumerated](const auto&, const DeviceInformation& device) {
            if (!enumerated->load()) return;
            WriteDiag("storage: removable drive arrived: " + winrt::to_string(device.Name()));
            {
                std::scoped_lock lock{source_mutex};
                source_folders.clear();
                source_grace_end.reset(); // A drive that is still mounting gets the full wait again.
            }
            drive_mounting = true;
            storage_arrived = true;
        });
        storage_watcher.Removed([](const auto&, const DeviceInformationUpdate&) {
            ForgetOpenedFolders();
            if (known_drives > 0) --known_drives;
        });
        storage_watcher.EnumerationCompleted([enumerated](const auto&, const auto&) { *enumerated = true; });
        storage_watcher.Start();
    } catch (const winrt::hresult_error& e) {
        storage_watcher = nullptr;
        WriteDiag("storage: removable drive watcher unavailable: " + HresultText(e));
    }
}
bool ConsumeRemovableStorageArrival() { return storage_arrived.exchange(false); }
std::uint64_t StorageFileStamp(std::string_view path) {
    const auto parsed = ParseStoragePath(path);
    if (!parsed) {
        std::error_code ec;
        const auto value = std::filesystem::last_write_time(std::filesystem::u8path(path), ec);
        return ec ? 0 : static_cast<std::uint64_t>(value.time_since_epoch().count());
    }
    try {
        EnsureStorageApartment();
        const auto slash = parsed->relative.rfind('/');
        const auto parent = slash == std::string::npos ? "" : parsed->relative.substr(0, slash);
        const auto name = slash == std::string::npos ? parsed->relative : parsed->relative.substr(slash + 1);
        const auto file = ResolveFolder(*parsed, parent).GetFileAsync(winrt::to_hstring(name)).get();
        return static_cast<std::uint64_t>(file.GetBasicPropertiesAsync().get().DateModified().time_since_epoch().count());
    } catch (...) { return 0; }
}
std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop) {
    return BrowseStorageFolder(path, stop, [](std::string_view name) {
        auto ext = std::filesystem::u8path(name).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
        return ext == ".nsp" || ext == ".xci" || ext == ".nca" || ext == ".nsz" || ext == ".xcz";
    });
}

std::vector<StorageBrowserEntry> BrowseStorageFolder(std::string_view path, std::stop_token stop,
                                                     const std::function<bool(std::string_view)>& keep) {
    std::vector<StorageBrowserEntry> result;
    const auto parsed = ParseStoragePath(path);
    if (!parsed) return result;
    EnsureStorageApartment();
    const auto folder = ResolveFolder(*parsed, parsed->relative);
    for (unsigned start = 0; start < 10000 && !stop.stop_requested(); start += PageSize) {
        const auto items = folder.GetItemsAsync(start, PageSize).get();
        for (const auto& item : items) {
            const auto name = winrt::to_string(item.Name());
            const auto child = parsed->relative.empty() ? name : parsed->relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            const bool directory = item.IsOfType(StorageItemTypes::Folder);
            if (!directory && !keep(name)) continue;
            result.push_back({MakeStoragePath(parsed->token, child), std::wstring{item.Name()}, directory});
        }
        if (items.Size() < PageSize) break;
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.folder != b.folder ? a.folder > b.folder : a.name < b.name;
    });
    return result;
}

std::string RememberFolder(const StorageFolder& folder, std::string_view prefix) {
    EnsureStorageApartment();
    auto list = StorageApplicationPermissions::FutureAccessList();
    unsigned count = 0;
    std::string token;
    const auto path = folder.Path();
    for (const auto& entry : list.Entries()) {
        const auto existing = winrt::to_string(entry.Token);
        if (!existing.starts_with(prefix)) continue;
        ++count;
        // Reauthorizing the same path updates its token rather than duplicating games.
        try {
            if (!path.empty() && list.GetFolderAsync(entry.Token).get().Path() == path) token = existing;
        } catch (const winrt::hresult_error&) {
            if (!path.empty() && entry.Metadata == path) token = existing;
        }
    }
    if (token.empty()) {
        if (count >= MaxSources) throw std::runtime_error(I18n::ToUtf8(I18n::Tr(I18n::Text::FolderLimit)));
        GUID guid{};
        winrt::check_hresult(CoCreateGuid(&guid));
        token = prefix;
        const auto* bytes = reinterpret_cast<const unsigned char*>(&guid);
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(guid); ++i) { token += hex[bytes[i] >> 4]; token += hex[bytes[i] & 15]; }
    }
    list.AddOrReplace(winrt::to_hstring(token), folder, path);
    return token;
}

std::string RememberGameFolder(const StorageFolder& folder) { return RememberFolder(folder, GameTokenPrefix); }
std::string RememberContentFolder(const StorageFolder& folder) { return RememberFolder(folder, ContentTokenPrefix); }
std::vector<StorageBrowserEntry> ContentFolderSources() {
    EnsureStorageApartment(); std::vector<StorageBrowserEntry> result;
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries()) {
        const auto token = winrt::to_string(entry.Token);
        if (!IsSourceToken(token) || IsDriveToken(token)) continue;
        const auto name = std::filesystem::path{std::wstring{entry.Metadata}}.filename().wstring();
        result.push_back({MakeStoragePath(token), name.empty() ? L"USB" : name, true});
    }
    return result;
}
namespace {
/// Lower case, backslashes, no trailing one: two spellings of a folder compare equal.
std::wstring FolderKey(std::wstring text) {
    for (auto& c : text) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
    while (!text.empty() && text.back() == L'\\') text.pop_back();
    return text;
}
std::vector<StorageFolder> RemovableDrives(std::stop_token stop) {
    std::vector<StorageFolder> drives;
    const auto deadline = std::chrono::steady_clock::now() + SourceWait;
    const bool mounting = drive_mounting.exchange(false);
    while (true) {
        drives.clear();
        for (const auto& drive : KnownFolders::RemovableDevices().GetFoldersAsync().get())
            if (drive.Path().size() >= 2 && drive.Path()[1] == L':') drives.push_back(drive);
        if (!mounting || static_cast<int>(drives.size()) > known_drives || stop.stop_requested() ||
            std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(SourceRetry);
    }
    known_drives = static_cast<int>(drives.size());
    return drives;
}
/// Lists one drive, the folders nearest its root first. A drive can hold far more than games, so
/// the walk is bounded in depth, entries and time; a folder deeper than that can still be added.
void ScanDrive(const std::wstring& root, const std::string& token, const std::wstring& source,
               const std::vector<std::wstring>& added, std::chrono::steady_clock::time_point deadline,
               LibraryScan& scan, std::stop_token stop) {
    struct Folder { std::wstring path; std::string relative; unsigned depth; };
    std::deque<Folder> pending{{FolderKey(root), {}, 0}};
    const auto began = std::chrono::steady_clock::now();
    const auto first = scan.entries.size();
    unsigned visited = 0, folders = 0, refused = 0;
    bool complete = true;
    while (!pending.empty() && complete && !stop.stop_requested()) {
        const auto folder = std::move(pending.front());
        pending.pop_front();
        // Its games are already listed under the folder the player added, or it holds updates and DLC.
        if (std::find(added.begin(), added.end(), FolderKey(folder.path)) != added.end()) continue;
        ++folders;
        WIN32_FIND_DATAW item{};
        const auto find = FindFirstFileExFromAppW((folder.path + L"\\*").c_str(), FindExInfoBasic, &item,
                                                  FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND) ++refused;
            continue;
        }
        do {
            if (++visited > MaxEntries || std::chrono::steady_clock::now() >= deadline) { complete = false; break; }
            const std::wstring_view file{item.cFileName};
            // "." and "..", hidden folders of other systems, $RECYCLE.BIN and links.
            if (file.empty() || file.front() == L'.' || file.front() == L'$' ||
                (item.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM))) continue;
            const auto name = winrt::to_string(file);
            const auto child = folder.relative.empty() ? name : folder.relative + "/" + name;
            if (!ValidStorageRelative(child)) continue;
            if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (folder.depth < 4)
                    pending.push_back({folder.path + L"\\" + item.cFileName, child, folder.depth + 1});
                continue;
            }
            const std::filesystem::path relative{winrt::to_hstring(child).c_str()};
            auto ext = winrt::to_string(relative.extension().wstring());
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            // Loose NCAs on a drive are mostly firmware and update parts, not games.
            if (!IsGameExtension(ext) || ext == ".nca") continue;
            LibraryEntry entry{relative, relative.stem().wstring()};
            entry.launch_path = MakeStoragePath(token, child);
            entry.source_name = source;
            const auto ticks = (static_cast<std::uint64_t>(item.ftCreationTime.dwHighDateTime) << 32) |
                               item.ftCreationTime.dwLowDateTime;
            // 100 ns ticks since 1601 to Unix seconds.
            if (ticks > 116444736000000000ULL)
                entry.added = static_cast<std::int64_t>((ticks - 116444736000000000ULL) / 10000000ULL);
            // Another file under the same name (another drive too) is read again.
            entry.stamp = LibraryCache::Stamp(
                (static_cast<std::uint64_t>(item.nFileSizeHigh) << 32) | item.nFileSizeLow,
                (static_cast<std::uint64_t>(item.ftLastWriteTime.dwHighDateTime) << 32) | item.ftLastWriteTime.dwLowDateTime);
            scan.entries.push_back(std::move(entry));
        } while (FindNextFileW(find, &item) && !stop.stop_requested());
        FindClose(find);
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
    WriteDiag("storage: searched drive " + winrt::to_string(root) + " in " + std::to_string(took.count()) + " ms: " +
              std::to_string(scan.entries.size() - first) + " games, " + std::to_string(folders) + " folders, " +
              std::to_string(visited) + " entries, " + std::to_string(refused) + " refused" +
              (complete ? "" : " (stopped early)"));
}
/// `added`: the folders the search leaves out, as FolderKey.
void ScanDrives(bool search, const std::vector<std::wstring>& added, LibraryScan& scan, std::stop_token stop) {
    const auto drives = search ? RemovableDrives(stop) : std::vector<StorageFolder>{};
    auto list = StorageApplicationPermissions::FutureAccessList();
    const auto token_of = [](const StorageFolder& drive) {
        return std::string{DriveTokenPrefix} + static_cast<char>(towlower(drive.Path()[0]));
    };
    // Drives that left, or all of them once the player turns the search off.
    std::vector<winrt::hstring> gone;
    for (const auto& entry : list.Entries()) {
        const auto token = winrt::to_string(entry.Token);
        if (IsDriveToken(token) && std::none_of(drives.begin(), drives.end(), [&](const auto& d) { return token_of(d) == token; }))
            gone.push_back(entry.Token);
    }
    for (const auto& token : gone) list.Remove(token);
    const auto deadline = std::chrono::steady_clock::now() + DriveSearchTime;
    for (const auto& drive : drives) {
        if (stop.stop_requested()) return;
        const std::wstring root{drive.Path()};
        try {
            const auto token = token_of(drive);
            // In the access list like an added folder, so games open the same way.
            list.AddOrReplace(winrt::to_hstring(token), drive, root);
            ScanDrive(root, token, std::wstring{drive.DisplayName()}, added, deadline, scan, stop);
        } catch (const winrt::hresult_error& e) {
            WriteDiag("storage: drive " + winrt::to_string(root) + " not searched: " + HresultText(e));
        }
    }
}
} // namespace

LibraryScan ScanExternalGameFolders(std::stop_token stop, bool find_on_drives) {
    EnsureStorageApartment();
    ForgetOpenedFolders();
    LibraryScan result;
    unsigned visited = 0, sources = 0;
    // A copy: reopening a source by path rewrites its entry in the list.
    std::vector<winrt::hstring> tokens;
    std::vector<std::wstring> scanned;
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries())
        tokens.push_back(entry.Token);
    for (const auto& entry_token : tokens) {
        if (stop.stop_requested()) break;
        const auto token = winrt::to_string(entry_token);
        if (!IsGameToken(token)) continue;
        if (++sources > MaxSources) { result.limited = true; break; }
        const auto first = result.entries.size();
        try {
            auto folder = OpenSource(entry_token);
            ScanFolder(folder, token, std::wstring{folder.Name()}, "", 0, visited, result, stop);
            scanned.push_back(FolderKey(std::wstring{folder.Path()}));
        } catch (const winrt::hresult_error& e) { AddError(result, ErrorText(e)); }
        DropPackageParts(result.entries, first); // Per folder: relative paths repeat across them.
        if (result.limited) break;
    }
    // The folders added for updates, DLC and mods hold no games. One that is a whole drive is still
    // searched: its games would be lost, and its updates and DLC are told apart by their metadata.
    for (const auto& entry : StorageApplicationPermissions::FutureAccessList().Entries()) {
        if (!winrt::to_string(entry.Token).starts_with(ContentTokenPrefix)) continue;
        if (auto folder = FolderKey(std::wstring{entry.Metadata}); folder.size() > 2) scanned.push_back(std::move(folder));
    }
    // A drive that cannot be searched is not an error: the player did not ask for it.
    try { ScanDrives(find_on_drives, scanned, result, stop); }
    catch (const winrt::hresult_error& e) { WriteDiag("storage: drives not searched: " + HresultText(e)); }
    return result;
}

std::optional<std::string> StoragePathForHostPath(std::wstring_view host_path) {
    EnsureStorageApartment();
    const auto lower = [](std::wstring text) {
        for (auto& c : text) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
        return text;
    };
    const std::wstring wanted = lower(std::wstring{host_path});
    auto list = StorageApplicationPermissions::FutureAccessList();
    // The added folders first: a drive's search leaves their games to them.
    std::vector<AccessCache::AccessListEntry> sources;
    for (const auto& entry : list.Entries())
        if (IsGameToken(winrt::to_string(entry.Token))) sources.push_back(entry);
    for (const auto& entry : list.Entries())
        if (IsDriveToken(winrt::to_string(entry.Token))) sources.push_back(entry);
    for (const auto& entry : sources) {
        const auto token = winrt::to_string(entry.Token);
        // Metadata is the folder's path as it was added; a reconnected drive keeps its letter.
        std::wstring folder{entry.Metadata};
        if (folder.empty()) {
            try { folder = std::wstring{list.GetFolderAsync(entry.Token).get().Path()}; }
            catch (const winrt::hresult_error&) { continue; }
        }
        folder = lower(std::move(folder));
        while (!folder.empty() && folder.back() == L'\\') folder.pop_back();
        if (folder.empty() || wanted.size() <= folder.size() + 1 || !wanted.starts_with(folder) ||
            wanted[folder.size()] != L'\\')
            continue;
        // The relative part keeps its original case: the folder lookups are by name.
        std::wstring relative{host_path.substr(folder.size() + 1)};
        std::replace(relative.begin(), relative.end(), L'\\', L'/');
        const std::string utf8 = winrt::to_string(relative);
        if (!ValidStorageRelative(utf8)) return std::nullopt;
        return MakeStoragePath(token, utf8);
    }
    return std::nullopt;
}

FileSys::VirtualFilesystem MakeUwpFilesystem() { return std::make_shared<UwpFilesystem>(); }

std::string CheckExternalGame(std::string_view path) {
    if (!IsStoragePath(path)) return {};
    try {
        auto fs = MakeUwpFilesystem();
        last_open_error = S_OK;
        auto file = fs->OpenFile(path, FileSys::OpenMode::Read);
        if (!file && last_open_error == E_ACCESSDENIED) {
            WriteDiag("storage: access denied opening " + std::string{path});
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameAccessDenied));
        }
        if (!file) return I18n::ToUtf8(I18n::Tr(I18n::Text::GameOpenFailed));
        std::array<u8, 64> bytes{};
        const auto size = file->GetSize();
        if (!size || file->Read(bytes.data(), std::min(bytes.size(), size), 0) != std::min(bytes.size(), size))
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadFailed));
        // Exercise 64-bit offsets before spending time constructing the guest.
        if (size > (u64{1} << 32) + bytes.size() &&
            file->Read(bytes.data(), bytes.size(), (u64{1} << 32) + 1) != bytes.size())
            return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadPast4GiB));
        const auto count = std::min(bytes.size(), size);
        if (file->Read(bytes.data(), count, size - count) != count ||
            file->Read(bytes.data(), 1, size) != 0) return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadEndFailed));
        LOG_INFO(Frontend, "ROM storage: preflight passed size={} path={}", size, path);
        return {};
    } catch (const winrt::hresult_error& e) { return ErrorText(e); }
      catch (const std::exception& e) {
        LOG_WARNING(Frontend, "ROM storage: preflight failed path={}: {}", path, e.what());
        return I18n::ToUtf8(I18n::Tr(I18n::Text::GameReadFailed));
    }
}

bool RunRomStorageGate(bool restore, const std::function<void(std::string)>& diagnostic) {
    try {
        auto require = [](bool success, const char* message) {
            if (!success) throw std::runtime_error(message);
        };
        const auto settings = ApplicationData::Current().LocalSettings().Values();
        constexpr auto setting = L"rom-storage-gate-token";
        auto folder = ApplicationData::Current().LocalFolder().GetFolderAsync(L"rom-storage-gate").get();
        std::string token;
        if (restore) {
            require(settings.HasKey(setting), "missing gate token from preceding launch");
            token = winrt::to_string(winrt::unbox_value<winrt::hstring>(settings.Lookup(setting)));
            folder = StorageApplicationPermissions::FutureAccessList().GetFolderAsync(winrt::to_hstring(token)).get();
        } else {
            token = RememberGameFolder(folder);
            settings.Insert(setting, winrt::box_value(winrt::to_hstring(token)));
        }
        require(RememberGameFolder(folder) == token, "reauthorization duplicated the source");
        const auto path = MakeStoragePath(token, "fixture.bin");
        const auto item = folder.GetFileAsync(L"fixture.bin").get();
        const auto parent = MakeDirectory(folder, MakeStoragePath(token));
        auto direct = std::make_shared<StorageGameFile>(item, parent, path);
        auto brokered = std::make_shared<StorageGameFile>(item, parent, path, true);
        require(direct->IsDirect(), "fixture direct FromApp open failed");
        const size_t expected_size = (u64{1} << 32) + 2 * ReadChunk + 257;
        require(direct->GetSize() == expected_size && brokered->GetSize() == expected_size, "64-bit file size mismatch");
        auto verify = [&](const FileSys::VirtualFile& file, size_t offset, size_t length) {
            std::vector<u8> bytes(length, 0);
            const auto expected = offset >= expected_size ? 0 : std::min(length, expected_size - offset);
            require(file->Read(bytes.data(), length, offset) == expected, "read length/EOF mismatch");
            for (size_t i = 0; i < expected; ++i) {
                const u64 position = offset + i;
                const auto value = static_cast<u8>((position * 17) ^ (position >> 16) ^ 0x5a);
                require(bytes[i] == value, "reference bytes mismatch");
            }
        };
        for (const FileSys::VirtualFile& file : {FileSys::VirtualFile{direct}, FileSys::VirtualFile{brokered}}) {
            verify(file, 0, 2 * ReadChunk + 257);
            verify(file, 13, ReadChunk + 101); // crosses the bounded read chunk
            verify(file, (u64{1} << 32) - 97, 512);
            verify(file, (u64{1} << 32) + 1, 64);
            verify(file, expected_size - 64, 128);
            verify(file, expected_size, 64);
            verify(file, SIZE_MAX, 64);
            require(!file->Resize(0) && !file->Rename("changed.bin") &&
                    file->Write(nullptr, 1, 0) == 0, "external VFS allowed mutation");
        }
        std::atomic<bool> concurrent_ok{true};
        {
            std::array<std::jthread, 4> workers;
            for (unsigned worker = 0; worker < workers.size(); ++worker) {
                workers[worker] = std::jthread([&, worker] {
                    // Intentionally no apartment: exercise the ordinary core worker path.
                    try {
                        for (unsigned i = 0; i < 32; ++i) {
                            const size_t offset = i % 2 ? (u64{1} << 32) + 1 : 13 + worker * 29;
                            verify(direct, offset, 64);
                            verify(brokered, offset, 64);
                        }
                    } catch (...) { concurrent_ok = false; }
                });
            }
        }
        require(concurrent_ok, "concurrent offset reads mismatch");
        auto fs = MakeUwpFilesystem();
        require(fs->GetEntryType(path) == FileSys::VfsEntryType::File, "token VFS entry type mismatch");
        auto virtual_file = fs->OpenFile(path, FileSys::OpenMode::Read);
        require(bool(virtual_file), "token VFS open failed");
        verify(virtual_file, (u64{1} << 32) + 1, 64);
        require(bool(virtual_file->GetContainingDirectory()->GetFile("fixture.bin")), "sibling open failed");
        require(!fs->OpenFile(path, FileSys::OpenMode::ReadWrite), "writable external open allowed");
        require(!fs->OpenFile(MakeStoragePath(token, "../fixture.bin"), FileSys::OpenMode::Read), "traversal allowed");
        require(!fs->OpenFile(MakeStoragePath("jadyx-games-missing", "fixture.bin"), FileSys::OpenMode::Read), "missing token opened");
        require(CheckExternalGame(path).empty(), "preflight failed");
        const auto scan = ScanExternalGameFolders({});
        unsigned catalog_entries = 0;
        bool nested_a = false, nested_b = false;
        for (const auto& entry : scan.entries) {
            const auto parsed = ParseStoragePath(entry.launch_path);
            if (!parsed || parsed->token != token) continue;
            ++catalog_entries;
            nested_a |= parsed->relative == "a/same.nro";
            nested_b |= parsed->relative == "b/same.nro";
        }
        require(catalog_entries == 72 && nested_a && nested_b, "paged/nested catalog identity mismatch");
        const auto nested = fs->OpenDirectory(MakeStoragePath(token, "a"), FileSys::OpenMode::Read);
        require(bool(nested), "nested directory open failed");
        require(nested->GetParentDirectory()->GetFullPath() == MakeStoragePath(token), "directory parent escaped the source");
        auto homebrew = nested->GetFile("same.nro");
        require(homebrew && Loader::AppLoader_NRO::IdentifyType(homebrew) == Loader::FileType::NRO,
                "core loader cannot identify token-scoped homebrew");
        auto homebrew_item = folder.GetFolderAsync(L"a").get().GetFileAsync(L"same.nro").get();
        auto streamed_homebrew = std::make_shared<StorageGameFile>(homebrew_item, nested,
            MakeStoragePath(token, "a/same.nro"), true);
        require(Loader::AppLoader_NRO::IdentifyType(streamed_homebrew) == Loader::FileType::NRO,
                "core loader cannot identify brokered homebrew");
        Loader::AppLoader_NRO direct_loader{homebrew}, stream_loader{streamed_homebrew};
        std::string direct_title, stream_title;
        require(direct_loader.ReadTitle(direct_title) == stream_loader.ReadTitle(stream_title) &&
                direct_title == stream_title, "core metadata differs between backends");
        if (restore) {
            StorageApplicationPermissions::FutureAccessList().Remove(winrt::to_hstring(token));
            settings.Remove(setting);
            require(!fs->OpenFile(path, FileSys::OpenMode::Read), "revoked token opened a new file");
        }
        diagnostic(std::string("ROM storage gate PASS phase=") + (restore ? "restore" : "record") +
                   " size=" + std::to_string(expected_size) +
                   " direct+forced-WinRT reference/EOF/chunks/concurrency/token/sibling/readonly/catalog72/loader OK");
        return true;
    } catch (const winrt::hresult_error& e) {
        diagnostic("ROM storage gate FAIL: " + winrt::to_string(e.message()));
    } catch (const std::exception& e) { diagnostic(std::string("ROM storage gate FAIL: ") + e.what()); }
    return false;
}
} // namespace Jadyx
