// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Which small render targets the guest reads back every frame (video_core/texture_cache/
// recurrent_reads.h), against the ones it draws once, reads once and keeps.
#include "video_core/texture_cache/recurrent_reads.h"

#include <cstdio>
#include <cstdlib>

using VideoCommon::RecurrentReads;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("FAILED line %d: %s\n", __LINE__, #condition);                             \
            return EXIT_FAILURE;                                                                   \
        }                                                                                          \
    } while (false)

int main() {
    {
        // The water: twelve reads, one every two frames, then nothing for minutes, then again.
        RecurrentReads reads;
        u64 frame = 1000;
        for (int burst = 0; burst < 20; ++burst) {
            for (int i = 0; i < 12; ++i, frame += 2) {
                CHECK(!reads.Note(0xa7cd2e00, frame));
            }
            frame += 9000;
        }
    }
    {
        // An exposure read every frame, several times in some: waited for at first, then not.
        RecurrentReads reads;
        u32 waited = 0;
        for (u64 frame = 1; frame <= 1000; ++frame) {
            const bool first = reads.Note(0x9bf9cf00, frame);
            waited += first ? 0 : 1;
            CHECK(reads.Note(0x9bf9cf00, frame) == first);
        }
        CHECK(waited == RecurrentReads::STEADY - 1);
        // The game stops reading it for a while: exact again until it settles.
        CHECK(!reads.Note(0x9bf9cf00, 1000 + RecurrentReads::MAX_GAP + 1));
        CHECK(!reads.Note(0x9bf9cf00, 1000 + RecurrentReads::MAX_GAP + 2));
    }
    {
        // More targets than there is room for: the ones read least recently go.
        RecurrentReads reads;
        for (u64 frame = 1; frame <= 60; ++frame) {
            reads.Note(0x1000, frame);
            reads.Note(0x100000 + frame * 0x100, frame);
        }
        CHECK(reads.Note(0x1000, 61));
    }
    std::printf("recurrent-reads: ok\n");
    return EXIT_SUCCESS;
}
