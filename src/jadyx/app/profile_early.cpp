// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Only in the measuring build (profile_sweep.h), and compiled without /GL so that nothing in here is
// counted: the profile runtime reads the folder for its files once, as it loads, which the first
// counted function makes it do, long before main. Its choice without this is the app's own folder,
// where an app cannot write.

#include <cstdlib>
#include <cwchar>

#include <windows.h>

namespace {

void NTAPI SetProfileFolder(PVOID, DWORD reason, PVOID) {
    if (reason != DLL_PROCESS_ATTACH) {
        return;
    }
    wchar_t folder[MAX_PATH + 1]{};
    if (GetTempPathW(MAX_PATH, folder) == 0) {
        return;
    }
    const std::size_t length = std::wcslen(folder);
    if (length > 3 && folder[length - 1] == L'\\') {
        folder[length - 1] = L'\0';
    }
    SetEnvironmentVariableW(L"VCPROFILE_PATH", folder);
    _wputenv_s(L"VCPROFILE_PATH", folder);
}

} // namespace

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:jadyx_profile_early")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK jadyx_profile_early = SetProfileFolder;
#pragma const_seg()
