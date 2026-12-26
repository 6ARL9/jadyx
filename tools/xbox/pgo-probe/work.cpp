#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <pgobootrun.h>
__declspec(noinline) int Step(int x, int kind) {
    switch (kind) {
    case 0: return x * 3 + 1;
    case 1: return x ^ 0x55;
    case 7: std::printf("rare\n"); return 0;
    default: return x / 3;
    }
}
static int g_early = Step(3, 1); // counted before main
int wmain(int argc, wchar_t** argv) {
    const std::wstring to = argc > 1 ? argv[1] : L".";
    FILE* log{};
    _wfopen_s(&log, (to + L"\\log.txt").c_str(), L"w");
    if (!log) return 3;
    const auto say = [&](const char* text, int value) { std::fprintf(log, "%s %d\n", text, value); std::fflush(log); };
    say("main", g_early);
    wchar_t path[600]{};
    GetEnvironmentVariableW(L"VCPROFILE_PATH", path, 600);
    std::fprintf(log, "path %ls\n", path); std::fflush(log);
    int x = 1;
    for (int i = 0; i < 5000000; ++i) x = Step(x + i, i & 3);
    say("worked", x);
    std::thread other([&] { for (int i = 0; i < 20000000; ++i) x = Step(x + i, i & 1); });
    PgoAutoSweep("first");
    say("first", 1);
    other.join();
    PgoAutoSweep("second");
    say("second", 2);
    std::fclose(log);
    TerminateProcess(GetCurrentProcess(), 0);
}
