// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <utility>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/thread.h"
#include "video_core/renderer_d3d12/diagnostics/d3d12_file_saver.h"

namespace D3D12::FileSaver {
namespace {

/// Of files waiting, in memory. A capture larger than this still goes, alone.
constexpr size_t MOST_BYTES = size_t{48} << 20;
constexpr size_t PIECE_BYTES = size_t{1} << 20;

struct File {
    std::filesystem::path path;
    std::string bytes;
};

struct Saver {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<File> files;
    size_t bytes{}; ///< Of `files` and the one being written.
    bool running{};
};

/// Never freed: its thread may be inside a write when the app closes.
Saver& Get() {
    static Saver* const saver = new Saver;
    return *saver;
}

void Write(const File& file) {
    std::error_code error;
    std::filesystem::create_directories(file.path.parent_path(), error);
    std::ofstream stream{file.path, std::ios::binary | std::ios::trunc};
    for (size_t at = 0; at < file.bytes.size() && stream; at += PIECE_BYTES) {
        stream.write(file.bytes.data() + at,
                     static_cast<std::streamsize>((std::min)(PIECE_BYTES, file.bytes.size() - at)));
    }
    stream.close();
    if (!stream) {
        LOG_WARNING(Render, "D3D12: could not write {}", file.path.string());
    }
}

void Run() {
    Common::SetCurrentThreadName("FileSaver");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    Saver& saver = Get();
    std::unique_lock lock{saver.mutex};
    for (;;) {
        saver.wake.wait(lock, [&saver] { return !saver.files.empty(); });
        const File file = std::move(saver.files.front());
        saver.files.pop_front();
        lock.unlock();
        try {
            Write(file);
        } catch (const std::exception& e) {
            LOG_WARNING(Render, "D3D12: could not write a file: {}", e.what());
        }
        lock.lock();
        saver.bytes -= file.bytes.size();
    }
}

} // namespace

bool HasRoom() {
    Saver& saver = Get();
    std::scoped_lock lock{saver.mutex};
    return saver.bytes < MOST_BYTES;
}

void Save(std::filesystem::path path, std::string bytes) {
    Saver& saver = Get();
    std::scoped_lock lock{saver.mutex};
    if (saver.bytes >= 2 * MOST_BYTES) {
        LOG_WARNING(Render, "D3D12: {} not written, {} MiB still wait", path.string(),
                    saver.bytes >> 20);
        return;
    }
    if (!std::exchange(saver.running, true)) {
        std::thread{Run}.detach();
    }
    saver.bytes += bytes.size();
    saver.files.push_back({std::move(path), std::move(bytes)});
    saver.wake.notify_one();
}

} // namespace D3D12::FileSaver
