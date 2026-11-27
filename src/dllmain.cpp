// Entry point: install hooks on a worker thread, wait for the unload key, then tear down.
#include <Windows.h>
#include <MinHook.h>

#include "camera.h"
#include "gl_hook.h"
#include "log.h"
#include "menu.h"
#include "profile.h"
#include "scanner.h"
#include "speedhack.h"

static HMODULE g_module = nullptr;

static DWORD WINAPI MainThread(LPVOID)
{
    Log("Loaded. Logs folder: %s", logs::Folder().c_str());
    if (MH_Initialize() != MH_OK)
    {
        MessageBoxA(nullptr, "MinHook failed to initialize", "Pool Trainer", MB_ICONERROR);
        FreeLibraryAndExitThread(g_module, 0);
    }

    speedhack::Install();

    if (!overlay::Install())
    {
        MessageBoxA(nullptr, "Could not hook OpenGL (wglSwapBuffers).\nSee logs\\trainer.log.", "Pool Trainer", MB_ICONERROR);
        speedhack::Uninstall();
        MH_Uninitialize();
        FreeLibraryAndExitThread(g_module, 0);
    }

    // End unloads the DLL (also available as a button in the menu).
    while (!overlay::g_unloadRequested)
    {
        if (GetAsyncKeyState(VK_END) & 1)
            overlay::g_unloadRequested = true;
        Sleep(50);
    }

    scan::Shutdown();
    cam::Shutdown();
    profile::Shutdown();
    overlay::Uninstall();
    menu::Shutdown();
    speedhack::Uninstall();
    MH_Uninitialize();
    Sleep(200);  // let any in-flight hooked calls return before the code is unmapped
    FreeLibraryAndExitThread(g_module, 0);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = module;
        DisableThreadLibraryCalls(module);
        if (HANDLE t = CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr))
            CloseHandle(t);
    }
    return TRUE;
}
