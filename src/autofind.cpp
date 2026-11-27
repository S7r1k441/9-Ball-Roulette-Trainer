#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <climits>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>

#include "autofind.h"
#include "camera.h"
#include "gl_hook.h"
#include "log.h"
#include "profile.h"
#include "scanner.h"

namespace autofind
{
namespace
{
    using logs::Channel;
    using scan::ScanType;
    using scan::ValueType;

    struct Step
    {
        const char*           name;
        const char*           prompt;  // nullptr: runs automatically, no F6 needed
        int                   delayMs; // wait after the previous step finished
        std::function<bool()> run;     // false = failed (Status() says why)
        bool                  scans;   // run() started a scan; wait for it before moving on
        std::function<bool()> wait;    // optional: keep waiting while this returns true
    };

    std::vector<Step> g_steps;
    size_t            g_cur = 0;
    bool              g_active = false;
    bool              g_running = false;
    bool              g_nextPressed = false;
    ULONGLONG         g_stepStart = 0;
    Kind              g_kind = Kind::CueBall;
    Channel           g_channel = Channel::CueBall;
    char              g_status[512] = "";

    Found                  g_found;
    std::vector<Candidate> g_cueCands, g_aimCands;

    // Best ball-array hits from each method, compared at the end of the Balls wizard.
    // down/up = how far the run reaches each way (gaps included); matched = slots that looked like balls.
    struct StrideHit { size_t stride = 0; int down = 0, up = 0, matched = 0; int Total() const { return stride ? down + up + 1 : 0; } };
    struct PtrHit    { uintptr_t slot = 0; ptrdiff_t posOffset = 0; int down = 0, up = 0, matched = 0; bool vtable = false;
                       int Total() const { return slot ? down + up + 1 : 0; } };

    // Walks slots k = 1, 2, ... in one direction. Up to two non-matching slots in a row (pocketed or
    // removed balls) are stepped over, so one odd slot doesn't cut the array short.
    template <typename F>
    void Walk(F ok, int& extent, int& matched)
    {
        extent = matched = 0;
        int miss = 0;
        for (int k = 1; k <= 40 && miss < 3; ++k)
        {
            if (ok(k)) { extent = k; ++matched; miss = 0; }
            else ++miss;
        }
    }
    StrideHit g_strideBest;
    PtrHit    g_ptrBest;

    // Per-frame tracking of every candidate while the ball rolls / the aim turns. Real positions and
    // angles change many times in small steps; junk memory changes rarely and in big jumps.
    struct Track
    {
        uintptr_t addr;
        float     last, mn, mx;
        float     maxDelta, maxDelta2;  // largest two steps; one big jump (a foul reset) is allowed
        int       changes;
    };
    std::vector<Track> g_tracks;  // sorted by address (scan results are)
    bool               g_tracking = false;

    void SetStatus(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        vsnprintf(g_status, sizeof(g_status), fmt, args);
        va_end(args);
        logs::Write(g_channel, "STATUS: %s", g_status);
    }

    bool KeyPressed(int vk)
    {
        static bool down[256] = {};
        const SHORT state = GetAsyncKeyState(vk);
        const bool now = (state & 0x8000) != 0;
        // Bit 0 = "pressed since the last check": catches a tap that fell between two slow frames.
        const bool pressed = !down[vk] && (now || (state & 1));
        down[vk] = now;
        return pressed;
    }

    // Rejects bit patterns that are really ints/pointers/flags (they read as subnormal or absurdly tiny floats).
    bool Plausible(float f)
    {
        const float a = std::fabs(f);
        return std::isfinite(f) && a < 1e5f && (f == 0.0f || a > 1e-10f);
    }

    bool ReadF(uintptr_t a, float& f) { return scan::ReadFloat(a, f); }

    std::string Fmt(const char* fmt, ...)
    {
        char buf[512];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        return buf;
    }

    std::string Pair(uintptr_t a, int second)
    {
        float x = 0, y = 0;
        if (!ReadF(a, x)) return "??";
        if (!second) return Fmt("%.5g", x);
        if (!ReadF(a + second, y)) return Fmt("%.5g, ??", x);
        return Fmt("%.5g, %.5g", x, y);
    }

    std::vector<scan::Result> AllResults(size_t cap)
    {
        std::vector<scan::Result> r(std::min(scan::ResultCount(), cap));
        r.resize(scan::GetResults(0, r.size(), r.data()));
        return r;
    }

    // Hex + float view of the memory around an address, so the struct layout can be read from the log.
    void DumpMemory(uintptr_t center, int before, int after)
    {
        logs::Write(g_channel, "  memory around %s (%llX):", scan::FormatAddress(center).c_str(),
                    static_cast<unsigned long long>(center));
        for (int off = -before; off < after; off += 16)
        {
            uint8_t b[16];
            const uintptr_t a = center + off;
            const char sign = off < 0 ? '-' : '+';
            if (!scan::ReadBytes(a, b, sizeof(b)))
            {
                logs::Write(g_channel, "   %c%04X  ??", sign, std::abs(off));
                continue;
            }
            char hex[64];
            for (int i = 0; i < 16; ++i) snprintf(hex + i * 3, 4, "%02X ", b[i]);
            float f[4];
            memcpy(f, b, sizeof(f));
            logs::Write(g_channel, "   %c%04X  %s| %12.5g %12.5g %12.5g %12.5g", sign, std::abs(off), hex, f[0], f[1], f[2], f[3]);
            SecureZeroMemory(b, sizeof(b));  // may hold a type pointer (see LooksLikeBall)
            SecureZeroMemory(f, sizeof(f));
        }
    }

    // ---- tracking ------------------------------------------------------------------

    constexpr size_t kTrackBudget = 150000;

    bool StartTracking()
    {
        const std::vector<scan::Result> res = AllResults(1000000);  // big lists stutter briefly while tracked
        g_tracks.clear();
        g_tracks.reserve(res.size());
        for (const scan::Result& r : res)
        {
            float v = 0;
            if (ReadF(r.address, v)) g_tracks.push_back({ r.address, v, v, v, 0, 0, 0 });
        }
        g_tracking = true;
        logs::Write(g_channel, "Tracking %zu candidates (%zu per frame)", g_tracks.size(), std::min<size_t>(g_tracks.size(), kTrackBudget));
        return true;
    }

    // Reads at most kTrackBudget candidates per frame, round-robin, so a huge list can't drag the
    // frame rate down (slow frames also make key presses get missed).
    void TrackFrame()
    {
        if (!g_tracking || g_tracks.empty()) return;
        static size_t next = 0;
        const size_t n = std::min(g_tracks.size(), kTrackBudget);
        for (size_t k = 0; k < n; ++k, ++next)
        {
            Track& t = g_tracks[next % g_tracks.size()];
            float v = 0;
            if (!ReadF(t.addr, v) || v == t.last) continue;
            const float d = std::isfinite(v) && std::isfinite(t.last) ? std::fabs(v - t.last) : INFINITY;
            if (d > t.maxDelta) { t.maxDelta2 = t.maxDelta; t.maxDelta = d; }
            else if (d > t.maxDelta2) t.maxDelta2 = d;
            t.mn = std::min(t.mn, v);
            t.mx = std::max(t.mx, v);
            t.last = v;
            ++t.changes;
        }
    }

    bool StopTracking()
    {
        g_tracking = false;
        int moving = 0;
        for (const Track& t : g_tracks) moving += t.changes >= 5 ? 1 : 0;
        logs::Write(g_channel, "Tracking stopped: %d of %zu candidates changed 5+ times", moving, g_tracks.size());
        return true;
    }

    // Score bonus from tracking: smooth, frequent change is what a real position/angle does.
    int Smoothness(uintptr_t a, std::string& note)
    {
        auto it = std::lower_bound(g_tracks.begin(), g_tracks.end(), a, [](const Track& t, uintptr_t x) { return t.addr < x; });
        if (it == g_tracks.end() || it->addr != a) return 0;
        const float range = it->mx - it->mn;
        // Second-largest step: a rolling ball that then gets teleported back to the hand still counts.
        if (it->changes >= 5 && range > 0 && it->maxDelta2 <= 0.35f * range)
        {
            note += Fmt("moved smoothly while tracked (%d updates), ", it->changes);
            return 6;
        }
        if (it->changes >= 3) return 1;
        note += Fmt("barely changed while tracked (%d), ", it->changes);
        return -3;
    }

    // "Changed" for positions: keeps a float if it OR a neighbouring coordinate (±4, ±8) changed since
    // the last scan, so a move straight along one axis doesn't throw away the other axis.
    bool KeepPairChanged()
    {
        const std::vector<scan::Result> res = AllResults(SIZE_MAX);
        std::unordered_set<uintptr_t> changed;
        for (const scan::Result& r : res)
        {
            float cur = 0;
            if (scan::ReadFloat(r.address, cur) && std::memcmp(&cur, &r.previous, sizeof(cur)) != 0)
                changed.insert(r.address);
        }

        std::vector<uintptr_t> keep;
        for (const scan::Result& r : res)
        {
            const uintptr_t a = r.address;
            if (changed.count(a) || changed.count(a + 4) || changed.count(a + 8) || changed.count(a - 4) || changed.count(a - 8))
                keep.push_back(a);
        }
        if (!scan::KeepAddresses(keep, "it or a neighbouring coordinate changed"))
        {
            SetStatus("Filtering failed: %s", scan::LastError());
            return false;
        }
        if (keep.empty())
        {
            SetStatus("No candidates left - did the cue ball actually move to a new spot?");
            return false;
        }
        return true;
    }

    // ---- step builders -------------------------------------------------------------

    Step FirstUnknown(const char* name, const char* prompt)
    {
        return { name, prompt, 0, [] { return scan::StartFirstScan(ValueType::Float, ScanType::Unknown, "", ""); }, true };
    }

    Step NextScan(const char* name, const char* prompt, ScanType st, int delayMs = 0)
    {
        return { name, prompt, delayMs, [st] { return scan::StartNextScan(st, "", ""); }, true };
    }

    Step Action(const char* name, std::function<bool()> fn, const char* prompt = nullptr)
    {
        return { name, prompt, 0, std::move(fn), false };
    }

    // ---- cue ball ------------------------------------------------------------------

    // Physics/culling code often keeps the ball's bounding box: a copy of the position shifted by the
    // same r on all three axes (seen in the real game: centre - 0.25). Any changed address that
    // holds such a triple gives r (the candidate filter can drop it, so all changed floats are checked).
    // Returns r if some changed address holds (x - r, y - r, z - r) or (x + r, ...) for the x/y/z at
    // `centre`, else 0.
    float BoxRadius(uintptr_t centre, const std::vector<scan::Result>& changed, uintptr_t* where = nullptr)
    {
        float x, h, z;
        if (!ReadF(centre, x) || !ReadF(centre + 4, h) || !ReadF(centre + 8, z)) return 0;
        for (const scan::Result& r : changed)
        {
            float cx, ch, cz;
            if ((r.address & 3) || r.address == centre || !ReadF(r.address, cx) || !ReadF(r.address + 4, ch) || !ReadF(r.address + 8, cz))
                continue;
            const float dx = cx - x, dy = ch - h, dz = cz - z;
            const float tol = 1e-3f * std::max(1.0f, std::fabs(dx));
            if (std::fabs(dx) > 1e-3f && std::fabs(dx) < 5 && std::fabs(dx - dy) < tol && std::fabs(dx - dz) < tol)
            {
                if (where) *where = r.address;
                return std::fabs(dx);
            }
        }
        return 0;
    }

    void FindRadius(const std::vector<scan::Result>& changed)
    {
        g_found.ballRadius = 0;
        uintptr_t where = 0;
        if (g_found.cueSecond == 8) g_found.ballRadius = BoxRadius(g_found.cue, changed, &where);
        if (g_found.ballRadius > 0)
            logs::Write(Channel::CueBall, "Ball radius %.5g from bounding-box copy at %s", g_found.ballRadius, scan::FormatAddress(where).c_str());
        else
            logs::Write(Channel::CueBall, "No bounding-box copy found, ball radius unknown (set it on the Prediction tab)");
    }

    int TrackChanges(uintptr_t a)
    {
        auto it = std::lower_bound(g_tracks.begin(), g_tracks.end(), a, [](const Track& t, uintptr_t x) { return t.addr < x; });
        return it != g_tracks.end() && it->addr == a ? it->changes : 0;
    }

    bool AnalyzeCue()
    {
        const std::vector<scan::Result> res = AllResults(400000);
        std::unordered_set<uintptr_t> changed;
        changed.reserve(res.size() * 2);
        for (const scan::Result& r : res) changed.insert(r.address);
        auto has = [&](uintptr_t a) { return changed.count(a) != 0; };

        g_cueCands.clear();
        for (const scan::Result& r : res)
        {
            const uintptr_t a = r.address;
            float x = 0, y = 0;
            if ((a & 3) || !ReadF(a, x) || !Plausible(x))
                continue;
            if (has(a - 4) || (has(a - 8) && !has(a - 4)))
                continue;  // this is the 2nd component of a pair that starts earlier

            // If the aim turned out to be an x/z vector the game is y-up, so prefer x/z even when the
            // height also changed (a ball lifted while being placed).
            const bool yUp = g_found.aimKind == AimKind::VecXZ;
            const int second = yUp && has(a + 8) ? 8 : has(a + 4) ? 4 : has(a + 8) ? 8 : 0;
            if (second && (!ReadF(a + second, y) || !Plausible(y)))
                continue;

            int run = 0;  // changed floats in a window of 11 around a
            for (int k = -4; k <= 6; ++k) run += has(a + 4 * k) ? 1 : 0;

            Candidate c;
            c.address = a;
            c.second = second;
            c.score = second ? 10 : 2;
            if (second == 8)
            {
                float h = 0;
                if (ReadF(a + 4, h) && Plausible(h) && h != 0.0f)
                {
                    c.score += 2;
                    c.note += Fmt("3D y-up (height %.4g), ", h);
                }
            }
            if (std::fabs(x) > 1e-3f || std::fabs(y) > 1e-3f)
                c.score += 1;  // a ball that just rolled somewhere is rarely sitting on ~0, 0
            else
                c.note += "near zero, ";

            // Translation row of a 4x4 transform (m[12..15] = x, y, z, 1 with m[11] = 0): a render copy.
            float w = 0, before = 0;
            if (second == 8 && ReadF(a + 12, w) && w == 1.0f && ReadF(a - 4, before) && before == 0.0f)
            {
                c.score -= 5;
                c.note += "looks like a 4x4 matrix translation (render copy - readable, but physics copy is better), ";
            }
            if (run >= 5)
            {
                c.score -= 6;
                c.note += "inside a block of changing floats (matrix/rotation?), ";
            }
            else if (second && run == 2)
            {
                c.score += 2;
                c.note += "isolated pair, ";
            }
            if (scan::FormatAddress(a).find('+') != std::string::npos)
            {
                c.score += 1;
                c.note += "static, ";
            }
            // A straight roll can leave one coordinate nearly still, so the better-moving component counts.
            std::string n1, n2;
            const int s1 = Smoothness(a, n1), s2 = second ? Smoothness(a + second, n2) : -99;
            c.score += std::max(s1, s2);
            c.note += s1 >= s2 ? n1 : n2;
            g_cueCands.push_back(std::move(c));
        }

        // Tie-breakers between the real ball and look-alikes (in the real game a placement marker tied
        // with it): the real ball has many copies in memory (physics, render, culling), a bounding box
        // around it, and was tracked changing more often.
        std::unordered_map<uint64_t, int> copies;
        auto valueKey = [](const Candidate& c) {
            uint32_t bx = 0, by = 0;
            scan::ReadBytes(c.address, &bx, 4);
            if (c.second) scan::ReadBytes(c.address + c.second, &by, 4);
            return (static_cast<uint64_t>(bx) << 32) | by;
        };
        int best = INT_MIN;
        for (const Candidate& c : g_cueCands)
        {
            ++copies[valueKey(c)];
            best = std::max(best, c.score);
        }
        for (Candidate& c : g_cueCands)
        {
            if (c.score < best - 2) continue;
            const int n = copies[valueKey(c)] - 1;
            if (n > 0)
            {
                c.score += std::min(n, 3);
                c.note += Fmt("%d copies in memory, ", n);
            }
            if (c.second == 8)
                if (const float r = BoxRadius(c.address, res); r > 0)
                {
                    c.score += 3;
                    c.note += Fmt("has a bounding box (r %.4g), ", r);
                }
        }

        std::stable_sort(g_cueCands.begin(), g_cueCands.end(), [](const Candidate& l, const Candidate& r) {
            if (l.score != r.score) return l.score > r.score;
            return TrackChanges(l.address) > TrackChanges(r.address);
        });

        // Note candidates that are copies of a better one (render copies, previous-frame copies...).
        const size_t shown = std::min<size_t>(g_cueCands.size(), 60);
        for (size_t i = 1; i < shown; ++i)
            for (size_t j = 0; j < i; ++j)
                if (Pair(g_cueCands[i].address, g_cueCands[i].second) == Pair(g_cueCands[j].address, g_cueCands[j].second))
                {
                    g_cueCands[i].note += Fmt("same values as #%zu, ", j);
                    break;
                }

        logs::Write(g_channel, "Analysis: %zu changed floats -> %zu candidates", res.size(), g_cueCands.size());
        for (size_t i = 0; i < shown; ++i)
        {
            const Candidate& c = g_cueCands[i];
            logs::Write(g_channel, "  #%-2zu score %3d  %-28s  2nd at +%d  values (%s)  %s", i, c.score,
                        scan::FormatAddress(c.address).c_str(), c.second, Pair(c.address, c.second).c_str(), c.note.c_str());
        }
        for (size_t i = 0; i < std::min<size_t>(g_cueCands.size(), 3); ++i)
            DumpMemory(g_cueCands[i].address, 0x80, 0x80);

        if (g_cueCands.empty())
        {
            SetStatus("No cue ball candidates survived - see logs\\autofind_cueball.log");
            return false;
        }
        UseCue(g_cueCands[0]);
        FindRadius(res);
        SetStatus("Cue ball: picked %s out of %zu candidates%s. Check its value moves with the cue ball.",
                  scan::FormatAddress(g_found.cue).c_str(), g_cueCands.size(),
                  g_found.ballRadius > 0 ? Fmt(", radius %.4g", g_found.ballRadius).c_str() : "");
        return true;
    }

    // ---- aim -----------------------------------------------------------------------

    bool AnalyzeAim()
    {
        const std::vector<scan::Result> res = AllResults(400000);
        std::unordered_set<uintptr_t> changed;
        changed.reserve(res.size() * 2);
        for (const scan::Result& r : res) changed.insert(r.address);
        auto has = [&](uintptr_t a) { return changed.count(a) != 0; };

        constexpr float kTwoPi = 6.2831853f;
        g_aimCands.clear();
        for (const scan::Result& r : res)
        {
            const uintptr_t a = r.address;
            float v = 0, v4 = 0, v8 = 0;
            if ((a & 3) || !ReadF(a, v) || !Plausible(v))
                continue;
            if (!ReadF(a + 4, v4) || !Plausible(v4)) v4 = NAN;
            if (!ReadF(a + 8, v8) || !Plausible(v8)) v8 = NAN;  // NaN fails every unit-length test below

            int run = 0;
            for (int k = -4; k <= 6; ++k) run += has(a + 4 * k) ? 1 : 0;

            Candidate c;
            c.address = a;
            if (has(a + 4) && has(a + 8) && std::fabs(std::sqrt(v * v + v4 * v4 + v8 * v8) - 1.0f) < 0.005f)
            {
                c.aimKind = AimKind::Vec3;
                c.second = 8;
                c.score = 7;
                c.note = "unit 3D vector, ";
            }
            else if (has(a + 4) && std::fabs(std::sqrt(v * v + v4 * v4) - 1.0f) < 0.005f)
            {
                c.aimKind = AimKind::Vec2;
                c.second = 4;
                c.score = 10;
                c.note = "unit 2D vector, ";
            }
            else if (has(a + 8) && !has(a + 4) && std::fabs(std::sqrt(v * v + v8 * v8) - 1.0f) < 0.005f)
            {
                c.aimKind = AimKind::VecXZ;
                c.second = 8;
                c.score = 10 + (std::fabs(v4) < 0.2f ? 1 : 0);
                c.note = "unit vector in x/z, ";
            }
            else if (!has(a - 4) && !has(a + 4) && std::fabs(v) <= 2 * kTwoPi)
            {
                c.aimKind = AimKind::Radians;
                c.score = 5;
                c.note = "lone float in radian range, ";
            }
            else if (!has(a - 4) && !has(a + 4) && std::fabs(v) <= 720.0f)
            {
                c.aimKind = AimKind::Degrees;
                c.score = 3;
                c.note = "lone float in degree range, ";
            }
            else
            {
                continue;
            }

            if (run >= 5)
            {
                c.score -= 3;
                c.note += "inside a block of changing floats (camera matrix?), ";
            }
            const float other = c.aimKind == AimKind::Vec2 ? v4 : v8;
            if (c.second && (v == 0 || std::fabs(v) == 1 || other == 0 || std::fabs(other) == 1))
            {
                c.score -= 4;  // flags/axes flipping between 0 and 1, not a real aim
                c.note += "exactly axis-aligned, ";
            }
            if (scan::FormatAddress(a).find('+') != std::string::npos)
            {
                c.score += 1;
                c.note += "static, ";
            }
            c.score += Smoothness(a, c.note);
            g_aimCands.push_back(std::move(c));
        }

        std::stable_sort(g_aimCands.begin(), g_aimCands.end(), [](const Candidate& l, const Candidate& r) { return l.score > r.score; });

        logs::Write(g_channel, "Analysis: %zu changed floats -> %zu candidates", res.size(), g_aimCands.size());
        for (size_t i = 0; i < std::min<size_t>(g_aimCands.size(), 60); ++i)
        {
            const Candidate& c = g_aimCands[i];
            logs::Write(g_channel, "  #%-2zu score %3d  %-28s  %-7s  values (%s)  %s", i, c.score,
                        scan::FormatAddress(c.address).c_str(), AimKindName(c.aimKind), Pair(c.address, c.second).c_str(),
                        c.note.c_str());
        }
        for (size_t i = 0; i < std::min<size_t>(g_aimCands.size(), 3); ++i)
            DumpMemory(g_aimCands[i].address, 0x60, 0x60);

        if (g_aimCands.empty())
        {
            SetStatus("No aim candidates survived - see logs\\autofind_aim.log");
            return false;
        }
        UseAim(g_aimCands[0]);
        SetStatus("Aim: picked %s (%s) out of %zu candidates. Rotate the aim and check it follows.",
                  scan::FormatAddress(g_found.aim).c_str(), AimKindName(g_found.aimKind), g_aimCands.size());
        return true;
    }

    // ---- ball array ----------------------------------------------------------------

    // 256 bytes around the position: wide enough to reach the object start (the real game's position is at +0x6C).
    struct Window { uint32_t w[64]; };
    constexpr int kPos = 32;  // index of the position word inside a Window

    Window g_cueWindow{};
    float  g_cueHeight = 0;

    bool ReadWindow(uintptr_t pos, Window& w) { return scan::ReadBytes(pos - 0x80, w.w, sizeof(w.w)); }

    float WordF(const Window& w, int i)
    {
        float f;
        memcpy(&f, &w.w[i], sizeof(f));
        return f;
    }

    // Does pos look like the position field of another ball shaped like the cue ball?
    bool LooksLikeBallImpl(uintptr_t pos, Window& w);

    // The window can hold the object's type pointer; wipe the stack copy so a later type-pointer scan
    // doesn't take it for an object.
    bool LooksLikeBall(uintptr_t pos)
    {
        Window w;
        const bool ok = LooksLikeBallImpl(pos, w);
        SecureZeroMemory(&w, sizeof(w));
        return ok;
    }

    bool LooksLikeBallImpl(uintptr_t pos, Window& w)
    {
        if (!ReadWindow(pos, w)) return false;
        const int s = kPos + g_found.cueSecond / 4;
        const float x = WordF(w, kPos), y = WordF(w, s);
        if (!Plausible(x) || !Plausible(y) || (x == 0 && y == 0)) return false;
        if (w.w[kPos] == g_cueWindow.w[kPos] && w.w[s] == g_cueWindow.w[s]) return false;  // a copy of the cue ball

        int same = 0;  // non-zero words identical to the cue ball's struct (vtable, radius, mass, flags...)
        for (int i = 0; i < 64; ++i)
            if (i != kPos && i != s && w.w[i] && w.w[i] == g_cueWindow.w[i]) ++same;

        const bool heightOk = g_found.cueSecond == 8 && std::fabs(WordF(w, kPos + 1) - g_cueHeight) < 1e-3f;
        return same >= 4 || (heightOk && same >= 2);
    }

    bool AnalyzeStride()
    {
        g_strideBest = {};
        const uintptr_t a = g_found.cue;
        if (!ReadWindow(a, g_cueWindow))
        {
            SetStatus("Can't read the cue ball's memory any more - run Find cue ball again");
            return false;
        }
        g_cueHeight = WordF(g_cueWindow, kPos + 1);
        logs::Write(g_channel, "Cue ball %s, layout 2nd at +%d", scan::FormatAddress(a).c_str(), g_found.cueSecond);
        DumpMemory(a, 0x100, 0x100);

        std::vector<StrideHit> hits;
        const size_t minStride = g_found.cueSecond == 8 ? 12 : 8;
        for (size_t s = minStride; s <= 4096; s += 4)
        {
            StrideHit h{ s };
            int mu = 0, md = 0;
            Walk([&](int k) { return LooksLikeBall(a + k * s); }, h.up, mu);
            Walk([&](int k) { return LooksLikeBall(a - k * s); }, h.down, md);
            h.matched = mu + md + 1;
            if (h.matched >= 4) hits.push_back(h);
        }
        // Half the real stride also "matches" every other slot when gaps are allowed: fewer gaps wins.
        std::stable_sort(hits.begin(), hits.end(), [](const StrideHit& l, const StrideHit& r) {
            if (l.matched != r.matched) return l.matched > r.matched;
            return l.Total() - l.matched < r.Total() - r.matched;
        });

        logs::Write(g_channel, "Stride method: %zu strides with 4+ ball-like slots (gaps of up to 2 allowed)", hits.size());
        for (size_t i = 0; i < std::min<size_t>(hits.size(), 10); ++i)
            logs::Write(g_channel, "  stride 0x%zX (%zu): %d ball-like of %d slots (cue is #%d)", hits[i].stride, hits[i].stride, hits[i].matched,
                        hits[i].Total(), hits[i].down);
        if (!hits.empty()) g_strideBest = hits[0];
        return true;
    }

    bool StartPointerScan()
    {
        char lo[32], hi[32];
        snprintf(lo, sizeof(lo), "0x%llX", static_cast<unsigned long long>(g_found.cue - 0x2000));
        snprintf(hi, sizeof(hi), "0x%llX", static_cast<unsigned long long>(g_found.cue));
        logs::Write(g_channel, "Pointer method: scanning for 8-byte values between %s and %s", lo, hi);
        return scan::StartFirstScan(ValueType::Int64, ScanType::Between, lo, hi);
    }

    bool AnalyzePointers()
    {
        g_ptrBest = {};
        const std::vector<scan::Result> res = AllResults(300000);
        std::vector<PtrHit> hits;

        for (const scan::Result& r : res)
        {
            uint64_t p = 0;
            if ((r.address & 7) || !scan::ReadBytes(r.address, &p, sizeof(p)) || p > g_found.cue)
                continue;
            const ptrdiff_t off = static_cast<ptrdiff_t>(g_found.cue - p);
            auto slotOk = [&](uintptr_t slot) {
                uint64_t q = 0;
                return scan::ReadBytes(slot, &q, sizeof(q)) && q >= 0x10000 && q < 0x7FFFFFFF0000ull && LooksLikeBall(q + off);
            };

            PtrHit h{ r.address, off };
            int mu = 0, md = 0;
            Walk([&](int k) { return slotOk(r.address + k * 8); }, h.up, mu);
            Walk([&](int k) { return slotOk(r.address - k * 8); }, h.down, md);
            h.matched = mu + md + 1;
            logs::Write(g_channel, "  pointer at %s -> object %llX (+0x%llX): %d ball-like neighbours", scan::FormatAddress(r.address).c_str(),
                        static_cast<unsigned long long>(p), static_cast<unsigned long long>(off), h.matched - 1);
            if (h.matched < 4) continue;

            uint64_t vt = 0;  // does the object start with a vtable pointer into a module?
            h.vtable = scan::ReadBytes(p, &vt, sizeof(vt)) && scan::FormatAddress(vt).find('+') != std::string::npos;
            SecureZeroMemory(&vt, sizeof(vt));
            hits.push_back(h);
        }
        std::stable_sort(hits.begin(), hits.end(), [](const PtrHit& l, const PtrHit& r) {
            if (l.matched != r.matched) return l.matched > r.matched;
            return l.vtable > r.vtable;
        });

        logs::Write(g_channel, "Pointer method: %zu pointers into the cue ball object, %zu look like a ball array", res.size(), hits.size());
        for (size_t i = 0; i < std::min<size_t>(hits.size(), 10); ++i)
            logs::Write(g_channel, "  array at %s: %d balls (cue is #%d), position at object+0x%llX%s",
                        scan::FormatAddress(hits[i].slot - hits[i].down * 8).c_str(), hits[i].Total(), hits[i].down,
                        static_cast<unsigned long long>(hits[i].posOffset), hits[i].vtable ? ", object has a vtable" : "");
        if (!hits.empty()) g_ptrBest = hits[0];
        return true;
    }

    bool DecideBalls()
    {
        Found& f = g_found;
        f.ballCount = 0;
        f.ballBase = f.ballPtrArray = 0;
        f.ballObjects.clear();

        // A pointer array can hold several references per ball (the real game: 3), so compare the
        // number of distinct objects it reaches with the stride method's ball count.
        int ptrDistinct = 0;
        if (g_ptrBest.slot)
        {
            std::unordered_set<uint64_t> objects;
            for (int k = -g_ptrBest.down; k <= g_ptrBest.up; ++k)
            {
                uint64_t q = 0;
                const bool isCue = k == 0;  // the slot that points at the cue ball itself
                if (scan::ReadBytes(g_ptrBest.slot + k * 8, &q, sizeof(q)) && q && (isCue || LooksLikeBall(q + g_ptrBest.posOffset)))
                    objects.insert(q);
            }
            ptrDistinct = static_cast<int>(objects.size());
        }
        logs::Write(g_channel, "Stride method: %d ball-like slots; pointer method: %d distinct ball-like objects", g_strideBest.matched, ptrDistinct);

        if (g_ptrBest.matched >= 4 && ptrDistinct >= g_strideBest.matched)
        {
            f.ballPtrArray = g_ptrBest.slot - g_ptrBest.down * 8;
            f.ballPosOffset = g_ptrBest.posOffset;
            f.ballCount = g_ptrBest.Total();
            f.cueIndex = g_ptrBest.down;
        }
        else if (g_strideBest.matched >= 4)
        {
            f.ballBase = g_found.cue - g_strideBest.down * g_strideBest.stride;
            f.ballStride = g_strideBest.stride;
            f.ballCount = g_strideBest.Total();
            f.cueIndex = g_strideBest.down;
        }
        else
        {
            SetStatus("No ball array found - see logs\\autofind_balls.log (the memory dump there shows the cue ball struct)");
            return false;
        }

        logs::Write(g_channel, "Picked %s: %d balls", f.ballPtrArray ? "pointer array" : "fixed stride", f.ballCount);
        for (int i = 0; i < f.ballCount; ++i)
        {
            float x = 0, y = 0;
            const bool ok = ReadBall(i, x, y);
            logs::Write(g_channel, "  ball %2d%s: %s", i, i == f.cueIndex ? " (cue)" : "", ok ? Fmt("%.5g, %.5g", x, y).c_str() : "??");
        }
        SetStatus("Found %d balls (%s). The cue ball is #%d.", f.ballCount, f.ballPtrArray ? "pointer array" : "fixed stride", f.cueIndex);
        return true;
    }

    // ---- wizard control ------------------------------------------------------------

    void Stop()
    {
        if (scan::Busy()) scan::Cancel();
        g_active = false;
        g_running = false;
        g_tracking = false;
    }

    void Fail(const Step& s)
    {
        if (!g_status[0] || s.scans)
            SetStatus("Step '%s' failed: %s", s.name, scan::LastError()[0] ? scan::LastError() : "see log");
        Stop();
    }

    void Finish()
    {
        logs::Write(g_channel, "=== %s finished ===", Title());
        g_active = false;
        WriteReport();
        profile::OnFound();  // anchor what was found so it's found automatically next time
    }
}  // namespace

void Start(Kind kind)
{
    if (g_active || scan::Busy())
        return;
    if (kind == Kind::Balls && !g_found.cue)
    {
        g_status[0] = '\0';
        snprintf(g_status, sizeof(g_status), "Find the cue ball first");
        return;
    }
    if (kind == Kind::Camera && (!g_found.cue || !g_found.ballCount))
    {
        snprintf(g_status, sizeof(g_status), "Find the cue ball and all balls first - the camera is found by projecting them");
        return;
    }

    g_kind = kind;
    g_steps.clear();
    switch (kind)
    {
    case Kind::CuePlace:
        g_channel = Channel::CueBall;
        // The ball can only be placed once per ball-in-hand, so every round is: shoot (a foul is fine)
        // -> ball-in-hand -> place it somewhere new. Only the still moments after placing are compared.
        g_steps.push_back(FirstUnknown("snapshot", "Get ball-in-hand, place the cue ball, wait until nothing moves. Press F6."));
        // First move compares against the snapshot value by value, so ask for a diagonal move.
        g_steps.push_back(NextScan("placed elsewhere", "Shoot (a foul is fine) to get ball-in-hand again. Place the cue ball far away DIAGONALLY "
                                                       "from before (along AND across the table). Wait until nothing moves, press F6.", ScanType::Changed));
        g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
        g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
        for (int i = 0; i < 2; ++i)
        {
            g_steps.push_back(Action("placed elsewhere", KeepPairChanged, "Shoot again (foul is fine), place the cue ball somewhere new, wait until nothing moves, press F6."));
            g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
            g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
        }
        // Last round also watches the roll frame by frame.
        g_steps.push_back(Action("start tracking", StartTracking, "Shoot again, and press F6 RIGHT AFTER the shot while the cue ball is rolling."));
        g_steps.push_back(Action("placed elsewhere", [] { StopTracking(); return KeepPairChanged(); },
                                 "When you get ball-in-hand, place it somewhere new, wait until nothing moves, press F6."));
        g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
        g_steps.push_back(NextScan("held", nullptr, ScanType::Unchanged, 300));
        // Cursor/hover positions also change on every placement; the ball doesn't move with the mouse.
        g_steps.push_back(NextScan("mouse moved, ball not", "WITHOUT picking the ball up, move the mouse around and aim somewhere else. Press F6.", ScanType::Unchanged));
        g_steps.push_back(Action("analyze", AnalyzeCue));
        break;

    case Kind::CueBall:
        g_channel = Channel::CueBall;
        g_steps.push_back(FirstUnknown("snapshot", "Set up a shot where the cue ball can roll into open space (practice mode is easiest). Nothing moving. Press F6."));
        g_steps.push_back(NextScan("rolling", "Shoot ONLY the cue ball, softly, so it hits nothing. Press F6 WHILE it is still rolling.", ScanType::Changed));
        g_steps.push_back(NextScan("stopped, moved since start", "Wait until the cue ball has completely stopped, then press F6.", ScanType::ChangedSinceSaved));
        g_steps.push_back(NextScan("still", nullptr, ScanType::Unchanged, 400));
        g_steps.push_back(NextScan("still", nullptr, ScanType::Unchanged, 400));
        g_steps.push_back(Action("remember position", [] { return scan::MarkSaved(); }));
        g_steps.push_back(NextScan("rolling #2", "Shoot the cue ball into open space again. Press F6 WHILE it is rolling.", ScanType::Changed));
        g_steps.push_back(Action("start tracking", StartTracking));
        g_steps.push_back(Action("stop tracking", StopTracking, "Wait until it has stopped, then press F6."));
        g_steps.push_back(NextScan("stopped #2", nullptr, ScanType::ChangedSinceSaved));
        g_steps.push_back(NextScan("still #2", nullptr, ScanType::Unchanged, 400));
        g_steps.push_back(Action("analyze", AnalyzeCue));
        break;

    case Kind::Aim:
        g_channel = Channel::Aim;
        g_steps.push_back(FirstUnknown("snapshot", "Aim somewhere and keep the mouse still (don't shoot). Press F6."));
        for (int i = 0; i < 2; ++i)
        {
            g_steps.push_back(NextScan("aim rotated", "Rotate your aim a bit (don't shoot), hold it still, press F6.", ScanType::Changed));
            g_steps.push_back(NextScan("aim held", nullptr, ScanType::Unchanged, 300));
            g_steps.push_back(NextScan("aim held", nullptr, ScanType::Unchanged, 300));
        }
        g_steps.push_back(Action("start tracking", StartTracking, "Press F6, then SLOWLY rotate your aim for about 2 seconds (don't shoot)."));
        g_steps.push_back(Action("stop tracking", StopTracking, "Stop rotating, hold still and press F6."));
        g_steps.push_back(NextScan("aim rotated", nullptr, ScanType::Changed));
        g_steps.push_back(NextScan("aim held", nullptr, ScanType::Unchanged, 300));
        g_steps.push_back(Action("analyze", AnalyzeAim));
        break;

    case Kind::Camera:
        g_channel = Channel::Camera;
        // Two frames (before/after a camera move) are compared against every candidate; the more
        // balls on screen, the clearer the answer.
        g_steps.push_back({ "capture before", "Aim so the cue ball AND several other balls are on screen. Nothing moving. Press F6.", 0,
                            [] { cam::RequestFrame(0); return true; }, false, [] { return !cam::FrameReady(0); } });
        g_steps.push_back({ "search", nullptr, 0,
                            [] {
                                const ImVec2 size = ImGui::GetIO().DisplaySize;
                                if (!cam::StartSearch(size.x, size.y))
                                    return SetStatus("Camera search couldn't start - find the cue ball and all balls first"), false;
                                return true;
                            },
                            false, [] { return cam::Busy(); } });
        g_steps.push_back(Action("check", [] {
            if (cam::Candidates().empty())
                return SetStatus("No camera matrix projects the balls onto the screen - see logs\\autofind_camera.log"), false;
            return true;
        }));
        g_steps.push_back({ "capture after", "Rotate your aim a little so the camera moves (keep several balls on screen), hold still, press F6.", 0,
                            [] { cam::RequestFrame(1); return true; }, false, [] { return !cam::FrameReady(1); } });
        g_steps.push_back(Action("re-check", [] {
            if (!cam::Recheck())
                return SetStatus("No candidate survived the camera move - see logs\\autofind_camera.log"), false;
            cam::StartLiveCheck();
            return true;
        }));
        g_steps.push_back(Action("liveness", [] {
            cam::StopLiveCheck();
            SetStatus("Camera found (%zu candidates). Rings should sit on the balls - if not, try another candidate.", cam::Candidates().size());
            return true;
        }, "Now SLOWLY rotate your aim for about 2 seconds, stop, then press F6."));
        break;

    case Kind::Balls:
        g_channel = Channel::Balls;
        g_steps.push_back(Action("stride search", AnalyzeStride, "Make sure the balls are on the table and nothing is moving. Press F6."));
        g_steps.push_back({ "pointer scan", nullptr, 0, StartPointerScan, true });
        g_steps.push_back(Action("pointer search", AnalyzePointers));
        g_steps.push_back(Action("decide", DecideBalls));
        break;
    }

    g_cur = 0;
    g_running = false;
    g_nextPressed = false;
    g_tracking = false;
    g_tracks.clear();
    g_stepStart = GetTickCount64();
    g_status[0] = '\0';
    g_active = true;
    logs::Write(g_channel, "=== %s started ===", Title());
}

void Cancel()
{
    if (!g_active) return;
    SetStatus("Cancelled at step %d/%d", StepIndex() + 1, StepCount());
    Stop();
}

void Next() { g_nextPressed = true; }

void Tick()
{
    TrackFrame();
    cam::TrackFrame();
    const bool focus = overlay::GameHasFocus();
    const bool f1 = KeyPressed(VK_F1) && focus;
    const bool f2 = KeyPressed(VK_F2) && focus;
    const bool f3 = KeyPressed(VK_F3) && focus;
    const bool f4 = KeyPressed(VK_F4) && focus;
    const bool f6 = KeyPressed(VK_F6) && focus;
    const bool f7 = KeyPressed(VK_F7) && focus;
    if (!g_active)
    {
        g_nextPressed = false;
        if (f1) Start(Kind::CuePlace);
        else if (f2) Start(Kind::Aim);
        else if (f3) Start(Kind::Balls);
        else if (f4) Start(Kind::Camera);
        return;
    }
    if (f7)
    {
        Cancel();
        return;
    }
    if (f6) g_nextPressed = true;

    Step& s = g_steps[g_cur];
    if (!g_running)
    {
        if (s.prompt && !g_nextPressed) return;
        if (GetTickCount64() - g_stepStart < static_cast<ULONGLONG>(s.delayMs)) return;
        if (scan::Busy()) return;
        g_nextPressed = false;
        logs::Write(g_channel, "step %zu/%zu '%s' running", g_cur + 1, g_steps.size(), s.name);
        if (!s.run())
        {
            Fail(s);
            return;
        }
        g_running = true;
        return;
    }

    if (s.wait && s.wait()) return;
    if (s.scans)
    {
        if (scan::Busy()) return;
        if (scan::LastError()[0])
        {
            Fail(s);
            return;
        }
        logs::Write(g_channel, "step %zu/%zu '%s' -> %zu candidates", g_cur + 1, g_steps.size(), s.name, scan::ResultCount());
        if (scan::ResultCount() == 0)
        {
            SetStatus("No candidates left after '%s'. Usually something moved when it should have been still (or the other way round). Try again.", s.name);
            Stop();
            return;
        }
    }

    g_running = false;
    g_nextPressed = false;
    g_stepStart = GetTickCount64();
    if (++g_cur == g_steps.size())
        Finish();
}

bool Active() { return g_active; }

const char* Title()
{
    switch (g_kind)
    {
    case Kind::CuePlace: return "Find cue ball (placing)";
    case Kind::CueBall:  return "Find cue ball (shot)";
    case Kind::Aim:     return "Find aim";
    case Kind::Balls:   return "Find all balls";
    case Kind::Camera:  return "Find camera";
    }
    return "";
}

const char* Prompt()
{
    if (!g_active || g_running || !g_steps[g_cur].prompt) return "";
    return g_steps[g_cur].prompt;
}

const char* Status() { return g_status; }
int         StepIndex() { return static_cast<int>(g_cur); }
int         StepCount() { return static_cast<int>(g_steps.size()); }
bool        WaitingForPlayer() { return g_active && !g_running && g_steps[g_cur].prompt; }

const Found&                  GetFound() { return g_found; }
const std::vector<Candidate>& CueCandidates() { return g_cueCands; }
const std::vector<Candidate>& AimCandidates() { return g_aimCands; }

void UseCue(const Candidate& c)
{
    g_found.cue = c.address;
    g_found.cueSecond = c.second ? c.second : 4;
    g_found.ballCount = 0;  // the ball array was found relative to the old cue ball
    g_found.ballObjects.clear();
    logs::Write(Channel::CueBall, "Using cue ball %s (2nd at +%d)", scan::FormatAddress(c.address).c_str(), g_found.cueSecond);
}

void UseAim(const Candidate& c)
{
    g_found.aim = c.address;
    g_found.aimKind = c.aimKind;
    logs::Write(Channel::Aim, "Using aim %s (%s)", scan::FormatAddress(c.address).c_str(), AimKindName(c.aimKind));
}

bool ReadCue(float& a, float& b)
{
    return g_found.cue && ReadF(g_found.cue, a) && ReadF(g_found.cue + g_found.cueSecond, b);
}

bool ReadAim(float& a, float& b)
{
    b = 0;
    if (!g_found.aim || !ReadF(g_found.aim, a)) return false;
    switch (g_found.aimKind)
    {
    case AimKind::Vec2:  return ReadF(g_found.aim + 4, b);
    case AimKind::VecXZ:
    case AimKind::Vec3:  return ReadF(g_found.aim + 8, b);
    default:             return true;
    }
}

Found& MutableFound() { return g_found; }

static uintptr_t BallPosAddress(int index);
uintptr_t BallPositionAddress(int index) { return BallPosAddress(index); }

static uintptr_t BallPosAddress(int index)
{
    const Found& f = g_found;
    if (index < 0 || index >= f.ballCount) return 0;
    if (!f.ballObjects.empty())
        return static_cast<size_t>(index) < f.ballObjects.size() ? f.ballObjects[index] + f.objPosOffset : 0;
    if (!f.ballPtrArray) return f.ballBase + index * f.ballStride;
    uint64_t obj = 0;
    if (!scan::ReadBytes(f.ballPtrArray + index * 8, &obj, sizeof(obj)) || !obj) return 0;
    return obj + f.ballPosOffset;
}

bool ReadBall(int index, float& a, float& b)
{
    const uintptr_t pos = BallPosAddress(index);
    return pos && ReadF(pos, a) && ReadF(pos + g_found.cueSecond, b);
}

std::vector<TableBall> TableBalls()
{
    std::vector<TableBall> balls;
    const Found& f = g_found;
    const bool yUp = f.cueSecond == 8;  // x at +0, height at +4, z at +8

    TableBall cue;
    if (!ReadCue(cue.x, cue.z) || !Plausible(cue.x) || !Plausible(cue.z)) return balls;
    if (yUp) ReadF(f.cue + 4, cue.y);
    cue.cue = true;
    cue.index = f.ballCount ? f.cueIndex : -1;
    balls.push_back(cue);

    for (int i = 0; i < f.ballCount; ++i)
    {
        if (i == f.cueIndex) continue;
        TableBall b;
        b.index = i;
        if (!ReadBall(i, b.x, b.z) || !Plausible(b.x) || !Plausible(b.z)) continue;
        if (b.x == 0.0f && b.z == 0.0f) continue;  // objects parked exactly at the origin aren't balls in play
        if (yUp) ReadF(BallPosAddress(i) + 4, b.y);
        // The array can reference the same ball more than once (seen in the real game: 3 per ball).
        const bool dup = std::any_of(balls.begin(), balls.end(), [&](const TableBall& o) {
            return std::fabs(o.x - b.x) < 1e-5f && std::fabs(o.z - b.z) < 1e-5f;
        });
        if (!dup) balls.push_back(b);
    }

    // Pocketed/parked balls sit far from the rest: further from the median position than
    // 3x the typical distance counts as off the table.
    if (balls.size() >= 4)
    {
        std::vector<float> xs, zs;
        for (const TableBall& b : balls) { xs.push_back(b.x); zs.push_back(b.z); }
        std::nth_element(xs.begin(), xs.begin() + xs.size() / 2, xs.end());
        std::nth_element(zs.begin(), zs.begin() + zs.size() / 2, zs.end());
        const float mx = xs[xs.size() / 2], mz = zs[zs.size() / 2];
        auto dist = [&](const TableBall& b) { return std::hypot(b.x - mx, b.z - mz); };
        std::vector<float> ds;
        for (const TableBall& b : balls) ds.push_back(dist(b));
        std::nth_element(ds.begin(), ds.begin() + ds.size() / 2, ds.end());
        const float typical = std::max(ds[ds.size() / 2], 1e-3f);
        balls.erase(std::remove_if(balls.begin() + 1, balls.end(), [&](const TableBall& b) { return dist(b) > 3 * typical; }),
                    balls.end());
    }
    return balls;
}

const char* AimKindName(AimKind k)
{
    switch (k)
    {
    case AimKind::Vec2:    return "vec2";
    case AimKind::VecXZ:   return "vec x/z";
    case AimKind::Vec3:    return "vec3";
    case AimKind::Radians: return "radians";
    case AimKind::Degrees: return "degrees";
    default:               return "-";
    }
}

std::string AimText()
{
    float a = 0, b = 0;
    if (!ReadAim(a, b)) return "??";
    switch (g_found.aimKind)
    {
    case AimKind::Radians: return Fmt("%.4f rad (%.1f deg)", a, a * 57.29578f);
    case AimKind::Degrees: return Fmt("%.2f deg", a);
    default:               return Fmt("(%.4f, %.4f)  %.1f deg", a, b, std::atan2(b, a) * 57.29578f);
    }
}

void WriteReport()
{
    const std::string path = logs::Path("found_values.txt");
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") || !f) return;

    SYSTEMTIME t;
    GetLocalTime(&t);
    char exe[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    fprintf(f, "Pool Trainer - found values  %04d-%02d-%02d %02d:%02d:%02d\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    fprintf(f, "Game: %s (base %p)\n\n", exe, GetModuleHandleW(nullptr));

    const Found& fd = g_found;
    if (fd.cue)
        fprintf(f, "Cue ball   %s (%llX)  2nd coord at +%d  now (%s)\n", scan::FormatAddress(fd.cue).c_str(),
                static_cast<unsigned long long>(fd.cue), fd.cueSecond, Pair(fd.cue, fd.cueSecond).c_str());
    if (fd.cue)
        fprintf(f, "Ball radius %s\n", fd.ballRadius > 0 ? Fmt("%.5g (from the bounding box)", fd.ballRadius).c_str() : "unknown");
    else
        fprintf(f, "Cue ball   not found\n");

    if (fd.aim)
        fprintf(f, "Aim        %s (%llX)  %s  now %s\n", scan::FormatAddress(fd.aim).c_str(),
                static_cast<unsigned long long>(fd.aim), AimKindName(fd.aimKind), AimText().c_str());
    else
        fprintf(f, "Aim        not found\n");

    if (fd.ballCount)
    {
        if (fd.ballPtrArray)
            fprintf(f, "Balls      pointer array at %s (%llX), position at object+0x%llX, %d balls, cue is #%d\n",
                    scan::FormatAddress(fd.ballPtrArray).c_str(), static_cast<unsigned long long>(fd.ballPtrArray),
                    static_cast<unsigned long long>(fd.ballPosOffset), fd.ballCount, fd.cueIndex);
        else
            fprintf(f, "Balls      ball 0 at %s (%llX), stride 0x%zX, %d balls, cue is #%d\n", scan::FormatAddress(fd.ballBase).c_str(),
                    static_cast<unsigned long long>(fd.ballBase), fd.ballStride, fd.ballCount, fd.cueIndex);
        for (int i = 0; i < fd.ballCount; ++i)
        {
            float x = 0, y = 0;
            if (ReadBall(i, x, y)) fprintf(f, "  ball %2d: %.5g, %.5g\n", i, x, y);
            else                   fprintf(f, "  ball %2d: ??\n", i);
        }
    }
    else
    {
        fprintf(f, "Balls      not found\n");
    }

    fprintf(f, "\nTop cue ball candidates:\n");
    for (size_t i = 0; i < std::min<size_t>(g_cueCands.size(), 10); ++i)
        fprintf(f, "  #%zu score %d  %s  (%s)  %s\n", i, g_cueCands[i].score, scan::FormatAddress(g_cueCands[i].address).c_str(),
                Pair(g_cueCands[i].address, g_cueCands[i].second).c_str(), g_cueCands[i].note.c_str());
    fprintf(f, "\nTop aim candidates:\n");
    for (size_t i = 0; i < std::min<size_t>(g_aimCands.size(), 10); ++i)
        fprintf(f, "  #%zu score %d  %s  %s  (%s)  %s\n", i, g_aimCands[i].score, scan::FormatAddress(g_aimCands[i].address).c_str(),
                AimKindName(g_aimCands[i].aimKind), Pair(g_aimCands[i].address, g_aimCands[i].second).c_str(), g_aimCands[i].note.c_str());
    fclose(f);
    Log("Wrote %s", path.c_str());
}
}  // namespace autofind
