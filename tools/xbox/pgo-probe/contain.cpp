// Runs a program inside an app container, as a UWP app runs, giving it the container's folder.
#include <windows.h>
#include <userenv.h>
#include <cstdio>
#include <string>
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
int wmain(int, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    PSID sid{};
    const std::wstring name = std::wstring(L"pgo.probe.") + argv[2];
    HRESULT hr = CreateAppContainerProfile(name.c_str(), L"pgo probe", L"pgo probe", nullptr, 0, &sid);
    std::printf("profile %08lx\n", hr);
    if (FAILED(hr)) { std::printf("profile %08lx\n", hr); return 1; }
    LPWSTR text{};
    using Convert = BOOL(WINAPI*)(PSID, LPWSTR*);
    const auto convert = reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"advapi32.dll"), "ConvertSidToStringSidW"));
    convert(sid, &text);
    PWSTR folder{};
    hr = GetAppContainerFolderPath(text, &folder);
    if (FAILED(hr)) { std::printf("folder %08lx\n", hr); return 1; }
    std::wprintf(L"container folder: %s\n", folder);
    SECURITY_CAPABILITIES caps{sid, nullptr, 0, 0};
    SIZE_T size{};
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    const auto list = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps, sizeof(caps), nullptr, nullptr);
    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof(start);
    start.lpAttributeList = list;
    PROCESS_INFORMATION process{};
    std::wstring line = std::wstring(L"\"") + argv[1] + L"\" \"" + folder + L"\" set";
    if (!CreateProcessW(argv[1], line.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &start.StartupInfo, &process)) {
        std::printf("CreateProcess %lu\n", GetLastError());
        return 1;
    }
    if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, 0xDEAD);
    WaitForSingleObject(process.hProcess, 5000);
    DWORD code{};
    GetExitCodeProcess(process.hProcess, &code);
    std::printf("exit code %lx\n", code);
    std::wstring list_files = std::wstring(L"dir /s \"") + folder + L"\"";
    std::fflush(stdout);
    _wsystem(list_files.c_str());
    _wsystem((std::wstring(L"type \"") + folder + L"\\log.txt\" & del /q \"" + folder + L"\\log.txt\" \"" + folder + L"\\Temp\\*.pgc\"").c_str());
    return 0;
}
