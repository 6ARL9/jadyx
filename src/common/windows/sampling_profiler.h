// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

/// Statistical CPU profiler that runs inside the process, for where no external one can attach
/// (the Xbox in Developer Mode: no xperf, no PIX for UWP).
///
/// A thread of its own suspends every named thread (Common::SetCurrentThreadName registers them)
/// at a fixed rate, reads its registers and copies its stack, and resumes it. Nothing allocates or
/// locks while a thread is suspended, since it may hold the heap lock or any other: the stack is
/// unwound afterwards, on the copy (RtlVirtualUnwind, with the pointers into the stack moved to
/// the copy). JIT code is unwound through the function table Dynarmic registers.
///
/// Each window it appends to a text file: the CPU time of every thread, and every distinct stack
/// with how often it was seen, running or waiting. Addresses are module+RVA, so the PC resolves
/// them with the build's PDB (tools/xbox/profile-report.py).
namespace Common::SamplingProfiler {

/// Adds the calling thread to the threads that are sampled. Cheap; safe before Start.
void RegisterCurrentThread(std::string_view name);

struct Options {
    /// Samples per second of each running thread. Each sample pauses its thread for some 20-30 us,
    /// so 250 Hz costs a running thread under 1%; blocked threads are sampled 32 times less.
    u32 hz{250};
    /// Seconds per report window.
    u32 window_seconds{20};
    /// How late a frame has to be, in ms, for every thread to be sampled whether it runs or not.
    u32 stall_ms{120};
    /// While a frame is that late, every thread is sampled once in this many ticks.
    u32 stall_stride{8};
    /// Only threads whose name starts with one of these (comma separated); empty: all.
    std::string threads;
    /// Sample only while a frame is late: nothing at all in between.
    bool stall_only{};
    /// No profile: while a frame is late, only suspend and resume the chosen threads, as a
    /// stall-only profile does (core nudge, boot.cfg core_nudge=1). In 0.4.4.16 the long "game
    /// CPU work" hitches of Metroid Prime Remastered (40-110 ms, 30-50 a session in every
    /// version before) all but went away with such a profile on the emulated cores; the
    /// likeliest reason is that a resumed thread is placed again by the scheduler, away from a
    /// busy SMT sibling it was stuck next to. Writes no file; logs its counts every window.
    bool nudge_only{};
    /// The lateness counts from the frame rate the game asks for (its swap interval, NoteSwapInterval)
    /// instead of 60 fps: stall_ms is how late a frame is at 60 fps, and a game at 30 fps is late
    /// past stall_ms + 16.7 ms. Without it, every frame of a 30 fps game passes 22 ms and the cores
    /// are nudged all the time. Not the measured frame rate: a 60 fps game running at 45 fps is
    /// still late past stall_ms (0.4.4.42 measured it, and Bayonetta 2's slow parts lost the
    /// nudges and some 10 fps).
    bool follow_frame_rate{};
    /// Not a whole session: this many bursts of a second, one every 45 s at most, each begun only
    /// while a frame costs at least burst_load (NoteFrameLoad). Between them the threads are left
    /// alone and the sampler sleeps. The stacks go to the log, leaf first, with the addresses of
    /// the executable as RVAs and other modules by name; no file is written.
    u32 bursts{};
    u32 burst_load{};
    /// Each burst also says what the guest code it saw is (NoteJitBlock).
    bool burst_guest{};
    /// Between bursts, the emulated cores are nudged as with nudge_only (stall_ms and
    /// follow_frame_rate), every 2 ms: what the bursts see is a session like any other.
    bool nudge_between{};
    /// File the windows are appended to; truncated by Start.
    std::filesystem::path output;
};

/// Starts sampling. No-op when already running.
void Start(const Options& options);

/// Stops sampling and writes the window in progress.
void Stop();

[[nodiscard]] bool Running();

/// A frame was finished. While the next one is more than Options::stall_ms late, every thread is
/// sampled, with state S if it ran since the previous tick and B if it did not (blocked, or ready
/// without a processor: the "threadstate" lines tell which), and the system's view of each
/// thread's state is counted. Cheap; safe before Start.
void NoteFrame();

/// What the last frame cost, in any unit the owner of Options::burst_load uses (draws).
void NoteFrameLoad(u32 load);

/// The game's swap interval (vblanks per frame it asks for: 1 for 60 fps, 2 for 30 fps), for
/// Options::follow_frame_rate.
void NoteSwapInterval(u32 swap_interval);

/// Steady-clock time of the last NoteFrame, in ns; 0 before the first frame.
[[nodiscard]] u64 LastFrameNs();
/// The steady clock LastFrameNs uses, in ns.
[[nodiscard]] u64 SteadyNs();

struct ThreadStack {
    std::string name;
    u32 id;
    std::vector<u64> frames; ///< Return addresses, innermost first.
};

/// The stack of every named thread but the caller's, each paused for some 20-30 us while its
/// registers and stack are copied. Works without Start. For rare reports (a freeze), not sampling.
[[nodiscard]] std::vector<ThreadStack> CaptureStacks();

/// A JIT block was compiled: the host code at `host` runs the guest code [guest_pc, guest_end).
/// With blocks known, each window also says which guest code the samples in JIT code ran ("guest"
/// lines) and holds the bytes of the hottest blocks ("guestcode"). Any thread.
void NoteJitBlock(const void* host, size_t host_size, u64 guest_pc, u64 guest_end);

/// A JIT's shared memory access thunks are here. A sample in them goes to the block that called
/// them ("guestthunk" lines), through the return address on top of the stack. Any thread.
void NoteJitThunks(const void* host, size_t host_size);

/// Forgets the blocks and thunks, before a new session compiles its own.
void ClearJitBlocks();

/// Reads guest memory for the "guestcode" lines, on the sampler's thread. `code_base` is where the
/// game's code region starts. Clear it (empty reader) after Stop and before the guest goes away.
using GuestCodeReader = std::function<bool(u64 address, void* out, size_t size)>;
void SetGuestCodeReader(GuestCodeReader reader, u64 code_base);

} // namespace Common::SamplingProfiler
