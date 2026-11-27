#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Finds the game's camera (view-projection) in memory by testing every matrix-shaped block
// against the known ball positions, then projects world points to window pixels.
namespace cam
{
    struct Candidate
    {
        bool      split = false;      // projection * view stored separately (else one combined matrix)
        uintptr_t a = 0;              // combined matrix, or the projection
        bool      ta = false;         // a is stored transposed (row-major)
        uintptr_t b = 0;              // split: the view (or camera world) matrix
        bool      tb = false;
        bool      invertB = false;    // b is the camera's world transform, so invert it
        int       inside = 0;         // balls that project inside the screen
        bool      cueVisible = false; // the cue ball projects inside the screen (required)
        float     spread = 0;         // pixel spread of the projected balls
        bool      moved = false;      // matrices changed between search and re-check (camera moved)
        float     contrast = 0;       // avg colour difference ball centre vs. felt around it, in the captured frame
        int       sampled = 0;        // balls the contrast was measured on
        int       liveChanges = 0;    // frames its value changed during the liveness check
        float     snapshot[32] = {};
    };

    // Starts the search on a worker thread. screenW/H = game window client size.
    bool StartSearch(float screenW, float screenH);
    bool Busy();
    float Progress();
    // Frame capture: request a slot (0 = before the search, 1 = after the camera moved); the overlay
    // grabs the next frame with its own GL context current, before drawing anything. Recheck() scores
    // every candidate against both frames, so a decoy has to land on the balls twice.
    void RequestFrame(int slot);
    bool FrameRequested();
    bool FrameReady(int slot);
    void CaptureFrame(int width, int height);

    // Every camera verified so far, one per game view (aiming view, top-down view...). Tick() checks
    // the current camera against the picture about once a second and switches to the family member
    // that matches when the player changes view.
    void                          AddToFamily(const std::vector<Candidate>& cams);
    const std::vector<Candidate>& Family();
    void                          Tick();
    bool WriteOverlayCheck();  // after RequestFrame(2) is ready: logs\overlay_check.bmp with ball markers

    bool Recheck();  // after the camera moved: re-score with the frame, prefer moved + high contrast

    // Liveness: copies of the camera can all match at one moment, but only the live one keeps
    // changing every frame while the camera turns. Start after Recheck(), turn, then stop.
    void StartLiveCheck();
    void TrackFrame();   // every frame
    bool StopLiveCheck();
    void Shutdown();

    // Profile support: the camera in use, and installing candidates rebuilt from a saved profile
    // (scored against the current balls; the best one with the cue ball on screen is used).
    const Candidate* CurrentCandidate();
    // Indices of candidates that currently give the same view as the one in use (copies of it).
    std::vector<size_t> Equivalents(size_t max);
    bool             Install(std::vector<Candidate> cands, float screenW, float screenH);
    // Like Install, but scores them against captured frame `slot` and only installs the best if its
    // balls land on balls (average contrast >= minContrast); otherwise the current camera is kept.
    bool             InstallChecked(std::vector<Candidate> cands, float screenW, float screenH, int slot, float minContrast);

    bool                          Found();
    const std::vector<Candidate>& Candidates();
    size_t                        Current();
    void                          Use(size_t index);
    std::string                   Describe(const Candidate& c);

    // Distance in front of the camera (clip w); false if behind it or no camera.
    bool Depth(float x, float y, float z, float& w);

    // Direction the camera looks in, in world space (unit). False if no camera.
    bool Forward(float& x, float& y, float& z);

    // World -> window pixels with the current camera. False if behind the camera / not found.
    bool Project(float x, float y, float z, float& sx, float& sy);
    void SetScreen(float w, float h);  // keep in sync with the window size
}
