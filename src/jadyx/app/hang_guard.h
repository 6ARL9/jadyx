// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace Jadyx {

/// The way out of a game that hangs. Opening the menu or closing a game waits for the emulated
/// cores and for the thread that draws; with one of those stuck, that wait never ended and only
/// the console could close the app. While a guard lives, a thread of its own counts: past `limit`
/// it writes every thread's stack to the diag and starts the app again, at its library.
class HangGuard {
public:
    HangGuard(std::string what, std::chrono::seconds limit);
    ~HangGuard();

    HangGuard(const HangGuard&) = delete;
    HangGuard& operator=(const HangGuard&) = delete;

private:
    std::string what;
    std::mutex mutex;
    std::condition_variable wake;
    bool over{};
    std::thread thread;
};

} // namespace Jadyx
