#include <Windows.h>
#include <GL/gl.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#include "autofind.h"
#include "camera.h"
#include "log.h"
#include "prediction.h"
#include "scanner.h"

namespace cam
{
namespace
{
    using logs::Channel;

    struct P3 { float x, y, z; };

    std::vector<Candidate> g_cands;
    size_t                 g_current = SIZE_MAX;
    std::vector<P3>        g_balls;  // copied for the worker
    float                  g_w = 1920, g_h = 1080;

    std::thread           g_worker;
    std::atomic<bool>     g_busy{ false };
    std::atomic<uint64_t> g_done{ 0 }, g_total{ 1 };

    struct Frame
    {
        std::vector<uint8_t> px;  // RGBA, bottom-up rows (glReadPixels order)
        int                  w = 0, h = 0;
        bool                 ready = false;
    };
    // 0 = before the search, 1 = after the camera moved, 2 = F11 overlay check, 3 = profile check, 4 = view watchdog
    constexpr int         kSlots = 5;
    Frame                 g_frames[kSlots];
    std::atomic<unsigned> g_requested{ 0 };  // bitmask of slots waiting for the next frame

    // Every camera verified so far - one per game view (aiming view, top-down view, ...).
    std::vector<Candidate> g_family;

    // Liveness check (see StartLiveCheck).
    size_t             g_liveCount = 0;  // the first g_liveCount candidates are being watched
    std::vector<float> g_liveLast;       // their last raw values, 32 floats each
    bool               g_live = false;

    bool SameCamera(const Candidate& l, const Candidate& r)
    {
        return l.split == r.split && l.a == r.a && l.ta == r.ta && (!l.split || (l.b == r.b && l.tb == r.tb && l.invertB == r.invertB));
    }
    float            g_ballRadius = 0;

    // Matrices are handled column-major (OpenGL): element (row r, col c) = m[c * 4 + r].
    void Load(const float* src, bool transposed, float out[16])
    {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                out[c * 4 + r] = transposed ? src[r * 4 + c] : src[c * 4 + r];
    }

    void Mul(const float a[16], const float b[16], float out[16])
    {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                float s = 0;
                for (int k = 0; k < 4; ++k) s += a[k * 4 + r] * b[c * 4 + k];
                out[c * 4 + r] = s;
            }
    }

    // Inverse of a rotation + translation matrix.
    void InvertRigid(const float m[16], float out[16])
    {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                out[c * 4 + r] = m[r * 4 + c];
        for (int r = 0; r < 3; ++r)
            out[12 + r] = -(out[r] * m[12] + out[4 + r] * m[13] + out[8 + r] * m[14]);
        out[3] = out[7] = out[11] = 0;
        out[15] = 1;
    }

    // Projects with a column-major view-projection. ndc z must also be in range (rejects junk).
    bool ProjectWith(const float vp[16], const P3& p, float& sx, float& sy)
    {
        const float cx = vp[0] * p.x + vp[4] * p.y + vp[8] * p.z + vp[12];
        const float cy = vp[1] * p.x + vp[5] * p.y + vp[9] * p.z + vp[13];
        const float cz = vp[2] * p.x + vp[6] * p.y + vp[10] * p.z + vp[14];
        const float cw = vp[3] * p.x + vp[7] * p.y + vp[11] * p.z + vp[15];
        if (!(cw > 1e-5f)) return false;
        const float nx = cx / cw, ny = cy / cw, nz = cz / cw;
        if (!std::isfinite(nx) || !std::isfinite(ny) || !(nz >= -1.02f && nz <= 1.02f)) return false;
        sx = (nx * 0.5f + 0.5f) * g_w;
        sy = (0.5f - ny * 0.5f) * g_h;
        return true;
    }

    bool OnScreen(float sx, float sy) { return sx >= -0.02f * g_w && sx <= 1.02f * g_w && sy >= -0.02f * g_h && sy <= 1.02f * g_h; }

    // Only the cue ball has to be on screen: a camera behind it often shows nothing else.
    void Score(const float vp[16], Candidate& c)
    {
        int& inside = c.inside;
        float& spread = c.spread;
        inside = 0;
        c.cueVisible = false;
        float x0 = INFINITY, x1 = -INFINITY, y0 = INFINITY, y1 = -INFINITY;
        for (size_t i = 0; i < g_balls.size(); ++i)
        {
            const P3& p = g_balls[i];
            float sx, sy;
            if (!ProjectWith(vp, p, sx, sy) || !OnScreen(sx, sy)) continue;
            if (i == 0) c.cueVisible = true;
            ++inside;
            x0 = std::min(x0, sx); x1 = std::max(x1, sx);
            y0 = std::min(y0, sy); y1 = std::max(y1, sy);
        }
        spread = inside >= 2 ? std::hypot(x1 - x0, y1 - y0) : 0;
    }

    // View-projection from raw matrix data (as stored in memory: a, and b for split candidates).
    void BuildVPFrom(const Candidate& c, const float* rawA, const float* rawB, float vp[16])
    {
        float a[16];
        Load(rawA, c.ta, a);
        if (!c.split)
        {
            memcpy(vp, a, sizeof(a));
            return;
        }
        float b[16], view[16];
        Load(rawB, c.tb, b);
        if (c.invertB) InvertRigid(b, view); else memcpy(view, b, sizeof(view));
        Mul(a, view, vp);
    }

    bool BuildVP(const Candidate& c, float vp[16])
    {
        float rawA[16], rawB[16] = {};
        if (!scan::ReadBytes(c.a, rawA, sizeof(rawA))) return false;
        if (c.split && !scan::ReadBytes(c.b, rawB, sizeof(rawB))) return false;
        BuildVPFrom(c, rawA, rawB, vp);
        return true;
    }

    // Average colour of a few pixels around a window position (y down), false if off the frame.
    bool Pixel(const Frame& f, float sx, float sy, float rgb[3])
    {
        const int x = static_cast<int>(sx), y = f.h - 1 - static_cast<int>(sy);
        if (x < 1 || y < 1 || x >= f.w - 1 || y >= f.h - 1) return false;
        rgb[0] = rgb[1] = rgb[2] = 0;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx)
            {
                const uint8_t* p = &f.px[(static_cast<size_t>(y + dy) * f.w + (x + dx)) * 4];
                rgb[0] += p[0] / 9.0f; rgb[1] += p[1] / 9.0f; rgb[2] += p[2] / 9.0f;
            }
        return true;
    }

    // On-screen radius of a ball: the largest of the x/y/z offsets (one of them always points mostly
    // away from the camera, which made far balls look 0 px wide when only x was used).
    float ScreenRadius(const float vp[16], const P3& b, float r, float sx, float sy)
    {
        float best = 0;
        const P3 offsets[3] = { { b.x + r, b.y, b.z }, { b.x, b.y + r, b.z }, { b.x, b.y, b.z + r } };
        for (const P3& o : offsets)
        {
            float ex, ey;
            if (ProjectWith(vp, o, ex, ey)) best = std::max(best, std::hypot(ex - sx, ey - sy));
        }
        return best;
    }

    // How much each projected ball stands out from the felt around it in a captured frame.
    // The right camera lands every ring on a ball; a wrong one lands them on plain felt/background.
    // Adds the per-ball contrast to `total` and the number of balls judged to `sampled`.
    void Contrast(const float vp[16], const Frame& f, float& total, int& sampled)
    {
        if (!f.ready || g_ballRadius <= 0) return;
        const float r = g_ballRadius;
        for (const P3& b : g_balls)
        {
            float sx, sy;
            if (!ProjectWith(vp, b, sx, sy)) continue;
            if (ScreenRadius(vp, b, r, sx, sy) < 2.5f) continue;  // too small on screen to judge

            float centre[3], ring[3] = { 0, 0, 0 };
            if (!Pixel(f, sx, sy, centre)) continue;
            int n = 0;
            for (int k = 0; k < 8; ++k)
            {
                const float a = k * 0.785398f;
                float px, py, col[3];
                if (ProjectWith(vp, { b.x + std::cos(a) * r * 2.5f, b.y, b.z + std::sin(a) * r * 2.5f }, px, py) && Pixel(f, px, py, col))
                {
                    ring[0] += col[0]; ring[1] += col[1]; ring[2] += col[2];
                    ++n;
                }
            }
            if (n < 4) continue;
            total += (std::fabs(centre[0] - ring[0] / n) + std::fabs(centre[1] - ring[1] / n) + std::fabs(centre[2] - ring[2] / n)) / 3;
            ++sampled;
        }
    }

    bool LooksPerspective(const float* m, bool t)
    {
        float a[16];
        Load(m, t, a);
        // [sx 0 ox 0; 0 sy oy 0; 0 0 A B; 0 0 +-1 0]
        return a[3] == 0 && a[7] == 0 && a[15] == 0 && (a[11] == -1.0f || a[11] == 1.0f) && a[1] == 0 && a[4] == 0 &&
               a[0] > 0.05f && a[0] < 50 && a[5] > 0.05f && a[5] < 50 && std::isfinite(a[10]) && a[14] != 0 && std::isfinite(a[14]);
    }

    bool LooksRigid(const float* m, bool t)
    {
        float a[16];
        Load(m, t, a);
        if (a[3] != 0 || a[7] != 0 || a[11] != 0 || a[15] != 1.0f) return false;
        for (int c = 0; c < 3; ++c)
        {
            const float len = a[c * 4] * a[c * 4] + a[c * 4 + 1] * a[c * 4 + 1] + a[c * 4 + 2] * a[c * 4 + 2];
            if (!(std::fabs(len - 1) < 2e-3f)) return false;
        }
        const float d01 = a[0] * a[4] + a[1] * a[5] + a[2] * a[6];
        const float d02 = a[0] * a[8] + a[1] * a[9] + a[2] * a[10];
        const float d12 = a[4] * a[8] + a[5] * a[9] + a[6] * a[10];
        if (std::fabs(d01) > 2e-3f || std::fabs(d02) > 2e-3f || std::fabs(d12) > 2e-3f) return false;
        return std::isfinite(a[12]) && std::isfinite(a[13]) && std::isfinite(a[14]) && std::fabs(a[12]) + std::fabs(a[13]) + std::fabs(a[14]) < 1e5f;
    }

    void Worker()
    {
        const auto start = GetTickCount64();
        const auto regions = scan::WritableRegions();
        uint64_t total = 0;
        for (const auto& r : regions) total += r.second;
        g_total = std::max<uint64_t>(total, 1);

        constexpr size_t kChunk = 1 << 20;
        auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunk + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        struct Mat { uintptr_t addr; bool t; float m[16]; };  // m already column-major
        std::vector<Mat> projs, views;
        std::vector<Candidate> found;
        const P3 cue = g_balls[0];

        // Engines like Godot keep a camera-shaped matrix per visible object, so there can be far more
        // candidates than we want to re-check. "Balls on screen" is a bad ranking (in the real game
        // 30000+ junk matrices showed all 16 balls while the real camera, seeing ~13, was cut), so every
        // candidate is scored against the frame captured before the search: do its balls land on balls?
        constexpr size_t kKeep = 30000;
        auto better = [](const Candidate& l, const Candidate& r) {
            const float lt = l.contrast * l.sampled, rt = r.contrast * r.sampled;
            if (lt != rt) return lt > rt;
            if (l.inside != r.inside) return l.inside > r.inside;
            return l.spread > r.spread;
        };
        auto keep = [&](Candidate c) {
            float vp[16];
            if (c.split)
            {
                // P * V again (cheap) so the frame check sees exactly this candidate.
                float a[16], b[16];
                scan::ReadBytes(c.a, a, 64);
                scan::ReadBytes(c.b, b, 64);
                BuildVPFrom(c, a, b, vp);
            }
            else
            {
                float a[16];
                scan::ReadBytes(c.a, a, 64);
                BuildVPFrom(c, a, a, vp);
            }
            float total = 0;
            c.sampled = 0;
            Contrast(vp, g_frames[0], total, c.sampled);
            c.contrast = c.sampled ? total / c.sampled : 0;
            found.push_back(c);
            if (found.size() >= 2 * kKeep)
            {
                std::nth_element(found.begin(), found.begin() + kKeep, found.end(), better);
                found.resize(kKeep);
            }
        };

        for (const auto& [base, size] : regions)
        {
            for (size_t off = 0; off < size && buf; off += kChunk)
            {
                const size_t len = std::min(kChunk + 64, size - off);
                g_done += std::min(kChunk, size - off);
                if (len < 64 || !scan::ReadBytes(base + off, buf, len)) continue;
                const size_t limit = std::min(kChunk, len - 64);
                for (size_t i = 0; i <= limit; i += 4)
                {
                    const float* m = reinterpret_cast<const float*>(buf + i);
                    const uintptr_t addr = base + off + i;
                    for (int t = 0; t < 2; ++t)
                    {
                        // Cheap byte-level rejects first; the full checks Load() the matrix.
                        const bool maybeProj = m[15] == 0.0f && std::fabs(t ? m[14] : m[11]) == 1.0f;
                        const bool maybeRigid = m[15] == 1.0f && (t ? m[12] == 0 && m[13] == 0 && m[14] == 0
                                                                     : m[3] == 0 && m[7] == 0 && m[11] == 0);
                        if (maybeProj && projs.size() < 256 && LooksPerspective(m, t))
                        {
                            Mat p{ addr, t != 0, {} };
                            Load(m, t, p.m);
                            // Up to 8 copies of the same projection: as with views, some copies are
                            // short-lived driver scratch, so the game's own one must survive.
                            const auto copies = std::count_if(projs.begin(), projs.end(), [&](const Mat& o) { return !memcmp(o.m, p.m, sizeof(p.m)); });
                            if (copies < 8) projs.push_back(p);
                        }
                        if (maybeRigid && views.size() < 200000 && LooksRigid(m, t))
                        {
                            views.push_back({ addr, t != 0, {} });
                            Load(m, t, views.back().m);
                        }

                        // Combined view-projection. Its w row must be a real perspective divide
                        // (identity/scale/model matrices have 0,0,0,1 there), and w > 0 at the cue ball.
                        // In P * V the w row is +-(camera forward), a unit vector.
                        const float w0 = t ? m[12] : m[3], w1 = t ? m[13] : m[7], w2 = t ? m[14] : m[11], w3 = m[15];
                        if (!(std::fabs(w0 * w0 + w1 * w1 + w2 * w2 - 1.0f) < 0.01f)) continue;
                        if (!(w0 * cue.x + w1 * cue.y + w2 * cue.z + w3 > 1e-5f)) continue;
                        float vp[16];
                        Load(m, t, vp);
                        // ...and the x and y rows are scaled camera right/up: perpendicular to each other
                        // and to forward (off-centre projections bend this a little).
                        const float r0[3] = { vp[0], vp[4], vp[8] }, r1[3] = { vp[1], vp[5], vp[9] };
                        const float l0 = std::sqrt(r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2]);
                        const float l1 = std::sqrt(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]);
                        if (!(l0 > 0.05f && l1 > 0.05f && l0 < 50 && l1 < 50)) continue;
                        if (std::fabs(r0[0] * r1[0] + r0[1] * r1[1] + r0[2] * r1[2]) > 0.05f * l0 * l1) continue;
                        Candidate c;
                        c.a = addr;
                        c.ta = t;
                        Score(vp, c);
                        if (c.cueVisible) keep(c);
                    }
                }
            }
        }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);

        // Identical view matrices: keep up to 8 copies. A camera that doesn't move (a fixed top-down
        // view) has many identical copies, mostly in driver scratch memory that gets overwritten soon;
        // keeping only a couple lost the game's own copy in testing.
        const size_t viewsFound = views.size();
        std::sort(views.begin(), views.end(), [](const Mat& l, const Mat& r) {
            const int c = memcmp(l.m, r.m, sizeof(l.m));
            return c != 0 ? c < 0 : l.addr < r.addr;
        });
        std::vector<Mat> uniqueViews;
        size_t run = 0;
        for (size_t i = 0; i < views.size(); ++i)
        {
            run = i > 0 && !memcmp(views[i].m, views[i - 1].m, sizeof(views[i].m)) ? run + 1 : 0;
            if (run < 8) uniqueViews.push_back(views[i]);
        }
        views.swap(uniqueViews);

        logs::Write(Channel::Camera, "Memory pass: %zu distinct perspective matrices, %zu rigid matrices (%zu after merging copies), %zu combined candidates",
                    projs.size(), viewsFound, views.size(), found.size());

        // Pair every projection with every view (as stored, and inverted in case it's the camera's world matrix).
        for (const Mat& p : projs)
        {
            for (const Mat& v : views)
            {
                float vi[16];
                InvertRigid(v.m, vi);
                for (int inv = 0; inv < 2; ++inv)
                {
                    float vp[16], sx, sy;
                    Mul(p.m, inv ? vi : v.m, vp);
                    if (!ProjectWith(vp, cue, sx, sy) || !OnScreen(sx, sy)) continue;
                    Candidate c;
                    c.split = true;
                    c.a = p.addr; c.ta = p.t;
                    c.b = v.addr; c.tb = v.t; c.invertB = inv;
                    Score(vp, c);
                    if (c.cueVisible) keep(c);
                }
            }
        }

        std::sort(found.begin(), found.end(), better);
        if (found.size() > kKeep) found.resize(kKeep);
        // The re-check (which ones moved with the camera, and whose balls show up in the frame) decides.
        for (Candidate& c : found)
        {
            scan::ReadBytes(c.a, c.snapshot, 64);
            if (c.split) scan::ReadBytes(c.b, c.snapshot + 16, 64);
        }

        logs::Write(Channel::Camera, "Search done in %.1fs: %zu candidates (balls used: %zu)", (GetTickCount64() - start) / 1000.0,
                    found.size(), g_balls.size());
        for (size_t i = 0; i < std::min<size_t>(found.size(), 40); ++i)
            logs::Write(Channel::Camera, "  #%-2zu %s", i, Describe(found[i]).c_str());

        g_cands = std::move(found);
        g_current = SIZE_MAX;  // nothing is trusted until Recheck()
        g_busy = false;
    }
}  // namespace

bool StartSearch(float screenW, float screenH)
{
    if (g_busy) return false;
    if (g_worker.joinable()) g_worker.join();

    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });
    if (g_balls.size() < 3)
    {
        logs::Write(Channel::Camera, "Need at least 3 balls on the table (have %zu) - find the cue ball and balls first", g_balls.size());
        return false;
    }
    if (autofind::GetFound().cueSecond != 8)
        logs::Write(Channel::Camera, "Warning: the cue ball layout isn't x/height/z, so heights are assumed 0");

    // Radius for the frame check during the search (see Recheck for the same rule).
    float minPair = INFINITY;
    for (size_t i = 0; i < g_balls.size(); ++i)
        for (size_t j = i + 1; j < g_balls.size(); ++j)
        {
            const float d = std::hypot(g_balls[i].x - g_balls[j].x, g_balls[i].z - g_balls[j].z);
            if (d > 1e-5f) minPair = std::min(minPair, d);
        }
    g_ballRadius = autofind::GetFound().ballRadius > 0 ? autofind::GetFound().ballRadius
                                                       : std::isfinite(minPair) ? minPair * 0.5f : 0;

    SetScreen(screenW, screenH);
    logs::Write(Channel::Camera, "Searching for the camera: screen %.0fx%.0f, %zu balls, radius %.4f, frame %s", g_w, g_h,
                g_balls.size(), g_ballRadius, g_frames[0].ready ? "captured" : "MISSING");
    for (const P3& p : g_balls) logs::Write(Channel::Camera, "  ball (%.4f, %.4f, %.4f)", p.x, p.y, p.z);

    g_cands.clear();
    g_current = SIZE_MAX;
    g_done = 0;
    g_total = 1;
    g_busy = true;
    g_worker = std::thread(Worker);
    return true;
}

bool  Busy() { return g_busy; }
float Progress() { return static_cast<float>(static_cast<double>(g_done) / static_cast<double>(g_total)); }

void RequestFrame(int slot)
{
    if (slot < 0 || slot >= kSlots) return;
    g_frames[slot].ready = false;
    g_requested |= 1u << slot;
}
bool FrameRequested() { return g_requested != 0; }
bool FrameReady(int slot) { return slot >= 0 && slot < kSlots && g_frames[slot].ready; }

// F11: the game's frame with a cross where the current camera puts every ball (white = cue) and a
// ring of the ball's size, saved as logs\overlay_check.bmp, to see how the overlay lines up.
bool WriteOverlayCheck()
{
    Frame& f = g_frames[2];
    if (!f.ready) return false;
    f.ready = false;
    std::vector<uint8_t> px = f.px;
    auto put = [&](int x, int y, uint8_t r, uint8_t gr, uint8_t b) {
        const int yy = f.h - 1 - y;
        if (x < 0 || yy < 0 || x >= f.w || yy >= f.h) return;
        uint8_t* p = &px[(static_cast<size_t>(yy) * f.w + x) * 4];
        p[0] = r; p[1] = gr; p[2] = b;
    };

    std::vector<autofind::TableBall> balls = autofind::TableBalls();
    float vp[16];
    const bool cam = !g_busy && Found() && BuildVP(g_cands[g_current], vp);
    int drawn = 0;
    for (const autofind::TableBall& b : balls)
    {
        float sx, sy, ex, ey;
        if (!cam || !ProjectWith(vp, { b.x, b.y, b.z }, sx, sy)) continue;
        const uint8_t c = b.cue ? 255 : 0;
        for (int k = -10; k <= 10; ++k)
        {
            put(static_cast<int>(sx) + k, static_cast<int>(sy), 255, c, c);
            put(static_cast<int>(sx), static_cast<int>(sy) + k, 255, c, c);
        }
        const float r = autofind::GetFound().ballRadius > 0 ? autofind::GetFound().ballRadius : 0.03f;
        (void)ex, (void)ey;
        {
            const float rp = ScreenRadius(vp, { b.x, b.y, b.z }, r, sx, sy);
            for (int a = 0; a < 64; ++a)
                put(static_cast<int>(sx + rp * std::cos(a * 0.09817f)), static_cast<int>(sy + rp * std::sin(a * 0.09817f)), 255, 255, 0);
        }
        ++drawn;
    }

    const std::string path = logs::Path("overlay_check.bmp");
    FILE* out = nullptr;
    if (fopen_s(&out, path.c_str(), "wb") || !out) return false;
    const int rowBytes = (f.w * 3 + 3) & ~3;
    const uint32_t dataSize = static_cast<uint32_t>(rowBytes) * f.h;
    uint8_t header[54] = { 'B', 'M' };
    auto u32 = [&](int at, uint32_t v) { memcpy(header + at, &v, 4); };
    u32(2, 54 + dataSize); u32(10, 54); u32(14, 40); u32(18, f.w); u32(22, f.h);
    header[26] = 1; header[28] = 24; u32(34, dataSize);
    fwrite(header, 1, sizeof(header), out);
    std::vector<uint8_t> row(rowBytes, 0);
    for (int y = 0; y < f.h; ++y)  // glReadPixels rows are bottom-up, like BMP
    {
        for (int x = 0; x < f.w; ++x)
        {
            const uint8_t* p = &px[(static_cast<size_t>(y) * f.w + x) * 4];
            row[x * 3 + 0] = p[2]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = p[0];
        }
        fwrite(row.data(), 1, rowBytes, out);
    }
    fclose(out);
    Log("Overlay check: %d of %zu balls drawn with %s -> %s", drawn, balls.size(),
        cam ? Describe(g_cands[g_current]).c_str() : "no camera", path.c_str());
    return true;
}

void CaptureFrame(int width, int height)
{
    const unsigned mask = g_requested.exchange(0);
    if (!mask || width <= 0 || height <= 0) return;
    const Frame* first = nullptr;
    for (int slot = 0; slot < kSlots; ++slot)
    {
        if (!(mask & (1u << slot))) continue;
        Frame& f = g_frames[slot];
        if (first)
        {
            f.px = first->px;  // one read serves every slot that asked for this frame
        }
        else
        {
            f.px.resize(static_cast<size_t>(width) * height * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadBuffer(GL_BACK);
            glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, f.px.data());
            first = &f;
        }
        f.w = width;
        f.h = height;
        f.ready = true;
    }
}

void AddToFamily(const std::vector<Candidate>& cams)
{
    for (const Candidate& c : cams)
    {
        if (g_family.size() >= 64) break;
        if (std::none_of(g_family.begin(), g_family.end(), [&](const Candidate& f) { return SameCamera(f, c); }))
            g_family.push_back(c);
    }
}

const std::vector<Candidate>& Family() { return g_family; }

// View watchdog: about once a second (balls at rest) the current camera is checked against the
// picture. If it no longer matches - the player switched to another view (top-down...) - the family
// member that does match takes over.
void Tick()
{
    static ULONGLONG last = 0;
    static bool waiting = false;
    static ULONGLONG lastWarn = 0;
    const ULONGLONG now = GetTickCount64();
    if (g_busy || g_family.empty() || g_live) return;

    if (!waiting)
    {
        if (now - last < 1000 || !predict::AtRest()) return;
        RequestFrame(4);
        waiting = true;
        last = now;
        return;
    }
    if (!FrameReady(4))
    {
        if (now - last > 3000) waiting = false;  // the frame never came; try again later
        return;
    }
    waiting = false;
    last = now;

    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });
    if (autofind::GetFound().ballRadius > 0) g_ballRadius = autofind::GetFound().ballRadius;
    if (g_balls.empty() || g_ballRadius <= 0) return;

    auto judge = [&](Candidate& c) {
        float vp[16], total = 0;
        c.sampled = 0;
        c.contrast = 0;
        if (!BuildVP(c, vp)) return 0.0f;
        Score(vp, c);
        Contrast(vp, g_frames[4], total, c.sampled);
        c.contrast = c.sampled ? total / c.sampled : 0;
        return c.contrast >= 35 && total >= 70 ? total : 0.0f;
    };

    if (Found())
    {
        Candidate cur = g_cands[g_current];
        if (judge(cur) > 0) return;  // still matches the picture
    }

    float best = 0;
    size_t bestIdx = SIZE_MAX;
    for (size_t i = 0; i < g_family.size(); ++i)
    {
        const float s = judge(g_family[i]);
        if (s > best) best = s, bestIdx = i;
    }
    if (bestIdx != SIZE_MAX)
    {
        g_cands = g_family;
        std::swap(g_cands[0], g_cands[bestIdx]);
        g_current = 0;
        logs::Write(Channel::Camera, "View changed: switched to %s", Describe(g_cands[0]).c_str());
    }
    else if (now - lastWarn > 30000)
    {
        lastWarn = now;
        logs::Write(Channel::Camera, "No known camera matches this view (%zu known) - run Find camera (F4) in this view", g_family.size());
    }
}

bool Recheck()
{
    if (g_busy || g_cands.empty()) return false;
    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });

    // Ball radius from the closest pair (racked balls touch); capped so a spread-out table
    // still samples the felt right next to each ball.
    float minPair = INFINITY;
    for (size_t i = 0; i < g_balls.size(); ++i)
        for (size_t j = i + 1; j < g_balls.size(); ++j)
        {
            const float d = std::hypot(g_balls[i].x - g_balls[j].x, g_balls[i].z - g_balls[j].z);
            if (d > 1e-5f) minPair = std::min(minPair, d);
        }
    g_ballRadius = autofind::GetFound().ballRadius > 0 ? autofind::GetFound().ballRadius
                                                       : std::isfinite(minPair) ? minPair * 0.5f : 0;
    logs::Write(Channel::Camera, "Re-check: frames %s / %s, ball radius %.4f", g_frames[0].ready ? "before ok" : "before MISSING",
                g_frames[1].ready ? "after ok" : "after MISSING", g_ballRadius);

    for (Candidate& c : g_cands)
    {
        float now[32] = {};
        scan::ReadBytes(c.a, now, 64);
        if (c.split) scan::ReadBytes(c.b, now + 16, 64);
        c.moved = memcmp(now, c.snapshot, c.split ? 128 : 64) != 0;
        c.contrast = 0;
        c.sampled = 0;
        float vp[16];
        if (!BuildVP(c, vp))
        {
            c.inside = 0, c.cueVisible = false;
            continue;
        }
        Score(vp, c);
        if (!c.cueVisible) continue;

        // Same matrix judged twice: its values at search time against the frame from then, and its
        // current values against the frame after the camera moved.
        float total = 0, before[16];
        BuildVPFrom(c, c.snapshot, c.snapshot + 16, before);
        Contrast(before, g_frames[0], total, c.sampled);
        Contrast(vp, g_frames[1], total, c.sampled);
        c.contrast = c.sampled ? total / c.sampled : 0;
    }
    // A camera that follows the aim moves; shadow/minimap cameras and stale copies don't.
    // Among those, the one whose rings land on actual balls in the frame wins - judged by the total
    // over all balls it shows, so one lucky bright pixel can't beat 8 balls that all line up.
    // Ranking: matching both pictures comes first. "Moved with the aim" only breaks ties, because in a
    // top-down view the camera doesn't move while the aim turns (while copies of the aiming camera do).
    std::stable_sort(g_cands.begin(), g_cands.end(), [](const Candidate& l, const Candidate& r) {
        if (l.cueVisible != r.cueVisible) return l.cueVisible;
        const float lt = l.contrast * l.sampled, rt = r.contrast * r.sampled;
        if (std::fabs(lt - rt) > 0.05f * std::max(lt, rt) + 1.0f) return lt > rt;
        if (l.moved != r.moved) return l.moved;
        return l.inside > r.inside;
    });
    g_frames[0].ready = g_frames[1].ready = false;
    g_current = !g_cands.empty() && g_cands[0].cueVisible ? 0 : SIZE_MAX;

    logs::Write(Channel::Camera, "Re-check after the camera moved:");
    for (size_t i = 0; i < std::min<size_t>(g_cands.size(), 40); ++i)
        logs::Write(Channel::Camera, "  #%-2zu %s", i, Describe(g_cands[i]).c_str());
    return g_current != SIZE_MAX;
}

namespace
{

    void ReadRaw(const Candidate& c, float* out)
    {
        memset(out, 0, 32 * sizeof(float));
        scan::ReadBytes(c.a, out, 64);
        if (c.split) scan::ReadBytes(c.b, out + 16, 64);
    }
}

void StartLiveCheck()
{
    if (g_cands.empty()) return;
    // Watch every candidate tied (within 15%) with the best on total contrast.
    const float best = g_cands[0].contrast * g_cands[0].sampled;
    g_liveCount = 0;
    while (g_liveCount < g_cands.size() && g_liveCount < 500 && g_cands[g_liveCount].cueVisible && g_cands[g_liveCount].moved &&
           g_cands[g_liveCount].contrast * g_cands[g_liveCount].sampled >= 0.85f * best)
        ++g_liveCount;
    g_liveCount = std::max<size_t>(g_liveCount, 1);
    g_liveLast.assign(g_liveCount * 32, 0);
    for (size_t i = 0; i < g_liveCount; ++i)
    {
        g_cands[i].liveChanges = 0;
        ReadRaw(g_cands[i], &g_liveLast[i * 32]);
    }
    g_live = true;
    logs::Write(Channel::Camera, "Liveness check on the top %zu tied candidates", g_liveCount);
}

void TrackFrame()
{
    if (!g_live) return;
    for (size_t i = 0; i < g_liveCount && i < g_cands.size(); ++i)
    {
        float now[32];
        ReadRaw(g_cands[i], now);
        if (memcmp(now, &g_liveLast[i * 32], sizeof(now)) != 0)
        {
            ++g_cands[i].liveChanges;
            memcpy(&g_liveLast[i * 32], now, sizeof(now));
        }
    }
}

bool StopLiveCheck()
{
    if (!g_live) return false;
    g_live = false;
    std::stable_sort(g_cands.begin(), g_cands.begin() + std::min(g_liveCount, g_cands.size()),
                     [](const Candidate& l, const Candidate& r) { return l.liveChanges > r.liveChanges; });
    g_current = 0;

    // Remember this view's camera (and its copies) next to cameras found in other views.
    std::vector<Candidate> found;
    for (size_t i : Equivalents(16)) found.push_back(g_cands[i]);
    AddToFamily(found);
    logs::Write(Channel::Camera, "Liveness check done:");
    for (size_t i = 0; i < std::min<size_t>(g_liveCount, 15); ++i)
        logs::Write(Channel::Camera, "  #%-2zu changed %d frames  %s", i, g_cands[i].liveChanges, Describe(g_cands[i]).c_str());
    return true;
}

void Shutdown()
{
    if (g_worker.joinable()) g_worker.join();
}

bool                          Found() { return g_current < g_cands.size(); }

const Candidate* CurrentCandidate() { return !g_busy && Found() ? &g_cands[g_current] : nullptr; }

// Same view = every ball lands on the same pixel (within 1.5 px). Comparing matrix numbers is too
// strict: the game's and the driver's copies are computed with different rounding.
std::vector<size_t> Equivalents(size_t max)
{
    std::vector<size_t> out;
    float ref[16];
    if (g_busy || !Found() || !BuildVP(g_cands[g_current], ref)) return out;
    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });
    std::vector<std::pair<float, float>> refPx;
    for (const P3& p : g_balls)
    {
        float sx = NAN, sy = NAN;
        ProjectWith(ref, p, sx, sy);
        refPx.emplace_back(sx, sy);
    }
    out.push_back(g_current);
    for (size_t i = 0; i < g_cands.size() && out.size() < max; ++i)
    {
        float vp[16];
        if (i == g_current || !BuildVP(g_cands[i], vp)) continue;
        bool same = true;
        for (size_t k = 0; k < g_balls.size() && same; ++k)
        {
            float sx = NAN, sy = NAN;
            const bool ok = ProjectWith(vp, g_balls[k], sx, sy);
            const bool refOk = std::isfinite(refPx[k].first);
            same = ok == refOk && (!ok || std::hypot(sx - refPx[k].first, sy - refPx[k].second) <= 1.5f);
        }
        if (same) out.push_back(i);
    }
    return out;
}

bool InstallChecked(std::vector<Candidate> cands, float screenW, float screenH, int slot, float minContrast)
{
    if (g_busy || slot < 0 || slot > 3 || !g_frames[slot].ready) return false;
    SetScreen(screenW, screenH);
    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });
    if (g_balls.empty()) return false;
    g_ballRadius = autofind::GetFound().ballRadius > 0 ? autofind::GetFound().ballRadius : g_ballRadius;

    for (Candidate& c : cands)
    {
        float vp[16], total = 0;
        c.sampled = 0;
        c.contrast = 0;
        if (!BuildVP(c, vp)) continue;
        Score(vp, c);
        Contrast(vp, g_frames[slot], total, c.sampled);
        c.contrast = c.sampled ? total / c.sampled : 0;
    }
    g_frames[slot].ready = false;
    std::stable_sort(cands.begin(), cands.end(), [](const Candidate& l, const Candidate& r) {
        return l.contrast * l.sampled > r.contrast * r.sampled;
    });
    // A close camera may only show the cue ball big enough to judge, so one very clear ball is enough.
    const bool ok = !cands.empty() && cands[0].sampled >= 1 && cands[0].contrast >= minContrast &&
                    cands[0].contrast * cands[0].sampled >= 2 * minContrast;
    logs::Write(Channel::Camera, "Profile camera check: best of %zu = %s -> %s", cands.size(),
                cands.empty() ? "none" : Describe(cands[0]).c_str(), ok ? "installed" : "REJECTED (kept the current camera)");
    if (!ok) return false;
    AddToFamily({ cands[0] });  // verified against the screen: a known view from now on
    g_cands = std::move(cands);
    g_current = 0;
    return true;
}

bool Install(std::vector<Candidate> cands, float screenW, float screenH)
{
    if (g_busy) return false;
    SetScreen(screenW, screenH);
    g_balls.clear();
    for (const autofind::TableBall& b : autofind::TableBalls())
        g_balls.push_back({ b.x, b.y, b.z });
    if (g_balls.empty()) return false;

    for (Candidate& c : cands)
    {
        float vp[16];
        if (BuildVP(c, vp)) Score(vp, c);
        else c.cueVisible = false, c.inside = 0;
    }
    std::stable_sort(cands.begin(), cands.end(), [](const Candidate& l, const Candidate& r) {
        if (l.cueVisible != r.cueVisible) return l.cueVisible;
        if (l.inside != r.inside) return l.inside > r.inside;
        return l.spread > r.spread;
    });
    g_cands = std::move(cands);
    // These come from the saved profile's type, so they're trusted even if the camera isn't looking at
    // the cue ball right now (it may follow a rolling ball or show an overview).
    g_current = g_cands.empty() ? SIZE_MAX : 0;
    logs::Write(Channel::Camera, "Installed %zu camera candidates from the profile: %s%s", g_cands.size(),
                Found() ? Describe(g_cands[0]).c_str() : "none", Found() && !g_cands[0].cueVisible ? " (cue ball not on screen right now)" : "");
    return Found();
}
const std::vector<Candidate>& Candidates() { return g_cands; }
size_t                        Current() { return g_current; }

void Use(size_t index)
{
    if (index < g_cands.size()) g_current = index;
    logs::Write(Channel::Camera, "Using #%zu", index);
}

std::string Describe(const Candidate& c)
{
    char buf[512];
    if (c.split)
        snprintf(buf, sizeof(buf), "proj %s%s * %s %s%s  -> %d on screen, contrast %.1f (%d)%s", scan::FormatAddress(c.a).c_str(),
                 c.ta ? " (T)" : "", c.invertB ? "inverse of" : "view", scan::FormatAddress(c.b).c_str(), c.tb ? " (T)" : "",
                 c.inside, c.contrast, c.sampled, c.moved ? ", moved" : "");
    else
        snprintf(buf, sizeof(buf), "view-proj %s%s  -> %d on screen, contrast %.1f (%d)%s", scan::FormatAddress(c.a).c_str(),
                 c.ta ? " (T)" : "", c.inside, c.contrast, c.sampled, c.moved ? ", moved" : "");
    return buf;
}

void SetScreen(float w, float h)
{
    if (w > 0 && h > 0) { g_w = w; g_h = h; }
}

bool Depth(float x, float y, float z, float& w)
{
    if (g_busy || !Found()) return false;
    float vp[16];
    if (!BuildVP(g_cands[g_current], vp)) return false;
    w = vp[3] * x + vp[7] * y + vp[11] * z + vp[15];
    return w > 1e-5f;
}

bool Forward(float& x, float& y, float& z)
{
    if (g_busy || !Found()) return false;
    float vp[16];
    if (!BuildVP(g_cands[g_current], vp)) return false;
    // The w row of a view-projection is the camera's forward axis (w = distance in front).
    const float l = std::sqrt(vp[3] * vp[3] + vp[7] * vp[7] + vp[11] * vp[11]);
    if (!(l > 1e-6f)) return false;
    x = vp[3] / l;
    y = vp[7] / l;
    z = vp[11] / l;
    return true;
}

bool Project(float x, float y, float z, float& sx, float& sy)
{
    if (g_busy || !Found()) return false;
    float vp[16];
    return BuildVP(g_cands[g_current], vp) && ProjectWith(vp, { x, y, z }, sx, sy);
}
}  // namespace cam
