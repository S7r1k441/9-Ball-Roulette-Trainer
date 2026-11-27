#pragma once
#include <atomic>

namespace overlay
{
    inline std::atomic<bool> g_unloadRequested{ false };
    inline std::atomic<bool> g_menuOpen{ true };

    // Hooks opengl32!wglSwapBuffers (gdi32!SwapBuffers ends up there too) and draws ImGui.
    bool Install();
    void Uninstall();

    bool GameHasFocus();  // the game window is the foreground window
}
