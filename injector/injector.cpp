// Usage: injector.exe <process name or PID> [path\to\pool_trainer.dll]
// Default DLL is pool_trainer.dll next to this exe. Waits for the process if it isn't running yet.
#include <Windows.h>
#include <TlHelp32.h>
#include <cstdio>
#include <cwchar>
#include <string>

static DWORD FindProcess(const wchar_t* name)
{
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{ sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    {
        if (_wcsicmp(pe.szExeFile, name) == 0)
        {
            pid = pe.th32ProcessID;
            break;
        }
    }
    CloseHandle(snap);
    return pid;
}

static bool Inject(DWORD pid, const std::wstring& dll)
{
    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                              PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!proc)
    {
        wprintf(L"OpenProcess failed (%lu). Try running as administrator.\n", GetLastError());
        return false;
    }

    const size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = remote && WriteProcessMemory(proc, remote, dll.c_str(), bytes, nullptr);

    if (ok)
    {
        // kernel32 is mapped at the same address in every process this boot.
        auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE thread = CreateRemoteThread(proc, nullptr, 0, loadLibrary, remote, 0, nullptr);
        ok = thread != nullptr;
        if (thread)
        {
            WaitForSingleObject(thread, 10000);
            DWORD exitCode = 0;
            GetExitCodeThread(thread, &exitCode);
            ok = exitCode != 0;  // truncated HMODULE, but zero still means LoadLibrary failed
            CloseHandle(thread);
        }
    }

    if (remote) VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    CloseHandle(proc);
    return ok;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        wprintf(L"usage: injector.exe <Game.exe | PID> [pool_trainer.dll]\n");
        return 1;
    }

    std::wstring dll;
    if (argc >= 3)
    {
        dll = argv[2];
    }
    else
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        dll = self;
        dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"pool_trainer.dll";
    }

    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(dll.c_str(), MAX_PATH, full, nullptr) || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES)
    {
        wprintf(L"DLL not found: %s\n", dll.c_str());
        return 1;
    }

    wchar_t* end = nullptr;
    DWORD pid = wcstoul(argv[1], &end, 10);
    if (*end != L'\0')
    {
        wprintf(L"Waiting for %s...\n", argv[1]);
        while (!(pid = FindProcess(argv[1])))
            Sleep(500);
        Sleep(3000);  // give the game time to create its D3D12 device
    }

    wprintf(L"Injecting %s into PID %lu\n", full, pid);
    if (!Inject(pid, full))
    {
        wprintf(L"Injection failed.\n");
        return 1;
    }
    wprintf(L"Done. Press Insert in game to toggle the menu.\n");
    return 0;
}
