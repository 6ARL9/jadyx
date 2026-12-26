// Compiled without /GL: not counted, so nothing of the profile runtime runs before it.
#include <windows.h>
#include <cstdlib>
#include <intrin.h>
static void NTAPI Early(PVOID, DWORD reason, PVOID) {
    if (reason != DLL_PROCESS_ATTACH) return;
    wchar_t folder[MAX_PATH + 1]{};
    if (GetTempPathW(MAX_PATH, folder) == 0) return;
    size_t length = wcslen(folder);
    if (length > 3 && folder[length - 1] == L'\\') folder[length - 1] = 0;
    SetEnvironmentVariableW(L"VCPROFILE_PATH", folder);
    _wputenv_s(L"VCPROFILE_PATH", folder);
}
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:early_callback")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK early_callback = Early;
#pragma const_seg()
