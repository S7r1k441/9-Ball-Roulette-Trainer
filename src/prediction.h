#pragma once
#include <cmath>

// Shot prediction from the Auto-Find values: cue path, ghost ball, object ball path, cue deflection,
// with cushion bounces, drawn on a top-down minimap.
namespace predict
{
    void Tick();            // every frame: F9 toggle, learns table bounds and ball radius
    void DrawTab();         // settings + big minimap (menu tab)
    void DrawOverlay();     // small minimap while the menu is hidden
    bool OverlayVisible();
    void DrawWorld();       // lines and rings on the real table (needs the camera); call every frame
    bool WorldVisible();
    bool AtRest();          // no ball has moved for a moment
    void LogCurrent();      // writes the current prediction to trainer.log (done when an F8 recording starts)

    // Settings and table measurements kept in the profile between sessions.
    struct Persist
    {
        bool  aimFromCamera = false, autoAimMap = true, reverseAim = false;
        int   aimMap = 0;
        float cushion[4] = { NAN, NAN, NAN, NAN };  // min x, max x, min z, max z (ball-centre lines)
        float restitution = NAN;
        bool  swapAxes = false, flipH = false, flipV = false;
        float pocket[6][2] = { { NAN, NAN }, { NAN, NAN }, { NAN, NAN }, { NAN, NAN }, { NAN, NAN }, { NAN, NAN } };
        // learned spin response (running sums): squirt n, sum s*s, sum s*e; follow n, sum v, sum v*v, sum c, sum v*c
        float spinFit[8] = {};
    };
    Persist GetPersist();
    void    SetPersist(const Persist& p);
}
