// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/stall_watch.h"
#include "common/windows/sampling_profiler.h"
#include "jadyx/app/boot_crash.h"
#include "jadyx/app/boot_diag.h"
#include "jadyx/app/freeze_watch.h"

namespace Jadyx {
namespace {

/// Seconds without a frame at which a freeze is reported; stacks at the first and third.
constexpr std::array<u64, 7> REPORT_AT_S{FreezeWatch::FIRST_REPORT_S, 15, 30, 60, 120, 240, 480};
constexpr u32 STACK_REPORTS[] = {0, 2};
/// A check this late means the process was suspended (the console's dashboard): not a freeze.
constexpr u64 SUSPENDED_GAP_MS = 3000;

} // namespace

void WriteThreadStacks() {
    using Common::SamplingProfiler::CaptureStacks;
    for (const auto& stack : CaptureStacks()) {
        std::vector<void*> frames(stack.frames.size());
        std::ranges::transform(stack.frames, frames.begin(),
                               [](u64 pc) { return reinterpret_cast<void*>(pc); });
        const std::string prefix = fmt::format("freeze stack {} ({}):", stack.name, stack.id);
        std::string line = FormatFrames(prefix.c_str(), frames.data(),
                                        static_cast<unsigned short>(frames.size()));
        if (!line.empty() && line.back() == '\n') {
            line.pop_back();
        }
        WriteDiag(line);
    }
}

FreezeWatch::FreezeWatch(GuestProbe guest_probe_, u32 probe_every_s_)
    : guest_probe{std::move(guest_probe_)}, probe_every_s{probe_every_s_},
      created_ns{Common::SamplingProfiler::SteadyNs()} {}

FreezeWatch::~FreezeWatch() {
    if (!probe_thread.joinable()) {
        return;
    }
    // A probe stuck on a lock the frozen guest holds must not keep the session from closing; one
    // under way in a healthy game ends well within this wait.
    for (int waited_ms = 0; waited_ms < 1000 && !probe_done->load(); waited_ms += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (probe_done->load()) {
        probe_thread.join();
    } else {
        probe_thread.detach();
    }
}

void FreezeWatch::StartGuestProbe(std::string title, int rounds) {
    if (!guest_probe) {
        return;
    }
    if (probe_thread.joinable()) {
        if (!probe_done->load()) {
            WriteDiag(title + ": the previous guest probe has not finished, skipped");
            return;
        }
        probe_thread.join();
    }
    probe_done = std::make_shared<std::atomic<bool>>(false);
    probe_thread = std::thread([probe = guest_probe, done = probe_done, title = std::move(title),
                                rounds] {
        const std::string report = probe(rounds);
        WriteDiag(title + ":\n" + report);
        done->store(true);
    });
}

void FreezeWatch::Tick(bool paused) {
    const u64 now_ms = Common::StallWatch::NowMs();
    if (now_ms < next_check_ms) {
        return;
    }
    next_check_ms = now_ms + 1000;
    Check(now_ms, paused);
}

void FreezeWatch::Check(u64 now_ms, bool paused) {
    namespace Profiler = Common::SamplingProfiler;
    const u64 now_ns = Profiler::SteadyNs();
    const bool suspended = last_check_ms != 0 && now_ms - last_check_ms > SUSPENDED_GAP_MS;
    last_check_ms = now_ms;
    if (paused || suspended) {
        expect_since_ns = now_ns;
    }

    if (const u64 oldest = Common::StallWatch::OldestStartMs();
        oldest != 0 && oldest != long_work_reported_ms && now_ms - oldest >= LONG_WORK_S * 1000) {
        long_work_reported_ms = oldest;
        WriteDiag("long work: " + Common::StallWatch::Describe(LONG_WORK_S * 1000));
    }

    const u64 last_frame_ns = Profiler::LastFrameNs();
    if (last_frame_ns < created_ns) {
        return; // still loading: this game's first frame has not come
    }
    if (reports != 0 && last_frame_ns > freeze_since_ns) {
        WriteDiag(fmt::format("freeze over: the game drew again after {:.1f} s without frames",
                              static_cast<double>(last_frame_ns - freeze_since_ns) / 1e9));
        reports = 0;
    }
    const u64 since_ns = std::max(last_frame_ns, expect_since_ns);
    if (paused || now_ns <= since_ns) {
        return;
    }
    if (probe_every_s != 0 && reports == 0 && now_ms >= next_probe_ms) {
        next_probe_ms = now_ms + u64{probe_every_s} * 1000;
        StartGuestProbe("guest threads", 1);
    }
    const u64 stalled_s = (now_ns - since_ns) / 1'000'000'000ULL;
    if (reports >= REPORT_AT_S.size() || stalled_s < REPORT_AT_S[reports]) {
        return;
    }
    if (reports == 0) {
        freeze_since_ns = since_ns;
    }
    const std::string work = Common::StallWatch::Describe(1000);
    WriteDiag(fmt::format("freeze: no game frame for {} s | busy: {} | {}", stalled_s,
                          work.empty() ? "nothing tracked" : work, MemoryReport()));
    if (std::ranges::find(STACK_REPORTS, reports) != std::end(STACK_REPORTS)) {
        WriteThreadStacks();
        StartGuestProbe(fmt::format("freeze guest probe at {} s", stalled_s), 3);
    }
    ++reports;
}

} // namespace Jadyx
