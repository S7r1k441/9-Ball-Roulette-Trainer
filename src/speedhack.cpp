#include <Windows.h>
#include <timeapi.h>
#include <MinHook.h>

#include "speedhack.h"

namespace speedhack
{
namespace
{
    using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
    using TickFn = DWORD(WINAPI*)();
    using Tick64Fn = ULONGLONG(WINAPI*)();

    QpcFn    oQpc = nullptr;
    TickFn   oGetTickCount = nullptr;
    Tick64Fn oGetTickCount64 = nullptr;
    TickFn   oTimeGetTime = nullptr;

    // fake = fakeBase + (real - realBase) * speed. Rebased on every speed change so time never jumps.
    struct Clock
    {
        long long realBase = 0;
        long long fakeBase = 0;
        long long Fake(long long real, double speed) const
        {
            return fakeBase + static_cast<long long>(static_cast<double>(real - realBase) * speed);
        }
    };

    SRWLOCK g_lock = SRWLOCK_INIT;
    double  g_speed = 1.0;
    Clock   g_qpc, g_tick, g_tick64, g_time;
    bool    g_installed = false;

    long long RealQpc()
    {
        LARGE_INTEGER li;
        oQpc(&li);
        return li.QuadPart;
    }

    template <typename F>
    long long Scaled(Clock& c, F real)
    {
        AcquireSRWLockShared(&g_lock);
        const long long v = c.Fake(real(), g_speed);
        ReleaseSRWLockShared(&g_lock);
        return v;
    }

    BOOL WINAPI hkQpc(LARGE_INTEGER* out)
    {
        if (!out) return oQpc(out);
        out->QuadPart = Scaled(g_qpc, RealQpc);
        return TRUE;
    }

    DWORD WINAPI hkGetTickCount() { return static_cast<DWORD>(Scaled(g_tick, [] { return static_cast<long long>(oGetTickCount()); })); }
    ULONGLONG WINAPI hkGetTickCount64() { return static_cast<ULONGLONG>(Scaled(g_tick64, [] { return static_cast<long long>(oGetTickCount64()); })); }
    DWORD WINAPI hkTimeGetTime() { return static_cast<DWORD>(Scaled(g_time, [] { return static_cast<long long>(oTimeGetTime()); })); }

    template <typename T>
    void Hook(LPCWSTR module, LPCSTR name, void* detour, T* original)
    {
        void* target = nullptr;
        if (MH_CreateHookApiEx(module, name, detour, reinterpret_cast<void**>(original), &target) == MH_OK)
            MH_EnableHook(target);
    }

    void Rebase(Clock& c, long long real) { c.fakeBase = c.Fake(real, g_speed); c.realBase = real; }
}  // namespace

void Install()
{
    // Seed bases before enabling so the first hooked call returns real time.
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    g_qpc = { li.QuadPart, li.QuadPart };
    g_tick = { GetTickCount(), GetTickCount() };
    g_tick64 = { static_cast<long long>(GetTickCount64()), static_cast<long long>(GetTickCount64()) };
    g_time = { timeGetTime(), timeGetTime() };

    Hook(L"kernel32", "QueryPerformanceCounter", &hkQpc, &oQpc);
    Hook(L"kernel32", "GetTickCount", &hkGetTickCount, &oGetTickCount);
    Hook(L"kernel32", "GetTickCount64", &hkGetTickCount64, &oGetTickCount64);
    Hook(L"winmm", "timeGetTime", &hkTimeGetTime, &oTimeGetTime);
    g_installed = true;
}

void Uninstall()
{
    // Hooks are removed by MH_Uninitialize. Any drift from real time snaps back at that point,
    // so set the speed to 1x for a while before unloading if the game minds time jumps.
    SetSpeed(1.0);
    g_installed = false;
}

void SetSpeed(double speed)
{
    if (!g_installed || !oQpc || !oGetTickCount || !oGetTickCount64 || !oTimeGetTime)
        return;
    AcquireSRWLockExclusive(&g_lock);
    Rebase(g_qpc, RealQpc());
    Rebase(g_tick, oGetTickCount());
    Rebase(g_tick64, static_cast<long long>(oGetTickCount64()));
    Rebase(g_time, oTimeGetTime());
    g_speed = speed;
    ReleaseSRWLockExclusive(&g_lock);
}

double GetSpeed() { return g_speed; }
}  // namespace speedhack
