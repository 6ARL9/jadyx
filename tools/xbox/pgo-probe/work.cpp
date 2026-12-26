#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <pgobootrun.h>
__declspec(noinline) int Step(int x, int kind) {
    switch (kind) {
    case 0: return x * 3 + 1;
    case 1: return x ^ 0x55;
    case 7: std::printf("rare\n"); return 0;
    default: return x / 3;
    }
}
int wmain(int argc, wchar_t** argv) {
    const std::wstring to = argc > 1 ? argv[1] : L".";
    FILE* log{};
    _wfopen_s(&log, (to + L"\\log.txt").c_str(), L"w");
    if (!log) return 3;
    if (argc > 2) {
        SetEnvironmentVariableW(L"VCPROFILE_PATH", to.c_str());
        _wputenv_s(L"VCPROFILE_PATH", to.c_str());
    }
    int x = 1;
    for (int i = 0; i < 50000000; ++i) x = Step(x + i, i & 3);
    PgoAutoSweep("first");
    for (int i = 0; i < 50000000; ++i) x = Step(x + i, i & 1);
    PgoAutoSweep("second");
    std::fprintf(log, "done %d\n", x);
    std::fclose(log);
    // The app never returns from main: it is terminated.
    TerminateProcess(GetCurrentProcess(), 0);
}
