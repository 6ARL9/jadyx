// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/lazy_pages.h"

namespace Common {

LazyPages::~LazyPages() {
    Release();
}

void LazyPages::Release() {
    if (base != nullptr) {
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, reserved);
#endif
    }
    base = nullptr;
    reserved = 0;
    committed_chunks = 0;
    committed.clear();
}

bool LazyPages::Reserve(std::size_t wanted) {
    Release();
    if (wanted == 0) {
        return false;
    }
    const std::size_t chunks = (wanted + CHUNK - 1) / CHUNK;
    const std::size_t bytes = chunks * CHUNK;
#ifdef _WIN32
    void* const memory = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE);
    if (memory == nullptr) {
        return false;
    }
#else
    void* const memory = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        return false;
    }
#endif
    base = static_cast<u8*>(memory);
    reserved = bytes;
    committed.assign(chunks, false);
    return true;
}

bool LazyPages::Commit(std::size_t offset, std::size_t length) {
    if (length == 0) {
        return true;
    }
    if (offset >= reserved || length > reserved - offset) {
        return false;
    }
    const std::size_t last = (offset + length - 1) / CHUNK;
    for (std::size_t chunk = offset / CHUNK; chunk <= last; ++chunk) {
        if (committed[chunk]) {
            continue;
        }
        u8* const at = base + chunk * CHUNK;
#ifdef _WIN32
        if (VirtualAlloc(at, CHUNK, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
            return false;
        }
#else
        if (mprotect(at, CHUNK, PROT_READ | PROT_WRITE) != 0) {
            return false;
        }
#endif
        committed[chunk] = true;
        ++committed_chunks;
    }
    return true;
}

} // namespace Common
