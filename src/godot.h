#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Reads the game straight from the Godot engine instead of scanning memory.
//
// The game ships GodotSteam, a GDExtension built on godot-cpp. When Godot loaded it, it handed the
// extension `get_proc_address`, the entry point of the official GDExtension interface, and godot-cpp
// keeps that pointer in a global. We find the global with a byte pattern, and from then on we can do
// what any engine plugin can: look up nodes by name/class, call methods (global_position,
// get_camera_3d, ...) and read script variables. Node references are kept as instance IDs, so a
// freed node (re-rack) reads as "gone" instead of crashing.
//
// All engine calls happen on the thread that calls wglSwapBuffers (Godot's main thread in the
// default "safe" rendering thread model; checked at startup).
namespace gd
{
    bool        Init();     // find the interface (cheap after the first call)
    bool        Ready();    // interface found and the render thread is Godot's main thread
    const char* Status();

    void Tick();            // every frame on the render thread: refresh the snapshot below
    void RequestDump();     // next Tick writes logs\godot_tree.txt (scene tree + script variables)

    struct Ball
    {
        float    x = 0, y = 0, z = 0;  // world position (y up)
        bool     cue = false;
        bool     onTable = true;       // ball.gd `on_table` (true when the script has no such var)
        uint64_t id = 0;               // Godot instance ID
        std::string name;
    };

    // What the engine says this frame. Everything is in world units, y up.
    struct Snapshot
    {
        bool  balls = false;           // ball list valid
        std::vector<Ball> list;        // cue ball first
        float radius = 0;              // ball radius (from the collision shape), 0 = unknown

        bool  camera = false;          // camera matrix valid
        float vp[16] = {};             // clip = vp * (x,y,z,1), column-major (vp[col*4+row])
        float camPos[3] = {}, camFwd[3] = {};

        bool  aim = false;             // aim direction valid
        float aimX = 0, aimZ = 0;      // unit direction on the table plane
        bool  cueStick = false;        // aim came from the cue stick (else the camera heading)
        float cuePitchDeg = 0;         // cue stick elevation, butt raised = positive (jump shots)
        bool  spin = false;            // cue tip offset from the ball centre, in ball radii:
        float spinSide = 0;            //   + = right of centre (seen from behind the cue)
        float spinVert = 0;            //   + = above centre (follow), - = below (draw)

        std::string ballSource, cameraSource, aimSource;  // where each came from (for the menu/log)
    };
    const Snapshot& Get();

    // Table geometry from the engine: the Bumper collision mesh (rails + pocket jaws, world space) and the
    // PocketArea cylinders (a ball is potted when its centre enters one). Read once per table.
    struct TablePocket { float x = 0, z = 0, r = 0; };
    struct Table
    {
        bool valid = false;
        std::vector<float> tris;           // 9 floats per triangle (x,y,z x3), world space
        std::vector<TablePocket> pockets;
        uint64_t id = 0;                   // Bumper node instance ID
    };
    const Table& GetTable();               // render thread only

    // Who else is in the match. Prediction turns off while another human is connected.
    //   - Steam lobby members (GodotSteam's Steam singleton, lobby from /root/SteamP2P.lobby_id)
    //   - SteamP2P.member_list minus ai_member_list
    //   - Godot multiplayer peers
    // known = at least one of these could be read; if none can, prediction stays on.
    struct Lobby
    {
        bool        known = false;
        int         otherHumans = 0;
        std::string detail;
    };
    Lobby GetLobby();

    // Constants from the game's /root/Physics script (friction, stop speed, ...), refreshed every 2 s.
    struct Constant { std::string name, value; };
    std::vector<Constant> PhysicsConstants();

    // Shot log: a shot starts when the cue ball moves after every ball was still, and ends when
    // everything is still again. Each finished shot is appended to logs\shots.csv.
    struct Shot
    {
        int         number = 0;
        std::string time;                 // HH:MM:SS
        float       cueStart[2] = {};     // x, z
        float       cueEnd[2] = {};
        float       angleDeg = 0;         // cue ball's initial travel direction on the table (atan2(z, x))
        float       peakSpeed = 0;        // cue ball, world units / s
        float       cueTravel = 0;        // total path length of the cue ball
        std::string firstHit;             // first object ball to move ("" = none)
        std::vector<std::string> pocketed;
        bool        scratch = false;      // cue ball left the table
        float       seconds = 0;          // until everything stopped
        // jump measurements
        float       elevationDeg = 0;     // cue stick tilt while aiming (last value before the hit)
        float       aimDeg = NAN;         // trainer's aim heading just before the hit (atan2(z, x))
        float       aimErrDeg = NAN;      // actual angle - aimDeg, wrapped to [-180, 180]
        std::string aimSource;
        float       gameSpeed = NAN;      // Game.shot.shoot_speed after the hit
        bool        jumped = false;       // cue ball left the cloth
        float       airDist = 0;          // table distance from the start to the first landing
        float       maxHeight = 0;        // highest point above the resting height
    };
    std::vector<Shot> RecentShots();      // newest last, up to 50

    // Lines for the menu (what was found, node names).
    std::vector<std::string> Describe();
    void DrawTab();  // ImGui tab
}
