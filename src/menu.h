#pragma once

namespace menu
{
    void ApplyStyle();
    void Draw();        // ImGui window, only called while the menu is open
    void DrawHud();     // small prompt bar while the menu is hidden
    bool HudVisible();  // auto-find running or recording
    void Tick();        // every frame, menu open or not (freezing, hotkeys, recording)
    void Shutdown();    // closes an open recording
}
