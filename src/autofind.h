#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Guided auto-find wizards. Each one drives the scanner through a fixed sequence of
// scans; the player does the in-game action the prompt asks for and presses F6.
namespace autofind
{
    enum class Kind
    {
        CuePlace,  // cue ball found by moving it during ball-in-hand placement (no shots)
        CueBall,   // cue ball found by shooting it into open space
        Aim,
        Balls,
        Camera,    // view-projection matrix, for drawing on the real table
    };

    enum class AimKind
    {
        None,
        Vec2,     // direction x at +0, y at +4
        VecXZ,    // direction x at +0, z at +8 (3D, y-up)
        Vec3,     // x, y, z at +0/+4/+8
        Radians,
        Degrees,
    };

    struct Candidate
    {
        uintptr_t   address = 0;
        int         second = 0;  // byte offset of the 2nd component (0 = single float)
        AimKind     aimKind = AimKind::None;
        int         score = 0;
        std::string note;
    };

    struct Found
    {
        uintptr_t cue = 0;        // address of the cue ball's first table coordinate
        int       cueSecond = 4;  // offset of the second table coordinate (4 = x/y, 8 = x/z with y-up)
        float     ballRadius = 0; // from the cue ball's bounding box, 0 = unknown

        uintptr_t aim = 0;
        AimKind   aimKind = AimKind::None;

        // Ball array, either structs at a fixed stride or a pointer array.
        int       ballCount = 0;
        int       cueIndex = 0;
        uintptr_t ballBase = 0;      // stride method: position of ball 0
        size_t    ballStride = 0;
        uintptr_t ballPtrArray = 0;  // pointer method: address of the pointer to ball 0
        ptrdiff_t ballPosOffset = 0; // pointer method: position offset inside each ball object

        // Object list (from a saved profile / type-pointer scan): takes priority over the above.
        std::vector<uintptr_t> ballObjects;
        ptrdiff_t              objPosOffset = 0;
    };

    // For the profile module: replace what was found (e.g. after re-finding objects by type pointer).
    Found&    MutableFound();
    uintptr_t BallPositionAddress(int index);

    void Start(Kind kind);
    void Cancel();
    void Next();  // same as pressing F6
    void Tick();  // once per frame from the render thread (handles F6/F7)

    bool        Active();
    const char* Title();
    const char* Prompt();      // what the player should do now ("" while scans run automatically)
    const char* Status();      // last outcome / error
    int         StepIndex();
    int         StepCount();
    bool        WaitingForPlayer();

    const Found&                  GetFound();
    const std::vector<Candidate>& CueCandidates();
    const std::vector<Candidate>& AimCandidates();
    void                          UseCue(const Candidate& c);
    void                          UseAim(const Candidate& c);

    // Balls that are really on the table: cue ball first, repeated references to the same ball
    // merged, and pocketed/parked balls (far from the rest) dropped. y is the height for y-up games.
    struct TableBall
    {
        float x = 0, z = 0, y = 0;
        bool  cue = false;
        int   index = -1;  // index in the game's ball array (-1 = cue ball read directly)
    };
    std::vector<TableBall> TableBalls();

    bool        ReadCue(float& a, float& b);
    bool        ReadAim(float& a, float& b);  // b unused for angles
    bool        ReadBall(int index, float& a, float& b);
    std::string AimText();
    const char* AimKindName(AimKind k);

    void WriteReport();  // logs\found_values.txt
}
