// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>

#include "jadyx/app/boot_diag.h"
#include "jadyx/app/freeze_watch.h"
#include "jadyx/app/hang_guard.h"

namespace Jadyx {

HangGuard::HangGuard(std::string what_, std::chrono::seconds limit) : what{std::move(what_)} {
    thread = std::thread([this, limit] {
        std::unique_lock lock{mutex};
        // Twice: a console that slept meanwhile wakes up with the first wait long past.
        const auto is_over = [this] { return over; };
        if (wake.wait_for(lock, limit, is_over) ||
            wake.wait_for(lock, std::chrono::seconds{3}, is_over)) {
            return;
        }
        WriteDiag("hang: " + what + " has not finished after " + std::to_string(limit.count()) +
                  " s, the app starts again");
        WriteThreadStacks();
        RestartApp();
    });
}

HangGuard::~HangGuard() {
    {
        std::scoped_lock lock{mutex};
        over = true;
    }
    wake.notify_one();
    thread.join();
}

} // namespace Jadyx
