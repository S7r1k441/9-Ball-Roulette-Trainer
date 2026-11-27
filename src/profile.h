#pragma once

// Remembers what was found between sessions. Heap addresses change every launch, but engine objects
// start with a type pointer into the game's exe that doesn't, so the profile stores "objects of type
// T, value at offset D" for the balls, camera and aim, and re-finds them by scanning for T:
// at startup, whenever tracked objects disappear (e.g. a re-rack recreates the balls), and every 20 s.
// The cue ball is told apart from the other balls by fields where only it differs.
namespace profile
{
    void        Tick();      // every frame (render thread): loads at startup, applies results, watchdog
    void        OnFound();   // a wizard finished: rebuild the anchors and save
    bool        Save();      // also stores the Prediction settings and table measurements
    void        Refind();    // re-find everything now
    void        Shutdown();  // saves and stops the worker
    const char* Status();
    bool        Busy();
}
