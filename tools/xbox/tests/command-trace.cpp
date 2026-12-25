// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// g++ -std=c++20 -Isrc tools/xbox/tests/command-trace.cpp

#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "video_core/command_trace.h"

using namespace Tegra::CommandTrace;

namespace {
void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::exit(1);
    }
}

constexpr u32 Header(u32 mode, u32 count, u32 subchannel, u32 method) {
    return mode << 29 | count << 16 | subchannel << 13 | method;
}
} // namespace

int main() {
    // The word that Tears of the Kingdom stopped on: a constant buffer bind, one inline command.
    constexpr u32 bind = 0x80710904;
    Check(Arguments(bind) == 0, "an inline command takes no words");
    Check(Arguments(Header(1, 3, 0, 0x600)) == 3 && Arguments(Header(5, 8, 0, 0x8e3)) == 8 &&
              Arguments(Header(3, 40, 1, 0x6d)) == 40,
          "the others take theirs");
    Check(Arguments(0) == 0 && Arguments(Header(6, 5, 0, 0)) == 0, "padding and unknown modes");

    std::vector<u32> words{7, 7, // the tail of the command before
                           Header(1, 2, 0, 0x100), 1, 2, bind, 0, 0, Header(3, 1, 1, 0x80), 9,
                           bind};
    std::array<u32, 8> out{};
    Check(Headers(words, 2, words.size(), out) == 4 && out[0] == 2 && out[1] == 5 && out[2] == 8 &&
              out[3] == 10,
          "every header, no argument, no padding");
    Check(Headers(words, 2, 8, out) == 2 && out[1] == 5, "only what was read before the stop");
    std::array<u32, 2> last{};
    Check(Headers(words, 2, words.size(), last) == 2 && last[0] == 8 && last[1] == 10,
          "the last ones, in order");
    // Off by one word: an address read as a command takes the next bind as its argument.
    std::vector<u32> broken{Header(1, 1, 0, 0x100), 5, 0x2a40ec00, bind};
    Check(Headers(broken, 0, 3, out) == 2 && out[1] == 2, "the word that was no command is the last");
    Check(Headers(words, 50, words.size(), out) == 0, "a segment that is all arguments");
    Check(Headers({}, 0, 4, out) == 0 && Headers(words, 0, 4, {}) == 0, "nothing to walk");

    Recent recent;
    Check(recent.Back(0).words == 0, "nothing noted");
    for (u32 i = 1; i <= 9; ++i) {
        recent.Note({.address = i, .words = i});
    }
    Check(recent.Back(0).address == 9 && recent.Back(5).address == 4 && recent.Back(6).words == 0,
          "the last six");
    std::puts("command-trace: ok");
}
