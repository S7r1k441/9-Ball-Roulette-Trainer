#pragma once
#include <cstdarg>
#include <string>

// Log files live in a logs\ folder next to the DLL, one file per channel.
namespace logs
{
    enum class Channel
    {
        Main,     // trainer.log          - hook setup, errors
        Scan,     // scans.log            - every scan and its result count
        CueBall,  // autofind_cueball.log - cue ball auto-find steps + candidates
        Aim,      // autofind_aim.log     - aim auto-find steps + candidates
        Balls,    // autofind_balls.log   - ball array auto-find
        Camera,   // autofind_camera.log  - camera matrix search
        Count
    };

    void        Write(Channel ch, const char* fmt, ...);
    void        WriteV(Channel ch, const char* fmt, va_list args);
    std::string Folder();                  // ends with a backslash
    std::string Path(const char* fileName);  // Folder() + fileName
}

// Shorthand for logs::Write(Channel::Main, ...).
void Log(const char* fmt, ...);
