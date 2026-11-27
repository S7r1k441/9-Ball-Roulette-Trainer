// OpenGL overlay: hooks wglSwapBuffers and draws ImGui with our own GL context on the
// game's window, so none of the game's GL state is touched.
#include <Windows.h>
#include <GL/gl.h>
#include <MinHook.h>

#include <imgui.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_win32.h>

#include "camera.h"
#include "gl_hook.h"
#include "log.h"
#include "menu.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace overlay
{
namespace
{
    using SwapBuffersFn = BOOL(WINAPI*)(HDC);

    SwapBuffersFn     oSwapBuffers = nullptr;
    void*             g_target = nullptr;
    HGLRC             g_ourContext = nullptr;
    HWND              g_hwnd = nullptr;
    WNDPROC           oWndProc = nullptr;
    bool              g_ready = false;
    bool              g_failed = false;
    std::atomic<bool> g_tornDown{ false };

    LRESULT CALLBACK hkWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_KEYDOWN && wp == VK_INSERT && !(lp & (1 << 30)))
        {
            g_menuOpen = !g_menuOpen;
            return 0;
        }

        if (g_menuOpen && g_ready)
        {
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
            const ImGuiIO& io = ImGui::GetIO();
            // Keep clicks/typing in the menu from also reaching the game.
            if (io.WantCaptureMouse && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) return 0;
            if (io.WantCaptureKeyboard && msg >= WM_KEYFIRST && msg <= WM_KEYLAST) return 0;
        }
        return CallWindowProcW(oWndProc, hwnd, msg, wp, lp);
    }

    void Subclass(HWND hwnd)
    {
        g_hwnd = hwnd;
        oWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkWndProc)));
    }

    void Unsubclass()
    {
        if (oWndProc && IsWindow(g_hwnd))
            SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(oWndProc));
        oWndProc = nullptr;
    }

    bool Init(HDC hdc, HWND hwnd)
    {
        Log("Game GL: %s | %s | %s", reinterpret_cast<const char*>(glGetString(GL_VERSION)),
            reinterpret_cast<const char*>(glGetString(GL_RENDERER)), reinterpret_cast<const char*>(glGetString(GL_VENDOR)));

        g_ourContext = wglCreateContext(hdc);
        if (!g_ourContext)
        {
            Log("Init: wglCreateContext failed (%lu)", GetLastError());
            return g_failed = true, false;
        }

        HGLRC gameContext = wglGetCurrentContext();
        HDC gameDc = wglGetCurrentDC();
        if (!wglMakeCurrent(hdc, g_ourContext))
        {
            Log("Init: wglMakeCurrent failed (%lu)", GetLastError());
            return g_failed = true, false;
        }
        Log("Overlay GL: %s", reinterpret_cast<const char*>(glGetString(GL_VERSION)));

        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        menu::ApplyStyle();
        ImGui_ImplWin32_Init(hwnd);
        const bool glOk = ImGui_ImplOpenGL3_Init("#version 130");

        wglMakeCurrent(gameDc, gameContext);
        if (!glOk)
        {
            Log("Init: ImGui_ImplOpenGL3_Init failed");
            return g_failed = true, false;
        }

        Subclass(hwnd);
        g_ready = true;
        Log("Init: overlay ready (hwnd %p)", hwnd);
        return true;
    }

    // Runs on the render thread so the GL objects are deleted with a valid DC.
    void Teardown(HDC hdc)
    {
        Unsubclass();
        if (g_ready)
        {
            HGLRC gameContext = wglGetCurrentContext();
            HDC gameDc = wglGetCurrentDC();
            if (wglMakeCurrent(hdc, g_ourContext))
            {
                ImGui_ImplOpenGL3_Shutdown();
                wglMakeCurrent(gameDc, gameContext);
            }
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            g_ready = false;
        }
        if (g_ourContext)
        {
            wglDeleteContext(g_ourContext);
            g_ourContext = nullptr;
        }
        g_tornDown = true;
    }

    void OnSwapBuffers(HDC hdc)
    {
        static bool logged = false;
        if (!logged) Log("First wglSwapBuffers call (hdc %p)", hdc), logged = true;

        if (g_unloadRequested)
        {
            if (!g_tornDown) Teardown(hdc);
            return;
        }
        if (g_failed)
            return;

        HWND hwnd = WindowFromDC(hdc);
        if (!hwnd)
            return;
        if (!g_ready && !Init(hdc, hwnd))
            return;
        if (hwnd != g_hwnd)  // the game recreated its window
        {
            Log("Window changed %p -> %p", g_hwnd, hwnd);
            Unsubclass();
            ImGui_ImplWin32_Shutdown();
            ImGui_ImplWin32_Init(hwnd);
            Subclass(hwnd);
        }

        menu::Tick();
        const bool hud = !g_menuOpen && menu::HudVisible();
        const bool capture = cam::FrameRequested();  // frame grabs also happen with nothing of ours on screen
        if (!g_menuOpen && !hud && !capture)
            return;

        HGLRC gameContext = wglGetCurrentContext();
        HDC gameDc = wglGetCurrentDC();
        if (!wglMakeCurrent(hdc, g_ourContext))
            return;

        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (capture)  // the game's finished frame, before anything of ours is drawn
            cam::CaptureFrame(rc.right - rc.left, rc.bottom - rc.top);
        if (!g_menuOpen && !hud)
        {
            wglMakeCurrent(gameDc, gameContext);
            return;
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        ImGui::GetIO().MouseDrawCursor = g_menuOpen;
        if (g_menuOpen)
            menu::Draw();
        else
            menu::DrawHud();
        ImGui::Render();

        glViewport(0, 0, rc.right - rc.left, rc.bottom - rc.top);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        wglMakeCurrent(gameDc, gameContext);
    }

    BOOL WINAPI hkSwapBuffers(HDC hdc)
    {
        OnSwapBuffers(hdc);
        return oSwapBuffers(hdc);
    }
}  // namespace

bool Install()
{
    if (!GetModuleHandleW(L"opengl32.dll"))
    {
        Log("Install: opengl32.dll is not loaded - is the game really OpenGL?");
        return false;
    }
    const MH_STATUS st = MH_CreateHookApiEx(L"opengl32", "wglSwapBuffers", &hkSwapBuffers,
                                            reinterpret_cast<void**>(&oSwapBuffers), &g_target);
    if (st != MH_OK || MH_EnableHook(g_target) != MH_OK)
    {
        Log("Install: hooking wglSwapBuffers failed: %s", MH_StatusToString(st));
        return false;
    }
    Log("Install: wglSwapBuffers hooked at %p", g_target);
    return true;
}

void Uninstall()
{
    // Let the render thread delete our GL objects; give up after a second (e.g. game minimized).
    for (int i = 0; i < 100 && !g_tornDown && g_ready; ++i)
        Sleep(10);

    if (g_target) MH_DisableHook(g_target);
    Sleep(100);  // let a SwapBuffers that was already inside our hook finish

    if (!g_tornDown)
    {
        Unsubclass();
        if (g_ready)
        {
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();  // GL objects die with the context below
            g_ready = false;
        }
        if (g_ourContext) wglDeleteContext(g_ourContext);
    }
    Log("Unloaded");
}

bool GameHasFocus()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
}  // namespace overlay
