#include <Windows.h>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace logs
{
namespace
{
    const char* kFiles[] = { "trainer.log", "scans.log", "autofind_cueball.log", "autofind_aim.log", "autofind_balls.log",
                              "autofind_camera.log" };
    SRWLOCK g_lock = SRWLOCK_INIT;
    bool    g_started[static_cast<int>(Channel::Count)] = {};
}

std::string Folder()
{
    static std::string folder = [] {
        char path[MAX_PATH] = "";
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&Folder), &self);
        GetModuleFileNameA(self, path, MAX_PATH);
        std::string dir(path);
        dir = dir.substr(0, dir.find_last_of('\\') + 1) + "logs\\";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir;
    }();
    return folder;
}

std::string Path(const char* fileName) { return Folder() + fileName; }

void WriteV(Channel ch, const char* fmt, va_list args)
{
    const int index = static_cast<int>(ch);
    if (index < 0 || index >= static_cast<int>(Channel::Count)) return;
    const std::string path = Path(kFiles[index]);

    AcquireSRWLockExclusive(&g_lock);
    FILE* f = nullptr;
    if (!fopen_s(&f, path.c_str(), "a") && f)
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        if (!g_started[index])
        {
            char exe[MAX_PATH] = "";
            GetModuleFileNameA(nullptr, exe, MAX_PATH);
            fprintf(f, "\n===== session %04d-%02d-%02d %02d:%02d:%02d  pid %lu  %s =====\n", t.wYear, t.wMonth, t.wDay,
                    t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId(), exe);
            g_started[index] = true;
        }
        fprintf(f, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        vfprintf(f, fmt, args);
        fputc('\n', f);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void Write(Channel ch, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    WriteV(ch, fmt, args);
    va_end(args);
}
}  // namespace logs

void Log(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logs::WriteV(logs::Channel::Main, fmt, args);
    va_end(args);
}
