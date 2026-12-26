// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "jadyx/app/profile_sweep.h"

#ifdef JADYX_PGO_INSTRUMENT

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include <windows.h>
// clang-format off
#include <pgobootrun.h>
// clang-format on

#include "common/common_types.h"
#include "common/zstd_compression.h"
#include "jadyx/app/boot_diag.h"

namespace Jadyx::ProfileSweep {
namespace {

constexpr auto EVERY = std::chrono::minutes{4};
constexpr u32 FILE_MAGIC = 0x3243474A; // "JGC2"

struct State {
    std::mutex mutex; ///< The runtime writes one sweep at a time.
    std::condition_variable wake;
    std::thread thread;
    std::string name;
    std::filesystem::path folder;
    std::filesystem::path file;
    int number{};
    bool over{};
};

State& Get() {
    static State* const state = new State;
    return *state;
}

/// Adds the file to the one with all of them, in pieces: these run while a game fills the memory.
bool Pack(const std::filesystem::path& from, const std::filesystem::path& to, u64& bytes,
          u64& packed_bytes) {
    constexpr std::size_t PIECE = std::size_t{4} << 20;
    std::error_code error;
    const u64 size = std::filesystem::file_size(from, error);
    std::ifstream input{from, std::ios::binary};
    std::ofstream output{to, std::ios::binary | std::ios::app};
    if (error || !input || !output) {
        return false;
    }
    const auto put = [&output](u32 value) {
        output.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const std::string name = from.filename().string();
    put(FILE_MAGIC);
    put(static_cast<u32>(name.size()));
    put(static_cast<u32>(size));
    output.write(name.data(), static_cast<std::streamsize>(name.size()));
    std::vector<u8> piece(PIECE);
    for (u64 left = size; left != 0;) {
        const auto count = static_cast<std::size_t>((std::min)(u64{PIECE}, left));
        if (!input.read(reinterpret_cast<char*>(piece.data()), static_cast<std::streamsize>(count))) {
            return false;
        }
        const auto packed = Common::Compression::CompressDataZSTDDefault(piece.data(), count);
        put(static_cast<u32>(packed.size()));
        output.write(reinterpret_cast<const char*>(packed.data()),
                     static_cast<std::streamsize>(packed.size()));
        left -= count;
        packed_bytes += packed.size();
    }
    output.close();
    bytes += size;
    return static_cast<bool>(output);
}

/// With the mutex held. Every sweep starts the counts again from zero.
void Write(State& state) {
    const auto start = std::chrono::steady_clock::now();
    PogoAutoSweepA((state.name + "_" + std::to_string(++state.number)).c_str());
    std::error_code error;
    u64 bytes = 0;
    u64 packed_bytes = 0;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator{state.folder, error}) {
        if (entry.path().extension() == ".pgc") {
            files.push_back(entry.path());
        }
    }
    for (const auto& path : files) {
        if (Pack(path, state.file, bytes, packed_bytes)) {
            std::filesystem::remove(path, error);
        }
    }
    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
    WriteDiag("measuring: " + state.name + " " + std::to_string(state.number) + ", " +
              std::to_string(files.size()) + " files, " + std::to_string(bytes) +
              " bytes of counts, " + std::to_string(packed_bytes) + " packed, in " +
              std::to_string(static_cast<int>(took.count())) + " ms");
}

void Run() {
    State& state = Get();
    std::unique_lock lock{state.mutex};
    while (!state.wake.wait_for(lock, EVERY, [&state] { return state.over; })) {
        Write(state);
    }
}

} // namespace

void Prepare() {
    State& state = Get();
    wchar_t folder[MAX_PATH + 1]{};
    GetEnvironmentVariableW(L"VCPROFILE_PATH", folder, MAX_PATH); // profile_early.cpp
    state.folder = folder;
    // Beside jadyx_log.txt and jadyx_diag.txt.
    state.file = LogFolder() / "jadyx_medicion.bin";
    WriteDiag("measuring: this build counts what runs, slower, to " + state.file.string());
}

void Begin(const std::string& name) {
    End();
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    // What the library and the start of the game took is kept apart.
    state.name = "start";
    Write(state);
    state.name = name;
    state.over = false;
    state.thread = std::thread{Run};
}

void End() {
    State& state = Get();
    if (!state.thread.joinable()) {
        return;
    }
    {
        std::scoped_lock lock{state.mutex};
        state.over = true;
    }
    state.wake.notify_one();
    state.thread.join();
    std::scoped_lock lock{state.mutex};
    Write(state);
}

} // namespace Jadyx::ProfileSweep

#endif
