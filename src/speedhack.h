#pragma once

// Cheat Engine style speedhack: scales QueryPerformanceCounter / GetTickCount / timeGetTime.
namespace speedhack
{
    void   Install();
    void   Uninstall();
    void   SetSpeed(double speed);
    double GetSpeed();
}
