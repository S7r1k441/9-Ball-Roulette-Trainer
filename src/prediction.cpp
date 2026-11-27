#include <Windows.h>
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

#include "autofind.h"
#include "camera.h"
#include "gl_hook.h"
#include "godot.h"
#include "log.h"
#include "prediction.h"

namespace predict
{
namespace
{
    struct V2
    {
        float x = 0, y = 0;
        V2 operator+(V2 o) const { return { x + o.x, y + o.y }; }
        V2 operator-(V2 o) const { return { x - o.x, y - o.y }; }
        V2 operator*(float s) const { return { x * s, y * s }; }
    };
    float Dot(V2 a, V2 b) { return a.x * b.x + a.y * b.y; }
    float Len(V2 a) { return std::sqrt(Dot(a, a)); }
    V2    Norm(V2 a) { const float l = Len(a); return l > 1e-9f ? a * (1.0f / l) : V2{}; }

    struct Ball
    {
        V2   pos;
        bool cue = false;
        int  index = -1;        // index in the game's ball array (-1 = cue ball read directly)
    };

    struct Segment { V2 a, b; };

    struct Shot
    {
        bool                 valid = false;
        std::vector<Segment> cuePath;      // up to the contact
        bool                 hit = false;
        int                  target = -1;  // index into balls
        V2                   ghost;
        V2                   objDir, cueDir;
        std::vector<Segment> objectPath;
        std::vector<Segment> cueAfter;     // cue ball after contact (90-degree rule, no spin)
        int                  cuePocket = -1;    // cue ball goes in before hitting anything (scratch)
        int                  objPocket = -1;    // object ball goes in
        int                  afterPocket = -1;  // cue ball goes in after the contact
        bool                 haveLanding = false;  // jump shot: where the cue ball comes down
        V2                   landing;
        V2                   inDir;                // cue ball direction at the contact
        float                spinSide = 0, spinVert = 0;
        V2                   rawAim;               // aim before the squirt correction
        // combination: each further ball knocked on by the object ball
        struct Leg { std::vector<Segment> path; int ball = -1; int pocket = -1; V2 ghost; };
        std::vector<Leg>     combo;
    };

    struct Pocket
    {
        V2    p;
        float r = 0;  // capture radius for a ball centre
    };

    // Settings
    bool  g_overlay = true;
    bool  g_world = true;    // draw on the real table once the camera is found (F10)
    bool  g_markers = true;  // rings on every ball, to check the camera lines up
    bool  g_learnBounds = true;
    bool  g_autoRadius = true;
    bool  g_reverseAim = false;
    bool  g_swapAxes = false;
    bool  g_flipH = false;
    bool  g_flipV = false;
    int   g_cueBounces = 3;
    int   g_objectBounces = 2;
    float g_radius = 0.028575f;
    float g_limX[2] = {}, g_limY[2] = {};  // min/max of ball centres (= cushion contact)
    bool  g_guessShape = true;              // widen the short side to a 2:1 table until it's learned
    float g_effX[2] = {}, g_effY[2] = {};   // limits actually used
    bool  g_haveBounds = false;
    float g_minPair = INFINITY;  // smallest distance seen between two balls (touching in the rack = 2r)

    std::vector<Ball> g_balls;
    Shot              g_shot;

    // Cushions measured from real bounces. Sides: 0 = min x, 1 = max x, 2 = min z, 3 = max z.
    bool               g_measureCushions = true;
    std::vector<float> g_bounceAt[4];
    std::vector<float> g_eSamples;       // cushion restitution (normal component kept after a bounce)
    float              g_cushion[4] = { NAN, NAN, NAN, NAN };
    float              g_restitution = 1.0f;

    struct Hist
    {
        V2  p[4];
        int n = 0;
    };
    std::unordered_map<int, Hist> g_hist;      // last positions per ball (array index; cue = -1)
    std::unordered_map<int, V2>   g_lastSeen;  // for pocket learning
    std::vector<V2>               g_pocketEntries;
    std::vector<Pocket>           g_pockets;

    float Median(std::vector<float> v)
    {
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    }

    float g_height = 0;  // ball centre height (y-up games), for drawing on the real table

    // Shots: while anything rolls, the prediction is meaningless and the camera may follow the ball
    // instead of the aim (so it must not be used to calibrate the aim).
    bool                          g_hideWhileRolling = true;
    ULONGLONG                     g_lastMove = 0;
    std::unordered_map<int, V2>   g_prevPos;

    bool BallsAtRest() { return GetTickCount64() - g_lastMove > 400; }

    // Engine reader (Godot) first, Auto-Find values as the fallback.
    bool g_useEngine = true;
    bool g_locked = false;           // another human is in the match
    bool EngineBalls() { return g_useEngine && gd::Ready() && gd::Get().balls; }
    bool EngineCamera() { return g_useEngine && gd::Ready() && gd::Get().camera; }

    // "ball9" -> 9, cue -> -1; stable across frames even when balls leave the table.
    int EngineIndex(const gd::Ball& b, size_t pos)
    {
        if (b.cue) return -1;
        int n = 0;
        bool digits = false;
        for (char c : b.name)
            if (c >= '0' && c <= '9') n = n * 10 + (c - '0'), digits = true;
        return digits ? n : 100 + static_cast<int>(pos);
    }

    void ReadBalls()
    {
        g_balls.clear();
        if (EngineBalls())
        {
            const gd::Snapshot& s = gd::Get();
            for (size_t i = 0; i < s.list.size(); ++i)
            {
                const gd::Ball& b = s.list[i];
                if (!b.onTable && !b.cue) continue;  // off-table balls are parked far away
                g_balls.push_back({ { b.x, b.z }, b.cue, EngineIndex(b, i) });
            }
            g_height = s.list.empty() ? 0.0f : s.list[0].y;
        }
        else
        {
            const std::vector<autofind::TableBall> balls = autofind::TableBalls();
            for (const autofind::TableBall& t : balls)
                g_balls.push_back({ { t.x, t.z }, t.cue, t.index });
            g_height = balls.empty() ? 0.0f : balls[0].y;
        }

        std::unordered_map<int, V2> now;
        for (const Ball& b : g_balls)
        {
            const int key = b.cue ? -1 : b.index;
            auto it = g_prevPos.find(key);
            if (it != g_prevPos.end() && Len(b.pos - it->second) > 1e-5f) g_lastMove = GetTickCount64();
            now[key] = b.pos;
        }
        g_prevPos = std::move(now);
    }

    // The aim value can map to the table's x/z in any of 8 ways (e.g. a Godot Vector2 storing (z, x)
    // or a flipped axis). bit 0 = swap, bit 1 = negate first, bit 2 = negate second.
    int       g_aimMap = 0;
    bool      g_autoAimMap = true;
    bool      g_aimFromCamera = false;
    float     g_mapErr[8] = {};
    int       g_mapSamples = 0;
    bool      g_mapLocked = false;      // a mapping was adopted; switching away needs strong evidence
    int       g_samplesSinceSwitch = 0;
    uintptr_t g_mapAimAddr = 0;
    char      g_mapStatus[160] = "";

    V2 ApplyMap(V2 v, int m)
    {
        if (m & 1) std::swap(v.x, v.y);
        if (m & 2) v.x = -v.x;
        if (m & 4) v.y = -v.y;
        return v;
    }

    const char* MapName(int m)
    {
        static const char* names[] = { "x, z", "z, x", "-x, z", "-z, x", "x, -z", "z, -x", "-x, -z", "-z, -x" };
        return names[m & 7];
    }

    bool RawAim(V2& d)
    {
        float a = 0, b = 0;
        if (!autofind::ReadAim(a, b)) return false;
        switch (autofind::GetFound().aimKind)
        {
        case autofind::AimKind::Radians: d = { std::cos(a), std::sin(a) }; break;
        case autofind::AimKind::Degrees: d = { std::cos(a * 0.0174533f), std::sin(a * 0.0174533f) }; break;
        default:                         d = { a, b }; break;
        }
        d = Norm(d);
        return Len(d) > 0.5f;
    }

    // In this game the camera sits behind the cue, so its forward direction is the aim.
    bool CameraAim(V2& d)
    {
        float x, y, z;
        if (!cam::Forward(x, y, z)) return false;
        d = Norm(V2{ x, z });
        return Len(d) > 0.5f;
    }

    bool AimDirection(V2& d)
    {
        if (g_useEngine && gd::Ready() && gd::Get().aim)
        {
            d = { gd::Get().aimX, gd::Get().aimZ };
            if (g_reverseAim) d = d * -1.0f;
            return true;
        }
        if (!(g_aimFromCamera && CameraAim(d)))
        {
            if (RawAim(d)) d = ApplyMap(d, g_aimMap);
            else if (!CameraAim(d)) return false;  // no aim value (yet): the camera looks where you aim
        }
        if (g_reverseAim) d = d * -1.0f;
        return true;
    }

    // While the camera turns, compare the aim value (under all 8 mappings) with the camera's forward
    // direction and switch to the mapping that keeps matching.
    void CalibrateAim()
    {
        const uintptr_t aimAddr = autofind::GetFound().aim;
        if (aimAddr != g_mapAimAddr)  // new aim found: start over
        {
            g_mapAimAddr = aimAddr;
            g_mapSamples = 0;
            g_mapStatus[0] = '\0';
        }
        if (!g_autoAimMap || g_aimFromCamera) return;
        if (!BallsAtRest()) return;  // the camera may be following a rolling ball, not the aim

        V2 raw, fwd;
        if (!RawAim(raw) || !CameraAim(fwd)) return;
        static V2 lastFwd;
        if (g_mapSamples > 0 && Len(fwd - lastFwd) < 1e-4f) return;  // learn only while the camera turns
        lastFwd = fwd;

        for (int m = 0; m < 8; ++m)
        {
            const float ang = std::acos(std::clamp(Dot(ApplyMap(raw, m), fwd), -1.0f, 1.0f)) * 57.29578f;
            g_mapErr[m] = g_mapSamples == 0 ? ang : 0.9f * g_mapErr[m] + 0.1f * ang;
        }
        ++g_mapSamples;
        ++g_samplesSinceSwitch;
        if (g_mapSamples < 20) return;

        int best = 0, second = -1;
        for (int m = 1; m < 8; ++m)
            if (g_mapErr[m] < g_mapErr[best]) best = m;
        for (int m = 0; m < 8; ++m)
            if (m != best && (second < 0 || g_mapErr[m] < g_mapErr[second])) second = m;

        // First adoption needs a clear winner; once locked, switching needs a long run where another
        // mapping is far better (one odd stretch, e.g. a camera cut, must not flip it).
        const bool adopt = !g_mapLocked ? g_mapErr[best] < 15 && g_mapErr[second] > g_mapErr[best] + 20
                                        : best == g_aimMap || (g_samplesSinceSwitch >= 80 && g_mapErr[best] < 8 &&
                                                               g_mapErr[g_aimMap] > g_mapErr[best] + 20);
        if (adopt)
        {
            if (g_aimMap != best)
            {
                Log("Aim mapping calibrated against the camera: (%s), avg error %.1f deg", MapName(best), g_mapErr[best]);
                g_reverseAim = false;
                g_samplesSinceSwitch = 0;
            }
            g_mapLocked = true;
            g_aimMap = best;
            snprintf(g_mapStatus, sizeof(g_mapStatus), "matched the camera: (%s), avg error %.1f deg", MapName(best), g_mapErr[best]);
        }
        else if (!g_mapLocked)
        {
            snprintf(g_mapStatus, sizeof(g_mapStatus), "no clear match yet (best %s %.0f deg) - turn your aim", MapName(best), g_mapErr[best]);
        }
    }

    // Real cushion hits all land on (almost) the same line; stray ball-ball hits scatter. Take the
    // value with the most other samples within a quarter ball radius (ties: the more outward one).
    float CushionEstimate(const std::vector<float>& v, bool maxSide)
    {
        const float tol = std::max(g_radius * 0.25f, 1e-4f);
        float best = v[0];
        int bestCount = -1;
        for (float a : v)
        {
            int n = 0;
            for (float b : v) n += std::fabs(a - b) <= tol ? 1 : 0;
            if (n > bestCount || (n == bestCount && (maxSide ? a > best : a < best))) bestCount = n, best = a;
        }
        return best;
    }

    // Watches every ball's last four positions. A cushion hit flips one velocity component while the
    // other keeps its sign and roughly its size; the furthest point there is the cushion line for ball
    // centres. The normal/tangential speed ratios before and after give the cushion's restitution.
    // Pockets: a ball that vanishes from the table near an edge went into a pocket there.
    void MeasureBounces()
    {
        if (!g_measureCushions) return;
        const float eps = std::max(1e-5f, g_radius * 1e-3f);
        std::unordered_map<int, V2> seen;
        for (const Ball& b : g_balls)
        {
            const int key = b.cue ? -1 : b.index;
            seen[key] = b.pos;
            Hist& h = g_hist[key];
            if (h.n > 0 && Len(b.pos - h.p[h.n - 1]) < eps) continue;  // didn't move this frame
            if (h.n == 4)
            {
                for (int i = 0; i < 3; ++i) h.p[i] = h.p[i + 1];
                h.n = 3;
            }
            h.p[h.n++] = b.pos;
            if (h.n < 4) continue;

            const V2 da = h.p[1] - h.p[0], dc = h.p[3] - h.p[2];  // before / after (the middle step may hold the hit)
            // A jump of many ball widths in one frame is a teleport (re-rack, parking a potted ball), not rolling.
            if (Len(da) > 10 * g_radius || Len(dc) > 10 * g_radius || Len(h.p[2] - h.p[1]) > 10 * g_radius)
            {
                h.n = 0;
                continue;
            }
            for (int axis = 0; axis < 2; ++axis)
            {
                const float a = axis ? da.y : da.x, c = axis ? dc.y : dc.x;     // normal component
                const float at = axis ? da.x : da.y, ct = axis ? dc.x : dc.y;   // tangential component
                if (!(a * c < 0) || std::fabs(a) < eps || std::fabs(c) < eps) continue;
                const bool headOn = std::fabs(at) < 0.15f * std::fabs(a) && std::fabs(ct) < 0.15f * std::fabs(c);
                if (!headOn)
                {
                    if (at * ct <= 0) continue;
                    const float ratio = std::fabs(ct) / std::fabs(at);
                    if (ratio < 0.5f || ratio > 1.5f) continue;  // a ball-ball hit changes both
                }
                const float v1 = axis ? h.p[1].y : h.p[1].x, v2 = axis ? h.p[2].y : h.p[2].x;
                const float contact = a > 0 ? std::max(v1, v2) : std::min(v1, v2);
                const int side = axis * 2 + (a > 0 ? 1 : 0);
                // Ball-ball hits can still slip through. A cushion hit is near the outside, on its own side.
                if (g_haveBounds)
                {
                    const float lo = axis ? g_limY[0] : g_limX[0], hi = axis ? g_limY[1] : g_limX[1];
                    const float mid = (lo + hi) * 0.5f, half = (hi - lo) * 0.5f;
                    const float out = (side & 1) ? contact - mid : mid - contact;
                    if (half > 0 && out < 0.75f * half) continue;
                    // ...and never beyond where on-table balls have actually been.
                    if ((side & 1) ? contact > hi + 2 * g_radius : contact < lo - 2 * g_radius) continue;
                }
                g_bounceAt[side].push_back(contact);
                if (!headOn)
                {
                    // A cushion can't give back more speed than came in; > 1.05 is a mis-detection.
                    const float e = (std::fabs(c) / std::fabs(a)) / (std::fabs(ct) / std::fabs(at));
                    if (e >= 0.3f && e <= 1.05f) g_eSamples.push_back(e);
                }
                if (g_bounceAt[side].size() <= 3)
                    Log("Cushion bounce: side %d at %.4f (ball %d)%s", side, contact, key, headOn ? " head-on" : "");
                h.n = 0;
                break;
            }
        }

        // A pocketed ball vanishes near the edge of the table. Many balls vanishing at once is a re-rack
        // (all balls recreated), not pockets.
        std::vector<V2> vanished;
        for (const auto& [key, last] : g_lastSeen)
            if (key >= 0 && !seen.count(key)) vanished.push_back(last);
        if (vanished.size() <= 2 && g_haveBounds)
            for (const V2& p : vanished)
            {
                const float edge = std::min({ p.x - g_effX[0], g_effX[1] - p.x, p.y - g_effY[0], g_effY[1] - p.y });
                if (edge < 4 * g_radius && g_pocketEntries.size() < 200) g_pocketEntries.push_back(p);
            }
        g_lastSeen = std::move(seen);

        for (int s = 0; s < 4; ++s)
            if (!g_bounceAt[s].empty()) g_cushion[s] = CushionEstimate(g_bounceAt[s], s & 1);
        if (!g_eSamples.empty()) g_restitution = Median(g_eSamples);
    }

    // Corner pockets at the cushion-line corners, middle pockets on the long sides; moved to where
    // balls were actually seen disappearing, when there's data.
    void UpdatePockets()
    {
        g_pockets.clear();
        const float x0 = g_effX[0], x1 = g_effX[1], y0 = g_effY[0], y1 = g_effY[1], r = g_radius;
        std::vector<V2> centres = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y1 } };
        if (x1 - x0 >= y1 - y0)
        {
            centres.push_back({ (x0 + x1) * 0.5f, y0 - r * 0.6f });
            centres.push_back({ (x0 + x1) * 0.5f, y1 + r * 0.6f });
        }
        else
        {
            centres.push_back({ x0 - r * 0.6f, (y0 + y1) * 0.5f });
            centres.push_back({ x1 + r * 0.6f, (y0 + y1) * 0.5f });
        }
        for (const V2& c : centres)
        {
            V2 sum{};
            int n = 0;
            for (const V2& e : g_pocketEntries)
                if (Len(e - c) < 6 * r) sum = sum + e, ++n;
            g_pockets.push_back({ n ? sum * (1.0f / n) : c, 1.8f * r });
        }
    }

    void Learn()
    {
        for (size_t i = 0; i < g_balls.size(); ++i)
        {
            const V2 p = g_balls[i].pos;
            if (!g_haveBounds)
            {
                g_limX[0] = g_limX[1] = p.x;
                g_limY[0] = g_limY[1] = p.y;
                g_haveBounds = true;
            }
            if (g_learnBounds)
            {
                g_limX[0] = std::min(g_limX[0], p.x); g_limX[1] = std::max(g_limX[1], p.x);
                g_limY[0] = std::min(g_limY[0], p.y); g_limY[1] = std::max(g_limY[1], p.y);
            }
            for (size_t j = i + 1; j < g_balls.size(); ++j)
            {
                const float d = Len(g_balls[j].pos - p);
                if (d > 1e-6f) g_minPair = std::min(g_minPair, d);
            }
        }
        // Prefer the radius read from the game; half the closest pair is only exact while balls touch.
        if (g_autoRadius)
        {
            if (EngineBalls() && gd::Get().radius > 0) g_radius = gd::Get().radius;
            else if (autofind::GetFound().ballRadius > 0) g_radius = autofind::GetFound().ballRadius;
            else if (std::isfinite(g_minPair)) g_radius = g_minPair * 0.5f;
        }

        g_effX[0] = g_limX[0]; g_effX[1] = g_limX[1];
        g_effY[0] = g_limY[0]; g_effY[1] = g_limY[1];
        if (g_guessShape)
        {
            const float sx = g_effX[1] - g_effX[0], sy = g_effY[1] - g_effY[0];
            float* shortLim = sx >= sy ? g_effY : g_effX;
            const float need = std::max(sx, sy) * 0.5f;
            if (shortLim[1] - shortLim[0] < need)
            {
                const float mid = (shortLim[0] + shortLim[1]) * 0.5f;
                shortLim[0] = mid - need * 0.5f;
                shortLim[1] = mid + need * 0.5f;
            }
        }
        // Sanity for measured cushions (e.g. a bad value saved by an older version): a pool table's long
        // side is about twice the short one, so a side that makes one axis more than 2.6x the other is
        // junk; drop the one further from the balls.
        if (!g_balls.empty())
        {
            V2 centre{};
            for (const Ball& b : g_balls) centre = centre + b.pos;
            centre = centre * (1.0f / g_balls.size());
            for (int axis = 0; axis < 2; ++axis)
            {
                const int lo = axis * 2, hi = lo + 1, olo = (1 - axis) * 2, ohi = olo + 1;
                if (!std::isfinite(g_cushion[lo]) || !std::isfinite(g_cushion[hi]) ||
                    !std::isfinite(g_cushion[olo]) || !std::isfinite(g_cushion[ohi]))
                    continue;
                const float span = g_cushion[hi] - g_cushion[lo], other = g_cushion[ohi] - g_cushion[olo];
                if (other <= 0 || span <= 2.6f * other) continue;
                const float c = axis ? centre.y : centre.x;
                const int bad = (c - g_cushion[lo]) > (g_cushion[hi] - c) ? lo : hi;
                Log("Dropping cushion side %d (%.3f): makes the table %.1fx longer than wide", bad, g_cushion[bad], span / other);
                g_bounceAt[bad].clear();
                g_cushion[bad] = NAN;
            }
        }
        if (g_restitution > 1.05f)  // from older versions that allowed it
        {
            g_eSamples.clear();
            g_restitution = 1.0f;
        }

        // Measured cushions win over anything learned or guessed.
        if (std::isfinite(g_cushion[0])) g_effX[0] = g_cushion[0];
        if (std::isfinite(g_cushion[1])) g_effX[1] = g_cushion[1];
        if (std::isfinite(g_cushion[2])) g_effY[0] = g_cushion[2];
        if (std::isfinite(g_cushion[3])) g_effY[1] = g_cushion[3];
        UpdatePockets();
    }

    // Distance along d from p to the cushion limit, and the cushion normal.
    // ---- Exact table from the engine -----------------------------------------------------------
    // The Bumper mesh is sliced at several heights across the ball; each slice segment becomes a
    // capsule whose radius is the ball's cross-section at that height. Ball centre vs capsules =
    // sphere vs mesh, so rails, rounded noses and pocket jaws all come out exact.
    struct Capsule { V2 a, b; float r; };
    std::vector<Capsule> g_caps;
    bool     g_exactTable = false;
    bool     g_useExactTable = true;
    uint64_t g_capsTable = 0;
    float    g_capsY = NAN, g_capsR = 0;

    float RayCapsule(V2 p, V2 d, const Capsule& c, V2& normal);

    void BuildExactTable()
    {
        const gd::Table& t = gd::GetTable();
        g_exactTable = g_useExactTable && EngineBalls() && t.valid;
        if (!g_exactTable) return;
        if (t.id != g_capsTable || std::fabs(g_height - g_capsY) > 1e-3f || g_radius != g_capsR)
        {
            g_caps.clear();
            const float r = g_radius;
            for (int k = -3; k <= 3; ++k)
            {
                const float dy = r * k / 3.5f;
                const float rr = std::sqrt(r * r - dy * dy);
                const float y0 = g_height + dy;
                for (size_t i = 0; i + 8 < t.tris.size(); i += 9)
                {
                    const float* v = &t.tris[i];
                    V2 pts[3];
                    int n = 0;
                    for (int e = 0; e < 3 && n < 3; ++e)
                    {
                        const float* a = v + e * 3;
                        const float* b = v + ((e + 1) % 3) * 3;
                        const float da = a[1] - y0, db = b[1] - y0;
                        if ((da < 0) == (db < 0)) continue;  // edge doesn't cross the plane
                        const float s = da / (da - db);
                        pts[n++] = { a[0] + (b[0] - a[0]) * s, a[2] + (b[2] - a[2]) * s };
                    }
                    if (n >= 2) g_caps.push_back({ pts[0], pts[1], rr });
                }
            }
            g_capsTable = t.id;
            g_capsY = g_height;
            g_capsR = g_radius;
            Log("Exact table: %zu cushion capsules from %zu bumper triangles, %zu pockets", g_caps.size(), t.tris.size() / 9, t.pockets.size());
            g_exactTable = true;
            // sanity: where a ball rolled from the middle meets each rail
            V2 c{};
            for (const gd::TablePocket& p : t.pockets) c = c + V2{ p.x, p.z };
            c = c * (1.0f / t.pockets.size());
            for (V2 d : { V2{ 1, 0 }, V2{ -1, 0 }, V2{ 0, 1 }, V2{ 0, -1 }, Norm(V2{ 1, 1 }) })
            {
                V2 n;
                float tc = INFINITY;
                for (const Capsule& cap : g_caps) { V2 nn; const float t2 = RayCapsule(c, d, cap, nn); if (t2 < tc) tc = t2, n = nn; }
                const V2 q = c + d * tc;
                Log("Exact table: from (%.3f, %.3f) dir (%.2f, %.2f) -> rail contact at (%.4f, %.4f), normal (%.3f, %.3f)", c.x, c.y, d.x, d.y,
                    q.x, q.y, n.x, n.y);
            }
        }
        g_pockets.clear();
        float x0 = INFINITY, x1 = -INFINITY, z0 = INFINITY, z1 = -INFINITY;
        for (const gd::TablePocket& p : t.pockets)
        {
            g_pockets.push_back({ { p.x, p.z }, p.r });
            x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
            z0 = std::min(z0, p.z); z1 = std::max(z1, p.z);
        }
        // the playing area for the minimap: corner pockets bound it
        g_effX[0] = x0; g_effX[1] = x1; g_effY[0] = z0; g_effY[1] = z1;
        g_haveBounds = true;
    }

    // First contact of a ball centre moving from p along unit d with a capsule (from outside only).
    float RayCapsule(V2 p, V2 d, const Capsule& c, V2& normal)
    {
        float best = INFINITY;
        const V2 ab = c.b - c.a;
        const float L = Len(ab);
        if (L > 1e-7f)
        {
            const V2 u = ab * (1.0f / L);
            for (float s : { 1.0f, -1.0f })
            {
                const V2 n = V2{ -u.y, u.x } * s;
                const float denom = Dot(d, n);
                if (denom >= -1e-9f) continue;  // moving away from (or along) this face
                const float t = Dot(c.a + n * c.r - p, n) / denom;
                if (t < -1e-5f || t >= best) continue;
                const float along = Dot(p + d * t - c.a, u);
                if (along < 0 || along > L) continue;
                best = std::max(t, 0.0f);
                normal = n;
            }
        }
        for (const V2& e : { c.a, c.b })
        {
            const V2 m = p - e;
            const float b = Dot(m, d), cc = Dot(m, m) - c.r * c.r;
            if (cc < 0 || b >= 0) continue;  // inside, or moving away
            const float disc = b * b - cc;
            if (disc < 0) continue;
            const float t = -b - std::sqrt(disc);
            if (t >= 0 && t < best)
            {
                best = t;
                normal = Norm(p + d * t - e);
            }
        }
        return best;
    }

    float ToCushion(V2 p, V2 d, V2& normal)
    {
        if (g_exactTable)
        {
            float best = INFINITY;
            V2 n;
            for (const Capsule& c : g_caps)
            {
                const float t = RayCapsule(p, d, c, n);
                if (t < best) best = t, normal = n;
            }
            return best;
        }
        float t = INFINITY;
        if (d.x > 1e-9f)  { const float tx = (g_effX[1] - p.x) / d.x; if (tx < t) { t = tx; normal = { -1, 0 }; } }
        if (d.x < -1e-9f) { const float tx = (g_effX[0] - p.x) / d.x; if (tx < t) { t = tx; normal = { 1, 0 }; } }
        if (d.y > 1e-9f)  { const float ty = (g_effY[1] - p.y) / d.y; if (ty < t) { t = ty; normal = { 0, -1 }; } }
        if (d.y < -1e-9f) { const float ty = (g_effY[0] - p.y) / d.y; if (ty < t) { t = ty; normal = { 0, 1 }; } }
        return std::max(t, 0.0f);
    }

    // Distance along d before a ball of radius r at p touches ball `other` (ghost-ball distance).
    float ToBall(V2 p, V2 d, V2 other)
    {
        const V2 m = other - p;
        const float b = Dot(m, d);
        const float h2 = Dot(m, m) - b * b;
        const float R = 2 * g_radius;
        if (b <= 0 || h2 >= R * R) return INFINITY;
        return b - std::sqrt(R * R - h2);
    }

    // Distance along d (within maxT) at which a ball centre enters a pocket's capture circle.
    float ToPocket(V2 p, V2 d, float maxT, int& which)
    {
        float best = INFINITY;
        for (int i = 0; i < static_cast<int>(g_pockets.size()); ++i)
        {
            const Pocket& k = g_pockets[i];
            const V2 m = k.p - p;
            const float b = Dot(m, d);
            const float h2 = Dot(m, m) - b * b;
            if (h2 >= k.r * k.r) continue;
            const float t = b - std::sqrt(k.r * k.r - h2);
            if (t >= -k.r && t <= maxT && t < best) best = std::max(t, 0.0f), which = i;
        }
        return best;
    }

    constexpr int kPotted = -2;

    // Rolls a ball from p along d, bouncing off cushions up to `bounces` times, until it touches a ball
    // or drops into a pocket. Returns the ball index, kPotted (pocket index in *pocket) or -1.
    // Jump shots: while the cue ball is in the air (path distance below g_airTo) it passes over balls.
    float g_airTo = 0;           // 0 = not a jump
    bool  g_airTrace = false;    // set only around the cue ball's first trace

    int Trace(V2 p, V2 d, int bounces, int self, std::vector<Segment>& out, V2& end, V2& dirAtEnd, int* pocket = nullptr, int self2 = -1)
    {
        float walked = 0;
        for (int seg = 0; seg <= bounces; ++seg)
        {
            int hitBall = -1;
            float tBall = INFINITY;
            for (int i = 0; i < static_cast<int>(g_balls.size()); ++i)
            {
                if (i == self || i == self2) continue;
                const float t = ToBall(p, d, g_balls[i].pos);
                if (g_airTrace && walked + t < g_airTo) continue;  // flies over it
                if (t < tBall) { tBall = t; hitBall = i; }
            }
            V2 normal;
            const float tWall = ToCushion(p, d, normal);
            int which = -1;
            const float tPocket = ToPocket(p, d, std::min(tBall, tWall), which);
            if (which >= 0 && tPocket <= std::min(tBall, tWall))
            {
                end = p + d * tPocket;
                dirAtEnd = d;
                out.push_back({ p, end });
                if (pocket) *pocket = which;
                return kPotted;
            }
            if (hitBall >= 0 && tBall <= tWall)
            {
                end = p + d * tBall;
                dirAtEnd = d;
                out.push_back({ p, end });
                return hitBall;
            }
            if (!std::isfinite(tWall)) break;
            const V2 q = p + d * tWall;
            out.push_back({ p, q });
            walked += tWall;
            p = q;
            // Cushion bounce: the normal part comes back scaled by the measured restitution.
            d = Norm(d - normal * ((1 + g_restitution) * Dot(d, normal)));
        }
        end = p;
        dirAtEnd = d;
        return -1;
    }

    // ---- Spin ----------------------------------------------------------------------------------
    // Spin = cue tip offset from the ball centre (engine reader, ball radii). Its effect is learned
    // from your shots, because the game's scripts are compiled:
    //   squirt: the cue ball leaves at aim + k * side degrees (fit through the origin)
    //   follow: after contact the cue ball leaves along tangent + c * incoming, c = a + b * vertical
    //           (c > 0 follows through, c < 0 draws back; a = natural roll)
    bool  g_spinModel = true;
    float g_sq[3] = {};   // n, sum s*s, sum s*e
    float g_fo[5] = {};   // n, sum v, sum v*v, sum c, sum v*c

    bool SquirtReady() { return g_sq[0] >= 2 && g_sq[1] >= 0.02f; }
    float SquirtK() { return SquirtReady() ? g_sq[2] / g_sq[1] : 0; }
    bool FollowReady() { return g_fo[0] >= 3; }
    void FollowFit(float& a, float& b)
    {
        a = b = 0;
        if (!FollowReady()) return;
        const float n = g_fo[0], den = n * g_fo[2] - g_fo[1] * g_fo[1];
        b = std::fabs(den) > 1e-4f * n * n ? (n * g_fo[4] - g_fo[1] * g_fo[3]) / den : 0;
        a = (g_fo[3] - b * g_fo[1]) / n;
    }
    V2 Rotate(V2 v, float deg)
    {
        const float r = deg * 0.0174533f, c = std::cos(r), s = std::sin(r);
        return { v.x * c - v.y * s, v.x * s + v.y * c };
    }
    float SignedAngle(V2 from, V2 to) { return std::atan2(from.x * to.y - from.y * to.x, Dot(from, to)) * 57.29578f; }

    // Jump estimate from your own jump shots (shot log): median air distance at a similar elevation.
    bool  g_jumps = true;
    char  g_jumpStatus[160] = "";

    void UpdateJump()
    {
        g_airTo = 0;
        g_jumpStatus[0] = '\0';
        if (!g_jumps || !g_useEngine || !gd::Ready() || !gd::Get().cueStick) return;
        const float elev = gd::Get().cuePitchDeg;
        std::vector<float> similar;
        float minJumpElev = INFINITY;
        for (const gd::Shot& s : gd::RecentShots())
        {
            if (!s.jumped || s.airDist <= 0) continue;
            minJumpElev = std::min(minJumpElev, s.elevationDeg);
            if (std::fabs(s.elevationDeg - elev) <= 4) similar.push_back(s.airDist);
        }
        const bool tilted = std::isfinite(minJumpElev) ? elev >= minJumpElev - 1 : elev >= 10;
        if (!tilted) return;
        if (similar.empty())
        {
            snprintf(g_jumpStatus, sizeof g_jumpStatus, "elevation %.1f deg: no jump shots near this elevation yet", elev);
            return;
        }
        std::sort(similar.begin(), similar.end());
        g_airTo = similar[similar.size() / 2];
        snprintf(g_jumpStatus, sizeof g_jumpStatus, "elevation %.1f deg: lands after %.2f (from %zu jump%s, range %.2f-%.2f)", elev,
                 g_airTo, similar.size(), similar.size() == 1 ? "" : "s", similar.front(), similar.back());
    }

    V2 PointAlong(const std::vector<Segment>& path, float dist, bool& ok)
    {
        ok = false;
        for (const Segment& sg : path)
        {
            const float len = Len(sg.b - sg.a);
            if (dist <= len) { ok = true; return sg.a + (sg.b - sg.a) * (len > 0 ? dist / len : 0); }
            dist -= len;
        }
        return {};
    }

    void Compute()
    {
        g_shot = {};
        if (g_locked) return;
        if (g_hideWhileRolling && !BallsAtRest()) return;
        V2 dir;
        if (g_balls.empty() || !g_balls[0].cue || !AimDirection(dir) || !g_haveBounds) return;
        if (g_effX[1] - g_effX[0] <= 0 || g_effY[1] - g_effY[0] <= 0) return;

        g_shot.valid = true;
        g_shot.rawAim = dir;
        if (EngineBalls() && gd::Get().spin)
        {
            g_shot.spinSide = gd::Get().spinSide;
            g_shot.spinVert = gd::Get().spinVert;
            if (g_spinModel) dir = Norm(Rotate(dir, SquirtK() * g_shot.spinSide));
        }
        V2 ghost, dAt;
        UpdateJump();
        g_airTrace = g_airTo > 0;
        const int target = Trace(g_balls[0].pos, dir, g_cueBounces, 0, g_shot.cuePath, ghost, dAt, &g_shot.cuePocket);
        g_airTrace = false;
        if (g_airTo > 0) g_shot.landing = PointAlong(g_shot.cuePath, g_airTo, g_shot.haveLanding);
        if (target < 0) return;

        g_shot.hit = true;
        g_shot.target = target;
        g_shot.ghost = ghost;

        // Equal masses, no spin: the object ball leaves along the line of centres,
        // the cue ball along the tangent (90-degree rule).
        const V2 objDir = Norm(g_balls[target].pos - ghost);
        g_shot.inDir = dAt;
        V2 cueDir = dAt - objDir * Dot(dAt, objDir);  // tangent (90-degree rule)
        if (g_spinModel && FollowReady())
        {
            float a, b;
            FollowFit(a, b);
            cueDir = cueDir + dAt * (a + b * g_shot.spinVert);
        }
        const float cueSpeed = Len(cueDir);
        cueDir = Norm(cueDir);
        g_shot.objDir = objDir;
        g_shot.cueDir = cueDir;

        V2 end, d2;
        const int next = Trace(g_balls[target].pos, objDir, g_objectBounces, target, g_shot.objectPath, end, d2, &g_shot.objPocket, 0);

        // Combination: the object ball knocks the next ball along the line of centres, and so on.
        int cur = next;
        V2 contact = end;
        for (int level = 0; level < 3 && cur >= 0; ++level)
        {
            Shot::Leg leg;
            leg.ball = cur;
            leg.ghost = contact;
            const V2 d = Norm(g_balls[cur].pos - contact);
            V2 e2, dd;
            const int hit = Trace(g_balls[cur].pos, d, g_objectBounces, cur, leg.path, e2, dd, &leg.pocket, 0);
            g_shot.combo.push_back(std::move(leg));
            cur = hit;
            contact = e2;
        }
        if (cueSpeed > 0.05f)
            Trace(ghost, cueDir, 1, 0, g_shot.cueAfter, end, d2, &g_shot.afterPocket);
    }

    // ---- drawing -------------------------------------------------------------------

    struct Mapper
    {
        ImVec2 origin;
        float  scale = 1, minU = 0, minV = 0, spanU = 1, spanV = 1;

        ImVec2 operator()(V2 p) const
        {
            float u = g_swapAxes ? p.y : p.x, v = g_swapAxes ? p.x : p.y;
            u -= minU;
            v -= minV;
            if (g_flipH) u = spanU - u;
            if (!g_flipV) v = spanV - v;  // screen y grows downward
            return { origin.x + u * scale, origin.y + v * scale };
        }
    };

    // ---- Accuracy check: the prediction frozen at the moment of the shot vs what the balls really did --
    // cue deviation  = furthest the cue ball got from its predicted line before it touched a ball
    // object error   = angle between the object ball's real and predicted direction
    // object dev     = furthest the object ball got from its predicted line (banks included)
    struct Check
    {
        bool  armed = false, running = false;
        Shot  pred;
        std::vector<Ball> start;
        float cueDev = 0, objDev = 0, objErr = NAN;
        bool  cueDone = false, objDone = false;
        bool  squirtDone = false;
        int   follow = 0;      // 0 waiting for contact, 1 after contact, 2 past 3r, 3 done
        V2    contactPos, p3;
        int   shots = 0;
        char  last[200] = "";
    } g_check;

    // Distance from q to a polyline; past = the closest point is the far end of the last segment.
    float PolyDist(V2 q, const std::vector<Segment>& path, bool& past)
    {
        float best = INFINITY;
        past = false;
        for (size_t i = 0; i < path.size(); ++i)
        {
            const V2 ab = path[i].b - path[i].a;
            const float L2 = Dot(ab, ab);
            float s = L2 > 0 ? Dot(q - path[i].a, ab) / L2 : 0;
            const bool beyond = s > 1;
            s = std::clamp(s, 0.0f, 1.0f);
            const float dist = Len(q - (path[i].a + ab * s));
            if (dist < best) { best = dist; past = beyond && i + 1 == path.size(); }
        }
        return best;
    }

    const Ball* FindBall(int index, bool cue)
    {
        for (const Ball& b : g_balls) if (b.cue == cue && (cue || b.index == index)) return &b;
        return nullptr;
    }

    void CheckAccuracy()
    {
        if (BallsAtRest())
        {
            if (g_check.running)
            {
                g_check.running = g_check.armed = false;
                ++g_check.shots;
                const float dia = 2 * g_radius;
                char obj[96] = "no object ball predicted";
                if (g_check.pred.hit)
                    snprintf(obj, sizeof obj, "object dir error %.2f deg, object path dev %.3f balls", g_check.objErr, g_check.objDev / dia);
                snprintf(g_check.last, sizeof g_check.last, "cue path dev %.3f balls, %s", g_check.cueDev / dia, obj);
                Log("[check] shot %d (%s table): %s", g_check.shots, g_exactTable ? "exact" : "learned", g_check.last);
            }
            if (g_shot.valid)
            {
                g_check.pred = g_shot;
                g_check.start = g_balls;
                g_check.armed = true;
            }
            return;
        }
        if (!g_check.running)
        {
            if (!g_check.armed) return;
            g_check.running = true;
            g_check.cueDev = g_check.objDev = 0;
            g_check.objErr = NAN;
            g_check.cueDone = g_check.objDone = false;
            g_check.squirtDone = false;
            g_check.follow = 0;
        }
        const Shot& p = g_check.pred;
        const int target = p.hit ? g_check.start[p.target].index : -1000;

        // anything other than the cue (and, later, the target) moving means a contact happened
        auto movedOther = [&](bool allowTarget)
        {
            for (const Ball& s : g_check.start)
            {
                if (s.cue || (allowTarget && s.index == target)) continue;
                const Ball* b = FindBall(s.index, false);
                if (b && Len(b->pos - s.pos) > 0.2f * g_radius) return true;
            }
            return false;
        };

        // Learn squirt: real launch direction vs the raw aim, against side spin.
        if (const Ball* c = FindBall(-1, true); c && !g_check.squirtDone && !g_check.start.empty())
        {
            const V2 moved = c->pos - g_check.start[0].pos;
            if (Len(moved) > g_radius)
            {
                g_check.squirtDone = true;
                const float e = SignedAngle(p.rawAim, Norm(moved));
                const float s = p.spinSide;
                if (std::fabs(e) < 10 && !movedOther(false))
                {
                    g_sq[0] += 1; g_sq[1] += s * s; g_sq[2] += s * e;
                    Log("[spin] squirt sample: side %+.3f, launch %+.3f deg off the aim (k now %.3f deg per radius)", s, e, SquirtK());
                }
            }
        }
        // Learn follow/draw: cue ball direction after contact.
        if (const Ball* c = FindBall(-1, true); p.hit && g_check.follow < 3)
        {
            const Ball* o = FindBall(target, false);
            bool othersMoved = false;
            for (const Ball& s : g_check.start)
            {
                if (s.cue || s.index == target) continue;
                const Ball* b = FindBall(s.index, false);
                if (b && Len(b->pos - s.pos) > 0.2f * g_radius) othersMoved = true;
            }
            if (!c || othersMoved) g_check.follow = 3;
            else if (g_check.follow == 0)
            {
                if (o && Len(o->pos - g_check.start[p.target].pos) > 0.2f * g_radius) g_check.follow = 1, g_check.contactPos = c->pos;
            }
            else if (g_check.follow == 1 && Len(c->pos - g_check.contactPos) >= 3 * g_radius) g_check.follow = 2, g_check.p3 = c->pos;
            else if (g_check.follow == 2 && Len(c->pos - g_check.contactPos) >= 6 * g_radius)
            {
                g_check.follow = 3;
                const V2 m = Norm(c->pos - g_check.p3);
                const V2 din = p.inDir, vt = din - p.objDir * Dot(din, p.objDir);
                const float den = din.x * m.y - din.y * m.x;
                if (std::fabs(den) > 0.05f)
                {
                    const float cc = -(vt.x * m.y - vt.y * m.x) / den;
                    if (std::fabs(cc) < 3)
                    {
                        const float v = p.spinVert;
                        g_fo[0] += 1; g_fo[1] += v; g_fo[2] += v * v; g_fo[3] += cc; g_fo[4] += v * cc;
                        float a, b;
                        FollowFit(a, b);
                        Log("[spin] follow sample: vertical %+.3f, c %+.3f (fit c = %.3f %+.3f * vertical, %d samples)", v, cc, a, b, (int)g_fo[0]);
                    }
                }
            }
        }

        if (!g_check.cueDone)
        {
            const Ball* c = FindBall(-1, true);
            bool past = false;
            if (!c || movedOther(false)) g_check.cueDone = true;
            else
            {
                const float d = PolyDist(c->pos, p.cuePath, past);
                if (past) g_check.cueDone = true;
                else g_check.cueDev = std::max(g_check.cueDev, d);
            }
        }
        if (p.hit && !g_check.objDone)
        {
            const Ball* o = FindBall(target, false);
            const V2 s0 = g_check.start[p.target].pos;
            bool past = false;
            if (!o || movedOther(true)) g_check.objDone = true;
            else
            {
                const V2 moved = o->pos - s0;
                if (std::isnan(g_check.objErr) && Len(moved) > 2 * g_radius)
                    g_check.objErr = std::acos(std::clamp(Dot(Norm(moved), p.objDir), -1.0f, 1.0f)) * 57.29578f;
                if (Len(moved) > 0.2f * g_radius)
                {
                    const float d = PolyDist(o->pos, p.objectPath, past);
                    if (past) g_check.objDone = true;
                    else g_check.objDev = std::max(g_check.objDev, d);
                }
            }
        }
    }

    void DrawMap(ImVec2 size)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(size);

        if (!g_haveBounds || g_balls.empty())
        {
            dl->AddText(ImVec2(at.x + 8, at.y + 8), IM_COL32(220, 220, 220, 255), "Find the cue ball, aim and balls first (Auto-Find tab).");
            return;
        }

        const float pad = g_radius * 2;
        const float minX = g_effX[0] - pad, maxX = g_effX[1] + pad, minY = g_effY[0] - pad, maxY = g_effY[1] + pad;
        Mapper m;
        m.minU = g_swapAxes ? minY : minX;
        m.minV = g_swapAxes ? minX : minY;
        m.spanU = g_swapAxes ? maxY - minY : maxX - minX;
        m.spanV = g_swapAxes ? maxX - minX : maxY - minY;
        m.scale = std::min((size.x - 8) / m.spanU, (size.y - 8) / m.spanV);
        m.origin = { at.x + (size.x - m.spanU * m.scale) * 0.5f, at.y + (size.y - m.spanV * m.scale) * 0.5f };

        // Table: felt = padded area, inner line = where ball centres touch the cushions.
        dl->AddRectFilled(m(V2{ minX, minY }), m(V2{ maxX, maxY }), IM_COL32(18, 90, 45, 220));
        const ImVec2 c1 = m(V2{ g_effX[0], g_effY[0] }), c2 = m(V2{ g_effX[1], g_effY[1] });
        dl->AddRect(ImVec2(std::min(c1.x, c2.x), std::min(c1.y, c2.y)), ImVec2(std::max(c1.x, c2.x), std::max(c1.y, c2.y)),
                    IM_COL32(255, 255, 255, 40));

        const float rpx = std::max(2.0f, g_radius * m.scale);
        const ImU32 yellow = IM_COL32(250, 210, 60, 255), cyan = IM_COL32(80, 220, 255, 255), white = IM_COL32(255, 255, 255, 160);

        // Pockets: green = the object ball goes in, red = the cue ball goes in (scratch).
        for (int i = 0; i < static_cast<int>(g_pockets.size()); ++i)
        {
            bool comboIn = false;
            for (const Shot::Leg& leg : g_shot.combo) comboIn |= leg.pocket == i;
            const ImU32 col = (i == g_shot.objPocket || comboIn) ? IM_COL32(60, 230, 90, 255)
                            : (i == g_shot.cuePocket || i == g_shot.afterPocket) ? IM_COL32(240, 60, 60, 255)
                                                                                 : IM_COL32(0, 0, 0, 200);
            dl->AddCircleFilled(m(g_pockets[i].p), std::max(3.0f, g_pockets[i].r * m.scale), col);
        }
        for (const Segment& s : g_shot.cuePath) dl->AddLine(m(s.a), m(s.b), white, 2);
        for (const Segment& s : g_shot.cueAfter) dl->AddLine(m(s.a), m(s.b), IM_COL32(255, 255, 255, 80), 1.5f);
        for (const Segment& s : g_shot.objectPath) dl->AddLine(m(s.a), m(s.b), yellow, 2.5f);
        for (const Shot::Leg& leg : g_shot.combo)
            for (const Segment& s : leg.path) dl->AddLine(m(s.a), m(s.b), IM_COL32(250, 140, 60, 255), 2.5f);

        for (int i = 0; i < static_cast<int>(g_balls.size()); ++i)
        {
            const Ball& b = g_balls[i];
            const ImU32 col = b.cue ? IM_COL32(245, 245, 245, 255) : i == g_shot.target ? yellow : IM_COL32(220, 70, 60, 255);
            dl->AddCircleFilled(m(b.pos), rpx, col);
        }
        if (g_shot.hit) dl->AddCircle(m(g_shot.ghost), rpx, cyan, 0, 2);
        if (g_shot.haveLanding) dl->AddCircle(m(g_shot.landing), rpx, IM_COL32(255, 150, 40, 255), 0, 2);
    }
}  // namespace

void LogCurrent()
{
    if (!g_shot.valid)
    {
        Log("Prediction: none (missing cue ball, aim or table limits)");
        return;
    }
    Log("Prediction: cue (%.4f, %.4f) radius %.5f limits x[%.4f, %.4f] z[%.4f, %.4f] restitution %.3f", g_balls[0].pos.x, g_balls[0].pos.y,
        g_radius, g_effX[0], g_effX[1], g_effY[0], g_effY[1], g_restitution);
    for (size_t i = 0; i < g_shot.cuePath.size(); ++i)
        Log("Prediction: cue segment %zu (%.4f, %.4f) -> (%.4f, %.4f)", i, g_shot.cuePath[i].a.x, g_shot.cuePath[i].a.y,
            g_shot.cuePath[i].b.x, g_shot.cuePath[i].b.y);
    if (!g_shot.hit)
    {
        Log("Prediction: no ball hit within %d cushion bounces", g_cueBounces);
        return;
    }
    const Ball& t = g_balls[g_shot.target];
    Log("Prediction: hits ball array #%d at (%.4f, %.4f); ghost (%.4f, %.4f); object dir (%.4f, %.4f); cue dir after (%.4f, %.4f)",
        t.index, t.pos.x, t.pos.y, g_shot.ghost.x, g_shot.ghost.y, g_shot.objDir.x, g_shot.objDir.y, g_shot.cueDir.x, g_shot.cueDir.y);
}

void Tick()
{
    static bool f9Down = false, f10Down = false;
    const bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    const bool f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (f9 && !f9Down && overlay::GameHasFocus()) g_overlay = !g_overlay;
    if (f10 && !f10Down && overlay::GameHasFocus()) g_world = !g_world;
    f9Down = f9;
    f10Down = f10;


    ReadBalls();
    MeasureBounces();
    Learn();
    BuildExactTable();  // overrides the learned cushions/pockets when the engine has the table
    CalibrateAim();
    Compute();
    CheckAccuracy();
}

Persist GetPersist()
{
    Persist p;
    p.aimFromCamera = g_aimFromCamera;
    p.aimMap = g_aimMap;
    p.autoAimMap = g_autoAimMap;
    p.reverseAim = g_reverseAim;
    for (int s = 0; s < 4; ++s) p.cushion[s] = g_cushion[s];
    p.restitution = g_eSamples.empty() ? NAN : g_restitution;
    p.swapAxes = g_swapAxes;
    p.flipH = g_flipH;
    p.flipV = g_flipV;
    for (int i = 0; i < 3; ++i) p.spinFit[i] = g_sq[i];
    for (int i = 0; i < 5; ++i) p.spinFit[3 + i] = g_fo[i];
    for (size_t i = 0; i < g_pockets.size() && i < 6; ++i)
        if (!g_pocketEntries.empty()) p.pocket[i][0] = g_pockets[i].p.x, p.pocket[i][1] = g_pockets[i].p.y;
    return p;
}

void SetPersist(const Persist& p)
{
    g_aimFromCamera = p.aimFromCamera;
    g_aimMap = p.aimMap & 7;
    g_mapLocked = true;  // a saved mapping is kept unless there's strong evidence against it
    g_autoAimMap = p.autoAimMap;
    g_reverseAim = p.reverseAim;
    g_swapAxes = p.swapAxes;
    g_flipH = p.flipH;
    g_flipV = p.flipV;
    for (int i = 0; i < 3; ++i) g_sq[i] = p.spinFit[i];
    for (int i = 0; i < 5; ++i) g_fo[i] = p.spinFit[3 + i];
    // Saved measurements count as one sample each, so new bounces keep refining them.
    for (int s = 0; s < 4; ++s)
        if (std::isfinite(p.cushion[s])) g_bounceAt[s] = { p.cushion[s] }, g_cushion[s] = p.cushion[s];
    if (std::isfinite(p.restitution)) g_eSamples = { p.restitution }, g_restitution = p.restitution;
    for (int i = 0; i < 6; ++i)
        if (std::isfinite(p.pocket[i][0])) g_pocketEntries.push_back({ p.pocket[i][0], p.pocket[i][1] });
}

bool OverlayVisible() { return !g_locked && g_overlay && (EngineBalls() || autofind::GetFound().cue); }

bool WorldVisible() { return !g_locked && g_world && (EngineCamera() || cam::Found()); }

bool AtRest() { return BallsAtRest(); }

namespace
{
    // Table-plane point at ball-centre height -> window pixels.
    bool ToScreen(V2 p, ImVec2& out)
    {
        if (EngineCamera())
        {
            const float* m = gd::Get().vp;  // column-major
            const float x = p.x, y = g_height, z = p.y;
            const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
            const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
            const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
            if (cw <= 1e-4f) return false;  // behind the camera
            const ImVec2 size = ImGui::GetIO().DisplaySize;
            out.x = (cx / cw * 0.5f + 0.5f) * size.x;
            out.y = (0.5f - cy / cw * 0.5f) * size.y;
            return true;
        }
        return cam::Project(p.x, g_height, p.y, out.x, out.y);
    }

    // Lines are cut into pieces so the parts in front of the camera still draw.
    void WorldLine(ImDrawList* dl, V2 a, V2 b, ImU32 col, float thick)
    {
        constexpr int kPieces = 24;
        for (int i = 0; i < kPieces; ++i)
        {
            ImVec2 s0, s1;
            if (ToScreen(a + (b - a) * (i / float(kPieces)), s0) && ToScreen(a + (b - a) * ((i + 1) / float(kPieces)), s1))
                dl->AddLine(s0, s1, col, thick);
        }
    }

    void WorldCircle(ImDrawList* dl, V2 c, ImU32 col, float thick, float radius = 0)
    {
        // Ring lying on the table (drawn as a polygon so perspective is right).
        if (radius <= 0) radius = g_radius;
        constexpr int kSegs = 32;
        ImVec2 pts[kSegs];
        for (int i = 0; i < kSegs; ++i)
        {
            const float a = i * 6.2831853f / kSegs;
            if (!ToScreen(c + V2{ std::cos(a) * radius, std::sin(a) * radius }, pts[i])) return;
        }
        dl->AddPolyline(pts, kSegs, col, ImDrawFlags_Closed, thick);
    }
}

void DrawWorld()
{
    if (!WorldVisible()) return;
    cam::SetScreen(ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y);
    ImDrawList* dl = ImGui::GetBackgroundDrawList();

    if (g_markers)
        for (const Ball& b : g_balls)
            WorldCircle(dl, b.pos, b.cue ? IM_COL32(255, 255, 255, 200) : IM_COL32(255, 80, 80, 200), 1.5f);

    for (const Segment& s : g_shot.cuePath) WorldLine(dl, s.a, s.b, IM_COL32(255, 255, 255, 220), 2.5f);
    if (g_shot.haveLanding) WorldCircle(dl, g_shot.landing, IM_COL32(255, 150, 40, 255), 2.5f);
    for (const Segment& s : g_shot.cueAfter) WorldLine(dl, s.a, s.b, IM_COL32(255, 255, 255, 110), 1.5f);
    for (const Segment& s : g_shot.objectPath) WorldLine(dl, s.a, s.b, IM_COL32(250, 210, 60, 255), 3.0f);
    for (const Shot::Leg& leg : g_shot.combo)
    {
        WorldCircle(dl, leg.ghost, IM_COL32(250, 140, 60, 255), 2.0f);
        WorldCircle(dl, g_balls[leg.ball].pos, IM_COL32(250, 140, 60, 255), 2.5f);
        for (const Segment& s : leg.path) WorldLine(dl, s.a, s.b, IM_COL32(250, 140, 60, 255), 3.0f);
        if (leg.pocket >= 0 && leg.pocket < static_cast<int>(g_pockets.size()))
            WorldCircle(dl, g_pockets[leg.pocket].p, IM_COL32(60, 230, 90, 255), 3.0f, g_pockets[leg.pocket].r);
    }
    if (g_shot.hit)
    {
        WorldCircle(dl, g_shot.ghost, IM_COL32(80, 220, 255, 255), 2.5f);
        WorldCircle(dl, g_balls[g_shot.target].pos, IM_COL32(250, 210, 60, 255), 2.5f);
    }
    // Only the pockets a predicted ball drops into: green = object ball potted, red = scratch.
    if (g_shot.objPocket >= 0 && g_shot.objPocket < static_cast<int>(g_pockets.size()))
        WorldCircle(dl, g_pockets[g_shot.objPocket].p, IM_COL32(60, 230, 90, 255), 3.0f, g_pockets[g_shot.objPocket].r);
    for (int k : { g_shot.cuePocket, g_shot.afterPocket })
        if (k >= 0 && k < static_cast<int>(g_pockets.size()))
            WorldCircle(dl, g_pockets[k].p, IM_COL32(240, 60, 60, 255), 3.0f, g_pockets[k].r);
}

void DrawOverlay()
{
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - 430, 10));
    ImGui::SetNextWindowBgAlpha(0.35f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##predict_overlay", nullptr, flags))
        DrawMap(ImVec2(420, 230));
    ImGui::End();
}

void DrawTab()
{
    const autofind::Found& f = autofind::GetFound();
    ImGui::TextWrapped("Top-down shot preview: white = cue ball path, cyan ring = ghost ball (contact point), "
                       "yellow = object ball path, faint = cue ball after contact. Equal masses, no spin. F9 shows it in game.");
    if (g_locked)
        ImGui::TextColored(ImVec4(1, 0.35f, 0.35f, 1), "Off: another player is in the match (%s)", gd::GetLobby().detail.c_str());
    ImGui::Checkbox("Use the engine reader", &g_useEngine);
    if (EngineBalls())
    {
        ImGui::SameLine();
        ImGui::Text("Inputs from Godot: %zu balls on the table, aim %s, camera %s", g_balls.size(),
                    gd::Get().aim ? gd::Get().aimSource.c_str() : "none", gd::Get().camera ? gd::Get().cameraSource.c_str() : "none");
    }
    else
        ImGui::Text("Inputs: cue ball %s, aim %s, other balls %d", f.cue ? "ok" : "missing", f.aim ? "ok" : "missing",
                    f.ballCount ? f.ballCount - 1 : 0);

    ImGui::Checkbox("Minimap in game (F9)", &g_overlay);
    ImGui::SameLine();
    ImGui::BeginDisabled(!cam::Found() && !EngineCamera());
    ImGui::Checkbox("Draw on the table (F10)", &g_world);
    ImGui::SameLine();
    ImGui::Checkbox("Ball rings", &g_markers);
    ImGui::EndDisabled();
    if (!cam::Found() && !EngineCamera())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("(run Find camera / F4 first)");
    }

    // Aim: how the game's aim value maps onto the table.
    ImGui::Text("Aim");
    ImGui::SameLine(110);
    ImGui::SetNextItemWidth(90);
    ImGui::BeginDisabled(g_aimFromCamera);
    if (ImGui::BeginCombo("##aimmap", MapName(g_aimMap)))
    {
        for (int m = 0; m < 8; ++m)
            if (ImGui::Selectable(MapName(m), m == g_aimMap))
                g_aimMap = m, g_autoAimMap = false;
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::Checkbox("Auto (match camera)", &g_autoAimMap);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!cam::Found());
    ImGui::Checkbox("Use camera direction as aim", &g_aimFromCamera);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Reverse", &g_reverseAim);
    ImGui::SameLine();
    ImGui::Checkbox("Hide while balls roll", &g_hideWhileRolling);
    if (g_mapStatus[0] && !g_aimFromCamera)
        ImGui::TextDisabled("    aim mapping %s", g_mapStatus);
    else if (!cam::Found() && g_autoAimMap)
        ImGui::TextDisabled("    auto mapping needs the camera (F4)");

    ImGui::Checkbox("Exact table from the engine", &g_useExactTable);
    ImGui::SameLine();
    if (g_exactTable) ImGui::TextDisabled("%zu cushion capsules, %zu pockets", g_caps.size(), g_pockets.size());
    else ImGui::TextDisabled("not loaded (using learned cushions)");
    if (g_check.last[0]) ImGui::Text("Last shot check: %s", g_check.last);

    ImGui::Checkbox("Spin model", &g_spinModel);
    ImGui::SameLine();
    {
        float a, b;
        FollowFit(a, b);
        const gd::Snapshot& gs = gd::Get();
        ImGui::TextDisabled("spin now: side %+.2f vert %+.2f | squirt %s %.3f deg/r (%d) | follow %s c = %.3f %+.3f*v (%d)",
                            gs.spin ? gs.spinSide : 0.0f, gs.spin ? gs.spinVert : 0.0f, SquirtReady() ? "on" : "learning", SquirtK(),
                            (int)g_sq[0], FollowReady() ? "on" : "learning", a, b, (int)g_fo[0]);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset spin")) { for (float& f : g_sq) f = 0; for (float& f : g_fo) f = 0; }

    ImGui::Checkbox("Jump shots", &g_jumps);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("With the cue raised, the cue ball's line ignores balls it would reach before it lands (orange ring).\n"
                          "The landing distance is learned from your own jump shots at a similar elevation (Engine tab, shot log).");
    ImGui::SameLine();
    if (g_jumpStatus[0]) ImGui::TextDisabled("%s", g_jumpStatus);
    else ImGui::TextDisabled("cue %s", gd::Ready() && gd::Get().cueStick ? "level" : "stick not found (aim from camera)");

    ImGui::Text("Map view");
    ImGui::SameLine(110);
    ImGui::Checkbox("Swap axes", &g_swapAxes);
    ImGui::SameLine();
    ImGui::Checkbox("Flip H", &g_flipH);
    ImGui::SameLine();
    ImGui::Checkbox("Flip V", &g_flipV);

    ImGui::SetNextItemWidth(120);
    ImGui::SliderInt("Cue bounces", &g_cueBounces, 0, 5);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::SliderInt("Object bounces", &g_objectBounces, 0, 5);

    ImGui::Checkbox("Auto radius", &g_autoRadius);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    ImGui::BeginDisabled(g_autoRadius);
    ImGui::InputFloat("Ball radius", &g_radius, 0, 0, "%.5f");
    ImGui::EndDisabled();

    ImGui::Checkbox("Learn cushions from ball positions", &g_learnBounds);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The cushion lines grow to the furthest any ball has been.\n"
                          "Roll the cue ball into each cushion once (fouls are fine) to teach them.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset learned")) { g_haveBounds = false; g_minPair = INFINITY; }
    ImGui::SameLine();
    ImGui::Checkbox("Assume 2:1 table", &g_guessShape);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Until the short side has been learned, widen it to half the long side.");
    ImGui::SetNextItemWidth(320);
    ImGui::InputFloat2("X limits", g_limX, "%.4f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(320);
    ImGui::InputFloat2("Z limits", g_limY, "%.4f");

    // Table size from measured cushion bounces.
    ImGui::Checkbox("Measure cushions from bounces", &g_measureCushions);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Every time a ball bounces off a cushion, the trainer notes where its centre turned around\n"
                          "and how much speed it kept. A few shots into each of the 4 cushions (fouls are fine) measure the table.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset measurements"))
    {
        for (auto& v : g_bounceAt) v.clear();
        for (float& c : g_cushion) c = NAN;
        g_eSamples.clear();
        g_restitution = 1.0f;
        g_pocketEntries.clear();
    }
    const char* sideName[] = { "-X", "+X", "-Z", "+Z" };
    ImGui::Text("Cushions:");
    for (int s = 0; s < 4; ++s)
    {
        ImGui::SameLine();
        if (std::isfinite(g_cushion[s]))
            ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.45f, 1), "%s %.3f (%zu)", sideName[s], g_cushion[s], g_bounceAt[s].size());
        else
            ImGui::TextDisabled("%s not measured", sideName[s]);
    }
    ImGui::Text("Playing area %.3f x %.3f (ball centres), %.3f x %.3f cushion to cushion; bounciness %.2f%s; %zu pocket drops seen",
                g_effX[1] - g_effX[0], g_effY[1] - g_effY[0], g_effX[1] - g_effX[0] + 2 * g_radius, g_effY[1] - g_effY[0] + 2 * g_radius,
                g_restitution, g_eSamples.empty() ? " (not measured, mirror bounce)" : "", g_pocketEntries.size());

    DrawMap(ImVec2(ImGui::GetContentRegionAvail().x, std::max(200.0f, ImGui::GetContentRegionAvail().y)));
}
}  // namespace predict
