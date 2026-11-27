#include <Windows.h>
#include <Psapi.h>
#include <imgui.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "autofind.h"
#include "camera.h"
#include "log.h"
#include "prediction.h"
#include "profile.h"
#include "scanner.h"

namespace profile
{
namespace
{
    struct Anchor
    {
        uint64_t rva = 0;    // type pointer, relative to the exe base
        int64_t  delta = 0;  // value address - object start
        bool     Ok() const { return rva != 0; }
    };

    struct CueField
    {
        int      offset;  // from the object start
        uint32_t value;   // what the cue ball has there (every other ball has something else)
    };

    struct Data
    {
        uint64_t              exeSize = 0, exeTime = 0;
        Anchor                ball;
        int                   layout = 8;
        float                 height = NAN, radius = 0;
        std::vector<CueField> cueFields;
        int                   cueRank = 0;
        struct CamAnchor
        {
            Anchor a, b;  // combined matrix (or projection), and the view for split cameras
            bool   split = false, ta = false, tb = false, inv = false;
            bool   operator==(const CamAnchor& o) const
            {
                return a.rva == o.a.rva && a.delta == o.a.delta && b.rva == o.b.rva && b.delta == o.b.delta && split == o.split &&
                       ta == o.ta && tb == o.tb && inv == o.inv;
            }
        };
        std::vector<CamAnchor> cams;  // one per game view (aiming, top-down...)
        Anchor                aim;
        int                   aimKind = 0;
    };

    struct Choice
    {
        uint64_t value;  // absolute type pointer
        int64_t  delta;
    };

    enum class Job { None, Build, Resolve };

    Data      g_data;
    bool      g_haveData = false;
    bool      g_started = false;
    bool      g_pendingBuild = false;
    bool      g_initialResolve = false;
    uintptr_t g_base = 0;
    size_t    g_size = 0;
    char      g_status[256] = "No profile yet - run the Auto-Finds once and it saves itself";
    ULONGLONG g_lastCheck = 0, g_lastResolve = 0;

    std::thread                                          g_worker;
    std::atomic<bool>                                    g_busy{ false };
    std::atomic<bool>                                    g_resultReady{ false };
    Job                                                  g_job = Job::None;
    std::vector<uint64_t>                                g_scanValues;
    std::unordered_map<uint64_t, std::vector<uintptr_t>> g_hits;  // type pointer -> objects starting with it

    // Inputs of a Build job.
    std::vector<Choice>           g_ballChoices, g_camAChoices, g_camBChoices, g_aimChoices;
    std::unordered_set<uintptr_t> g_knownBallPos;
    std::vector<std::pair<float, float>> g_knownBalls;  // x/z of the balls on the table when the build started
    struct BallBuild
    {
        uintptr_t           cue;  // one copy of the cue ball's position
        std::vector<Choice> choices;
    };
    std::vector<BallBuild>        g_ballBuilds;
    struct CamBuild
    {
        size_t              index;  // in cam::Candidates()
        cam::Candidate      c;
        std::vector<Choice> a, b;
    };
    std::vector<CamBuild>         g_camBuilds;
    struct AimBuild
    {
        uintptr_t           addr;
        autofind::AimKind   kind;
        std::vector<Choice> choices;
    };
    std::vector<AimBuild>         g_aimBuilds;

    void SetStatus(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        vsnprintf(g_status, sizeof(g_status), fmt, args);
        va_end(args);
        Log("Profile: %s", g_status);
    }

    std::string ProfilePath()
    {
        std::string dir = logs::Folder();  // the logs folder; the profile goes beside it, next to the DLL
        dir = dir.substr(0, dir.size() - 1);
        return dir.substr(0, dir.find_last_of('\\') + 1) + "pool_trainer_profile.txt";
    }

    void InitModule()
    {
        if (g_base) return;
        MODULEINFO mi{};
        if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &mi, sizeof(mi)))
        {
            g_base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
            g_size = mi.SizeOfImage;
        }
    }

    bool InModule(uint64_t q) { return q >= g_base && q < g_base + g_size; }

    // Type pointers are kept XOR-encoded in our own containers. A plain copy in our heap would itself be
    // found by the scan as a fake object.
    constexpr uint64_t kMask = 0x5A5AA5A55A5AA5A5ull;
    uint64_t Enc(uint64_t v) { return v ^ kMask; }

    uintptr_t g_rtStackLow = 0, g_rtStackHigh = 0;  // render thread stack: copies there aren't objects
    uintptr_t g_profileCamA = 0;  // the camera in use came from the profile (its 'a' address); 0 = it didn't
    bool OnOurStack(uintptr_t a) { return a >= g_rtStackLow && a < g_rtStackHigh; }

    void ExeIdentity(uint64_t& size, uint64_t& time)
    {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &a))
        {
            size = (static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
            time = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
        }
    }

    bool ReadF(uintptr_t a, float& f) { return scan::ReadFloat(a, f) && std::isfinite(f) && std::fabs(f) < 1e5f; }

    bool StartsWith(uintptr_t obj, uint64_t typePtr)
    {
        uint64_t q = 0;
        const bool ok = scan::ReadBytes(obj, &q, sizeof(q)) && q == typePtr;
        SecureZeroMemory(&q, sizeof(q));
        return ok;
    }

    // Type-pointer candidates for the object holding `target`: every 8-aligned qword in the 4 KB
    // before it that points into the exe.
    // Cameras can sit deep inside a big renderer object, so they search further back.
    std::vector<Choice> BackSearch(uintptr_t target, uintptr_t maxBack = 0x1000, size_t maxCount = 16)
    {
        std::vector<Choice> out;
        const uintptr_t start = target & ~uintptr_t(7);
        for (uintptr_t p = start; start - p <= maxBack && p > 0x10000 && out.size() < maxCount; p -= 8)
        {
            uint64_t q = 0;
            if (scan::ReadBytes(p, &q, sizeof(q)) && InModule(q))
                out.push_back({ Enc(q), static_cast<int64_t>(target - p) });
            SecureZeroMemory(&q, sizeof(q));
        }
        return out;
    }

    // Regions that held objects last time. A quick re-find scans only these (the real game has ~1.75 GB
    // of writable memory: a full scan takes ~12 s), falling back to a full scan if it misses anything.
    std::vector<std::pair<uintptr_t, size_t>> g_hot;
    bool                                      g_quick = false;

    // Worker: every 8-aligned qword in writable game memory equal to one of the wanted type pointers.
    void Worker()
    {
        // Collected before our buffer exists, so the buffer isn't in there.
        const auto regions = g_quick && !g_hot.empty() ? g_hot : scan::WritableRegions();
        std::vector<std::pair<uintptr_t, size_t>> hot;
        std::unordered_set<uint64_t> want(g_scanValues.begin(), g_scanValues.end());
        std::unordered_map<uint64_t, std::vector<uintptr_t>> hits;
        constexpr size_t kChunk = 1 << 20;
        auto* buf = static_cast<uint64_t*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        const ULONGLONG start = GetTickCount64();
        for (const auto& [base, size] : regions)
        {
            bool any = false;
            for (size_t off = 0; off < size && buf; off += kChunk)
            {
                const size_t len = std::min(kChunk, size - off) & ~size_t(7);
                if (!len || !scan::ReadBytes(base + off, buf, len)) continue;
                for (size_t i = 0; i < len / 8; ++i)
                {
                    const uint64_t v = buf[i];
                    if (v < g_base || v >= g_base + g_size || !want.count(v ^ kMask)) continue;
                    auto& h = hits[v ^ kMask];
                    if (h.size() < 20000) h.push_back(base + off + i * 8);
                    any = true;
                }
            }
            if (any) hot.emplace_back(base, size);
        }
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
        g_hits = std::move(hits);
        if (!g_quick) g_hot = std::move(hot);
        logs::Write(logs::Channel::Main, "Profile scan (%s): %zu type pointers, %zu regions, %.2fs", g_quick ? "quick" : "full",
                    g_scanValues.size(), regions.size(), (GetTickCount64() - start) / 1000.0);
        g_resultReady = true;
        g_busy = false;
    }

    void StartScan(Job job, std::vector<uint64_t> values, bool quick = false)
    {
        if (g_busy || values.empty()) return;
        if (g_worker.joinable()) g_worker.join();
        g_quick = quick && !g_hot.empty();
        g_job = job;
        g_scanValues = std::move(values);
        g_resultReady = false;
        g_busy = true;
        g_worker = std::thread(Worker);
    }

    // ---- balls ---------------------------------------------------------------------

    float g_lastCueX = NAN, g_lastCueZ = NAN;  // where the cue ball was last seen

    int IdentifyCue(const std::vector<uintptr_t>& objs, const Data& d)
    {
        const int n = static_cast<int>(objs.size());
        const autofind::Found& f = autofind::GetFound();

        // 1. The same object as before, if it's still there.
        for (int i = 0; i < n; ++i)
            if (f.cue && objs[i] + d.ball.delta == f.cue)
            {
                static uintptr_t lastLogged = 0;
                if (lastLogged != f.cue) logs::Write(logs::Channel::Balls, "Profile: cue ball is the same object as before (#%d of %d)", i, n);
                lastLogged = f.cue;
                return i;
            }

        // 2. Fields where only the cue ball differs.
        int best = -1, bestScore = 0;
        for (int i = 0; i < n; ++i)
        {
            int score = 0;
            for (const CueField& c : d.cueFields)
            {
                uint32_t v = 0;
                if (scan::ReadBytes(objs[i] + c.offset, &v, sizeof(v)) && v == c.value) ++score;
            }
            if (score > bestScore) bestScore = score, best = i;
        }
        if (best >= 0 && bestScore * 2 >= static_cast<int>(d.cueFields.size()))
        {
            logs::Write(logs::Channel::Balls, "Profile: cue ball identified by its fields (%d of %zu match)", bestScore, d.cueFields.size());
            return best;
        }

        // 3. A new object sitting where the cue ball was (the game recreated it in place).
        const float tol = d.radius > 0 ? d.radius * 0.5f : 1e-3f;
        for (int i = 0; i < n && std::isfinite(g_lastCueX); ++i)
        {
            float x, z;
            if (ReadF(objs[i] + d.ball.delta, x) && ReadF(objs[i] + d.ball.delta + d.layout, z) &&
                std::fabs(x - g_lastCueX) < tol && std::fabs(z - g_lastCueZ) < tol)
            {
                logs::Write(logs::Channel::Balls, "Profile: cue ball identified by its last position (%.3f, %.3f)", x, z);
                return i;
            }
        }

        // 4. Same rank in address order as when it was saved: games usually create the balls in the
        // same order every rack. (The camera is not a good hint here: right after a re-rack it is still
        // wherever the last shot left it - in testing that picked a rack ball.)
        if (d.cueRank >= 0 && d.cueRank < n)
        {
            logs::Write(logs::Channel::Balls, "Profile: cue ball identified by its rank (#%d of %d)", d.cueRank, n);
            return d.cueRank;
        }

        // 5. The ball nearest the camera (it sits behind the cue ball while aiming).
        int nearest = -1;
        float nearestW = INFINITY;
        for (int i = 0; i < n; ++i)
        {
            float x, y = 0, z, w;
            const uintptr_t p = objs[i] + d.ball.delta;
            if (!ReadF(p, x) || !ReadF(p + d.layout, z)) continue;
            if (d.layout == 8) ReadF(p + 4, y);
            if (cam::Depth(x, y, z, w) && w < nearestW) nearestW = w, nearest = i;
        }
        logs::Write(logs::Channel::Balls, "Profile: cue ball identified as the ball nearest the camera");
        return nearest >= 0 ? nearest : 0;
    }

    bool g_ballTypeJunk = false;  // the last ApplyBalls rejected the type as "not just balls"

    bool ApplyBalls(const std::vector<uintptr_t>& found, const Data& d)
    {
        g_ballTypeJunk = false;
        std::vector<uintptr_t> objs;
        for (uintptr_t o : found)
        {
            if (OnOurStack(o)) continue;
            float x, y, z;
            const uintptr_t p = o + d.ball.delta;
            if (!ReadF(p, x) || !ReadF(p + d.layout, z)) continue;
            if (d.layout == 8 && std::isfinite(d.height) && (!ReadF(p + 4, y) || std::fabs(y - d.height) > 0.5f)) continue;
            objs.push_back(o);
        }
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        if (objs.size() < 2) return false;

        // A pool table has at most 16 balls. More distinct positions than 24 means the type also covers
        // other scene objects (seen: a generic node type with decorations and things at the origin).
        std::vector<std::pair<float, float>> distinct;
        for (uintptr_t o : objs)
        {
            float x = 0, z = 0;
            ReadF(o + d.ball.delta, x);
            ReadF(o + d.ball.delta + d.layout, z);
            const bool seen = std::any_of(distinct.begin(), distinct.end(),
                                          [&](const auto& p) { return std::fabs(p.first - x) < 1e-4f && std::fabs(p.second - z) < 1e-4f; });
            if (!seen) distinct.emplace_back(x, z);
        }
        if (distinct.size() > 24)
        {
            g_ballTypeJunk = true;
            logs::Write(logs::Channel::Balls, "Profile: ball type gives %zu distinct positions - that's not just balls, ignoring it",
                        distinct.size());
            return false;
        }

        const int cue = IdentifyCue(objs, d);
        autofind::Found& f = autofind::MutableFound();
        f.ballObjects = objs;
        f.objPosOffset = d.ball.delta;
        f.ballCount = static_cast<int>(objs.size());
        f.cueIndex = cue;
        f.cue = objs[cue] + d.ball.delta;
        f.cueSecond = d.layout;
        f.ballBase = f.ballPtrArray = 0;
        if (d.radius > 0) f.ballRadius = d.radius;
        return true;
    }

    // Fields where the cue ball differs from every other ball, which all agree with each other
    // (flags, ball number, type...). Pointer-looking values and the position area are skipped.
    void ComputeCueFields(const std::vector<uintptr_t>& objs, uintptr_t cueObj, Data& d)
    {
        d.cueFields.clear();
        d.cueRank = static_cast<int>(std::find(objs.begin(), objs.end(), cueObj) - objs.begin());
        std::vector<uintptr_t> others;
        for (uintptr_t o : objs)
            if (o != cueObj) others.push_back(o);
        if (others.size() < 2) return;

        // Copies start after the type pointer (offset 8): a heap copy containing it would be found by
        // later scans as a fake ball.
        const int limit = static_cast<int>(std::min<int64_t>(d.ball.delta + 0x100, 0x1000)) & ~3;
        const int words = (limit - 8) / 4;
        std::vector<uint32_t> cue(words);
        std::vector<std::vector<uint32_t>> rest(others.size(), std::vector<uint32_t>(words));
        if (!scan::ReadBytes(cueObj + 8, cue.data(), words * 4)) return;
        for (size_t i = 0; i < others.size(); ++i)
            if (!scan::ReadBytes(others[i] + 8, rest[i].data(), words * 4)) return;

        auto sensible = [](uint32_t v) {
            float f;
            memcpy(&f, &v, sizeof(f));
            return v < 0x10000 || (std::isfinite(f) && std::fabs(f) > 1e-3f && std::fabs(f) < 1e4f);
        };
        for (int w = 0; w < words && d.cueFields.size() < 8; ++w)
        {
            const int off = 8 + w * 4;
            if (off >= d.ball.delta - 0x10 && off < d.ball.delta + 0x40) continue;
            const uint32_t v = rest[0][w];
            if (cue[w] == v || !sensible(cue[w]) || !sensible(v)) continue;
            bool same = true;
            for (const auto& r : rest) same = same && r[w] == v;
            if (same) d.cueFields.push_back({ off, cue[w] });
        }
    }

    // ---- camera / aim --------------------------------------------------------------

    std::vector<uintptr_t> Targets(const Anchor& a)
    {
        std::vector<uintptr_t> out;
        auto it = g_hits.find(Enc(g_base + a.rva));
        if (it != g_hits.end())
            for (uintptr_t o : it->second)
                if (!OnOurStack(o)) out.push_back(o + a.delta);
        return out;
    }

    // Camera candidates rebuilt from the profile wait here for a frame: they're only installed if their
    // balls land on balls in the picture (a wrong match must never replace a working camera).
    std::vector<cam::Candidate> g_pendingCam;
    ULONGLONG                   g_pendingCamSince = 0;
    ULONGLONG                   g_camRejectUntil = 0;

    // Every saved camera (one per view) is rebuilt. All of them join the camera family, so the view
    // watchdog can switch between them; the one matching the current picture is checked and used now.
    bool ApplyCamera(const Data& d)
    {
        std::vector<cam::Candidate> cands;
        for (const Data::CamAnchor& ca : d.cams)
        {
            const std::vector<uintptr_t> as = Targets(ca.a);
            const std::vector<uintptr_t> bs = ca.split ? Targets(ca.b) : std::vector<uintptr_t>{ 0 };
            std::vector<cam::Candidate> mine;
            for (uintptr_t a : as)
                for (uintptr_t b : bs)
                {
                    if (mine.size() >= 4000) break;
                    cam::Candidate c;
                    c.split = ca.split;
                    c.a = a; c.ta = ca.ta;
                    c.b = b; c.tb = ca.tb; c.invertB = ca.inv;
                    mine.push_back(c);
                }
            if (mine.size() <= 16) cam::AddToFamily(mine);  // a type with many instances is checked per view instead
            cands.insert(cands.end(), mine.begin(), mine.end());
        }
        if (cands.empty()) return false;
        g_pendingCam = std::move(cands);
        g_pendingCamSince = 0;  // request the frame from Tick (once the balls are at rest)
        return true;
    }

    // Tick side of ApplyCamera.
    void CheckPendingCamera(ULONGLONG now)
    {
        if (g_pendingCam.empty() || cam::Busy()) return;
        if (!predict::AtRest()) return;  // a rolling ball / follow camera makes the picture useless
        if (!g_pendingCamSince || (!cam::FrameReady(3) && now - g_pendingCamSince > 3000))
        {
            cam::RequestFrame(3);
            g_pendingCamSince = now;
            return;
        }
        if (!cam::FrameReady(3)) return;

        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const size_t n = g_pendingCam.size();
        if (cam::InstallChecked(std::move(g_pendingCam), size.x, size.y, 3, 35.0f))
        {
            g_profileCamA = cam::CurrentCandidate()->a;
            SetStatus("Camera from the profile matches the screen (%zu candidates checked)", n);
        }
        else
        {
            g_camRejectUntil = now + 60000;
            SetStatus("The saved camera doesn't match the screen - run Find camera (F4) to replace it");
        }
        g_pendingCam.clear();
    }

    bool ApplyAim(const Data& d)
    {
        if (!d.aim.Ok()) return false;
        for (uintptr_t a : Targets(d.aim))
        {
            float x = 0, y = 0, z = 0;
            scan::ReadFloat(a, x);
            scan::ReadFloat(a + 4, y);
            scan::ReadFloat(a + 8, z);
            const auto kind = static_cast<autofind::AimKind>(d.aimKind);
            const float second = kind == autofind::AimKind::Vec2 ? y : z;
            const bool angle = kind == autofind::AimKind::Radians || kind == autofind::AimKind::Degrees;
            if (angle ? std::isfinite(x) : std::fabs(std::sqrt(x * x + second * second) - 1) < 0.02f)
            {
                autofind::Found& f = autofind::MutableFound();
                f.aim = a;
                f.aimKind = kind;
                return true;
            }
        }
        return false;
    }

    // ---- jobs ----------------------------------------------------------------------

    bool PrepareBuild()
    {
        InitModule();
        const autofind::Found& f = autofind::GetFound();
        g_ballChoices.clear();
        g_camAChoices.clear();
        g_camBChoices.clear();
        g_aimChoices.clear();
        g_knownBallPos.clear();

        g_ballBuilds.clear();
        g_knownBalls.clear();
        // Only a ball list that F3 itself found is trusted as the reference: a list that came from the
        // profile may already be polluted, and judging types against it would just confirm the junk.
        if (f.cue && f.ballCount && f.ballObjects.empty())
        {
            for (int i = 0; i < f.ballCount; ++i)
                if (const uintptr_t a = autofind::BallPositionAddress(i)) g_knownBallPos.insert(a);
            g_knownBallPos.insert(f.cue);
            for (const autofind::TableBall& b : autofind::TableBalls()) g_knownBalls.push_back({ b.x, b.z });

            // The cue ball's position exists in ~20 copies (physics body, scene node, render data...),
            // each in a different kind of object. Try the type of every copy: the right one holds just
            // the balls, a generic one (a plain 3D node) also holds decorations, lights, the table...
            float cur[3] = {};
            scan::ReadBytes(f.cue, cur, sizeof(cur));
            std::vector<uintptr_t> copies = { f.cue };
            for (const autofind::Candidate& c : autofind::CueCandidates())
            {
                float v[3] = {};
                if (copies.size() >= 24 || c.address == f.cue || c.second != f.cueSecond || !scan::ReadBytes(c.address, v, sizeof(v)))
                    continue;
                // Copies can differ by rounding (physics vs scene node), so compare with a tolerance.
                if (std::fabs(v[0] - cur[0]) < 1e-4f && std::fabs(v[1] - cur[1]) < 1e-4f && std::fabs(v[2] - cur[2]) < 1e-4f)
                    copies.push_back(c.address);
            }
            for (uintptr_t a : copies)
            {
                BallBuild bb{ a, BackSearch(a) };
                g_ballChoices.insert(g_ballChoices.end(), bb.choices.begin(), bb.choices.end());
                if (!bb.choices.empty()) g_ballBuilds.push_back(std::move(bb));
            }
        }
        // The camera in use may be a copy without an owning object (e.g. in driver memory); any
        // equivalent copy that does have one will do. Cameras of other views (the family) are kept too.
        g_camBuilds.clear();
        auto addCamBuild = [&](size_t index, const cam::Candidate& c) {
            for (const CamBuild& o : g_camBuilds)
                if (o.c.a == c.a && o.c.b == c.b && o.c.split == c.split && o.c.ta == c.ta) return;
            CamBuild cb;
            cb.index = index;
            cb.c = c;
            cb.a = BackSearch(c.a, 0x10000, 24);
            if (c.split) cb.b = BackSearch(c.b, 0x10000, 24);
            if (!cb.a.empty() && (!c.split || !cb.b.empty())) g_camBuilds.push_back(std::move(cb));
        };
        for (size_t i : cam::Equivalents(24)) addCamBuild(i, cam::Candidates()[i]);
        for (const cam::Candidate& c : cam::Family()) addCamBuild(SIZE_MAX, c);
        for (const CamBuild& cb : g_camBuilds)
        {
            g_camAChoices.insert(g_camAChoices.end(), cb.a.begin(), cb.a.end());
            g_camBChoices.insert(g_camBChoices.end(), cb.b.begin(), cb.b.end());
        }
        // Same for the aim: any candidate holding the same value right now is a copy of it.
        g_aimBuilds.clear();
        if (f.aim && !predict::GetPersist().aimFromCamera)
        {
            float cur[3] = {};
            scan::ReadBytes(f.aim, cur, sizeof(cur));
            std::vector<std::pair<uintptr_t, autofind::AimKind>> copies = { { f.aim, f.aimKind } };
            for (const autofind::Candidate& c : autofind::AimCandidates())
            {
                float v[3] = {};
                if (c.address == f.aim || copies.size() >= 24 || !scan::ReadBytes(c.address, v, sizeof(v))) continue;
                // Compare the vector part (x and its second component) under this candidate's own layout.
                const float a2 = c.second ? v[c.second / 4] : 0, b2 = f.aimKind == autofind::AimKind::Vec2 ? cur[1] : cur[2];
                if (std::fabs(v[0] - cur[0]) < 1e-4f && std::fabs(a2 - (c.second ? b2 : 0)) < 1e-4f)
                    copies.emplace_back(c.address, c.aimKind);
            }
            for (const auto& [addr, kind] : copies)
            {
                AimBuild ab{ addr, kind, BackSearch(addr) };
                if (!ab.choices.empty()) g_aimBuilds.push_back(std::move(ab));
            }
            for (const AimBuild& ab : g_aimBuilds)
                g_aimChoices.insert(g_aimChoices.end(), ab.choices.begin(), ab.choices.end());
        }

        std::vector<uint64_t> values;
        for (const auto* list : { &g_ballChoices, &g_camAChoices, &g_camBChoices, &g_aimChoices })
            for (const Choice& c : *list) values.push_back(c.value);
        if (values.empty()) return false;
        StartScan(Job::Build, values);
        return true;
    }

    // The choice whose objects contain `target` (at the same offset), preferring the rarest type.
    // The owner of a value is normally the object whose type pointer comes *nearest* before it; a type
    // further back is just a neighbour in memory (with the 64 KB camera search that picked unrelated
    // objects). So: the smallest offset wins, ties go to the rarer type.
    bool PickContaining(const std::vector<Choice>& choices, uintptr_t target, Anchor& out)
    {
        int64_t bestDelta = INT64_MAX;
        size_t bestCount = SIZE_MAX;
        for (const Choice& c : choices)
        {
            const auto& objs = g_hits[c.value];
            if (std::find(objs.begin(), objs.end(), target - c.delta) == objs.end()) continue;
            if (c.delta < bestDelta || (c.delta == bestDelta && objs.size() < bestCount))
                bestDelta = c.delta, bestCount = objs.size(), out = { Enc(c.value) - g_base, c.delta };
        }
        return bestDelta != INT64_MAX;
    }

    void FinishBuild()
    {
        Data d = g_data;  // parts that can't be rebuilt now keep their old anchors
        ExeIdentity(d.exeSize, d.exeTime);
        const autofind::Found& f = autofind::GetFound();
        std::string parts;

        if (!g_ballBuilds.empty())
        {
            // "A ball" = an object of the type that holds (almost) only balls. For every copy of the cue
            // ball and every type around it: how many of its objects sit exactly on a known ball
            // (matches), and what share of its objects do (precision)? Junk objects - decorations,
            // things at the origin - pull precision down, so a generic node type loses to the ball type.
            auto onKnownBall = [&](uintptr_t pos) {
                float x, z;
                if (!scan::ReadFloat(pos, x) || !scan::ReadFloat(pos + f.cueSecond, z)) return false;
                for (const auto& [kx, kz] : g_knownBalls)
                    if (std::fabs(kx - x) < 1e-4f && std::fabs(kz - z) < 1e-4f) return true;
                return false;
            };
            int bestMatch = 0;
            float bestScore = 0, bestPrecision = 0;
            size_t bestObjs = 0;
            Choice best{};
            uintptr_t bestCue = 0;
            for (const BallBuild& bb : g_ballBuilds)
                for (const Choice& c : bb.choices)
                {
                    const auto& objs = g_hits[c.value];
                    if (objs.empty() || std::find(objs.begin(), objs.end(), bb.cue - c.delta) == objs.end()) continue;
                    int m = 0;
                    for (uintptr_t o : objs) m += onKnownBall(o + c.delta) ? 1 : 0;
                    const float precision = static_cast<float>(m) / objs.size();
                    const float score = m * precision * precision;
                    logs::Write(logs::Channel::Balls, "Profile: candidate type exe+0x%llX +0x%llX: %zu objects, %d on known balls (precision %.2f)",
                                static_cast<unsigned long long>(Enc(c.value) - g_base), static_cast<unsigned long long>(c.delta),
                                objs.size(), m, precision);
                    if (score > bestScore)
                        bestScore = score, bestMatch = m, bestPrecision = precision, bestObjs = objs.size(), best = c, bestCue = bb.cue;
                }
            if (bestMatch >= 3 && bestPrecision >= 0.6f)
            {
                d.ball = { Enc(best.value) - g_base, best.delta };
                d.layout = f.cueSecond;
                float h = NAN;
                if (f.cueSecond == 8) scan::ReadFloat(f.cue + 4, h);
                d.height = h;
                d.radius = f.ballRadius;
                autofind::MutableFound().cue = bestCue;  // the copy that lives in the chosen object type
                const uintptr_t cueObj = bestCue - best.delta;
                if (ApplyBalls(g_hits[best.value], d))
                {
                    const autofind::Found& nf = autofind::GetFound();
                    ComputeCueFields(nf.ballObjects, cueObj, d);
                }
                parts += "balls ";
                logs::Write(logs::Channel::Balls, "Profile: ball type exe+0x%llX, position at +0x%llX, %d of %zu objects on known balls (precision %.2f), %zu cue fields",
                            static_cast<unsigned long long>(d.ball.rva), static_cast<unsigned long long>(d.ball.delta), bestMatch,
                            bestObjs, bestPrecision, d.cueFields.size());
            }
            else
            {
                logs::Write(logs::Channel::Balls, "Profile: no object type holds mostly balls (best %d matches, precision %.2f) - "
                            "keeping this session's balls, nothing saved for them", bestMatch, bestPrecision);
                d.ball = {};  // don't keep an older, worse ball type around
                d.cueFields.clear();
            }
        }

        if (cam::Found() || !cam::Family().empty())
        {
            // One anchor per camera that can be found again: the current view's (switching to an
            // anchorable copy of it if needed) and those of other views in the family.
            std::vector<Data::CamAnchor> cams;
            bool currentAnchored = false;
            for (const CamBuild& cb : g_camBuilds)
            {
                Data::CamAnchor ca;
                if (!PickContaining(cb.a, cb.c.a, ca.a) || (cb.c.split && !PickContaining(cb.b, cb.c.b, ca.b))) continue;
                ca.split = cb.c.split;
                ca.ta = cb.c.ta;
                ca.tb = cb.c.tb;
                ca.inv = cb.c.invertB;
                if (cb.index != SIZE_MAX && !currentAnchored)
                {
                    cam::Use(cb.index);  // use the copy that can be found again
                    g_profileCamA = cb.c.a;
                    currentAnchored = true;
                }
                if (std::find(cams.begin(), cams.end(), ca) != cams.end()) continue;
                cams.push_back(ca);
                logs::Write(logs::Channel::Camera, "Profile: camera anchored via %s (type exe+0x%llX +0x%llX)", cam::Describe(cb.c).c_str(),
                            static_cast<unsigned long long>(ca.a.rva), static_cast<unsigned long long>(ca.a.delta));
            }
            // Never keep older anchors for cameras we no longer use: the watchdog would "restore" them
            // and replace the good camera (that's exactly what broke the overlay after a shot).
            d.cams = cams;
            if (!currentAnchored) g_profileCamA = 0;
            if (!cams.empty()) parts += std::to_string(cams.size()) + (cams.size() == 1 ? " camera " : " cameras ");
            else
                logs::Write(logs::Channel::Camera, "Profile: none of %zu camera copies sits in an object with a type pointer - "
                            "the camera will need F4 next session", g_camBuilds.size());
        }

        for (const AimBuild& ab : g_aimBuilds)
        {
            Anchor a;
            if (!PickContaining(ab.choices, ab.addr, a)) continue;
            d.aim = a;
            d.aimKind = static_cast<int>(ab.kind);
            if (ab.addr != f.aim)  // switch to the copy that can be found again
            {
                autofind::Found& mf = autofind::MutableFound();
                mf.aim = ab.addr;
                mf.aimKind = ab.kind;
            }
            parts += "aim ";
            break;
        }

        g_data = d;
        g_haveData = d.ball.Ok() || !d.cams.empty() || d.aim.Ok();
        Save();
        SetStatus(parts.empty() ? "Saved settings, but no values could be anchored (they'll need the Auto-Finds next time)"
                                : "Saved: %s- these are found automatically next time", parts.c_str());
    }

    ULONGLONG g_lastFullResolve = 0;

    void StartResolve(bool initial, bool quick = false)
    {
        InitModule();
        std::vector<uint64_t> values;
        for (const Anchor* a : { &g_data.ball, &g_data.aim })
            if (a->Ok()) values.push_back(Enc(g_base + a->rva));
        for (const Data::CamAnchor& ca : g_data.cams)
            for (const Anchor* a : { &ca.a, &ca.b })
                if (a->Ok()) values.push_back(Enc(g_base + a->rva));
        if (values.empty()) return;
        g_initialResolve = initial;
        g_lastResolve = GetTickCount64();
        if (!quick || g_hot.empty()) g_lastFullResolve = g_lastResolve;
        StartScan(Job::Resolve, values, quick);
    }

    bool CameraBroken()
    {
        if (g_data.cams.empty() || !g_pendingCam.empty() || GetTickCount64() < g_camRejectUntil) return false;
        const cam::Candidate* c = cam::CurrentCandidate();
        if (!c) return !cam::Busy() && !autofind::Active();
        if (c->a != g_profileCamA) return false;  // a camera found some other way (F4, view switch) is left alone
        // Still fine if its object still has the type of one of the saved cameras.
        for (const Data::CamAnchor& ca : g_data.cams)
            if (StartsWith(c->a - ca.a.delta, g_base + ca.a.rva) &&
                (!c->split || !ca.b.Ok() || StartsWith(c->b - ca.b.delta, g_base + ca.b.rva)))
                return false;
        return true;
    }

    bool AimBroken()
    {
        if (!g_data.aim.Ok() || predict::GetPersist().aimFromCamera) return false;
        const autofind::Found& f = autofind::GetFound();
        return !f.aim || !StartsWith(f.aim - g_data.aim.delta, g_base + g_data.aim.rva);
    }

    void FinishResolve()
    {
        std::string got;
        const autofind::Found before = autofind::GetFound();
        bool missing = false;
        if (g_data.ball.Ok())
        {
            if (ApplyBalls(g_hits[Enc(g_base + g_data.ball.rva)], g_data))
            {
                if (g_initialResolve || autofind::GetFound().ballCount != before.ballCount)
                    got += std::to_string(autofind::GetFound().ballCount) + " balls ";
            }
            else if (g_ballTypeJunk && !g_quick)
            {
                // Bad type saved by an older version: drop it so it can't keep coming back.
                g_data.ball = {};
                g_data.cueFields.clear();
                Save();
                SetStatus("The saved ball type also covers non-ball objects - run Find all balls (F3) to save a better one");
            }
            else missing = true;
        }
        if (g_initialResolve || CameraBroken())
        {
            if (ApplyCamera(g_data)) got += "camera (checking against the screen) ";
            else missing = missing || !g_data.cams.empty();
        }
        if (g_initialResolve || AimBroken())
        {
            if (ApplyAim(g_data)) got += "aim ";
            else missing = missing || g_data.aim.Ok();
        }
        // A quick scan of the usual regions missed something: the objects moved elsewhere, look everywhere.
        if (missing && g_quick)
        {
            const bool initial = g_initialResolve;
            g_initialResolve = false;
            StartResolve(initial, false);
            return;
        }
        if (g_initialResolve)
            SetStatus(got.empty() ? "Profile loaded, but nothing was found yet (start a game, or re-run the Auto-Finds)"
                                  : "Profile loaded: found %s", got.c_str());
        else if (!got.empty())
            SetStatus("Re-found %s", got.c_str());
        g_initialResolve = false;
    }

    void Load()
    {
        InitModule();
        FILE* f = nullptr;
        if (fopen_s(&f, ProfilePath().c_str(), "r") || !f) return;

        Data d;
        Data::CamAnchor legacy;
        predict::Persist p = predict::GetPersist();
        char line[512];
        while (fgets(line, sizeof(line), f))
        {
            char* eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            const std::string key = line;
            const char* v = eq + 1;
            auto u64 = [&] { return strtoull(v, nullptr, 0); };
            auto i64 = [&] { return strtoll(v, nullptr, 0); };
            auto flt = [&] { return static_cast<float>(strtod(v, nullptr)); };
            if (key == "exe_size") d.exeSize = u64();
            else if (key == "exe_time") d.exeTime = u64();
            else if (key == "ball_rva") d.ball.rva = u64();
            else if (key == "ball_delta") d.ball.delta = i64();
            else if (key == "layout") d.layout = static_cast<int>(i64());
            else if (key == "height") d.height = flt();
            else if (key == "radius") d.radius = flt();
            else if (key == "cue_rank") d.cueRank = static_cast<int>(i64());
            else if (key == "cue_field")
            {
                int off = 0;
                unsigned val = 0;
                if (sscanf_s(v, "%i:%x", &off, &val) == 2) d.cueFields.push_back({ off, val });
            }
            else if (key == "camera")  // a_rva,a_delta,b_rva,b_delta,split,ta,tb,inv
            {
                unsigned long long arva = 0, adelta = 0, brva = 0, bdelta = 0;
                int split = 0, ta = 0, tb = 0, inv = 0;
                if (sscanf_s(v, "%llx,%llx,%llx,%llx,%d,%d,%d,%d", &arva, &adelta, &brva, &bdelta, &split, &ta, &tb, &inv) == 8)
                {
                    Data::CamAnchor ca;
                    ca.a = { arva, static_cast<int64_t>(adelta) };
                    ca.b = { brva, static_cast<int64_t>(bdelta) };
                    ca.split = split, ca.ta = ta, ca.tb = tb, ca.inv = inv;
                    d.cams.push_back(ca);
                }
            }
            // The single camera of older profiles (kept so they still load).
            else if (key == "cam_a_rva") legacy.a.rva = u64();
            else if (key == "cam_a_delta") legacy.a.delta = i64();
            else if (key == "cam_b_rva") legacy.b.rva = u64();
            else if (key == "cam_b_delta") legacy.b.delta = i64();
            else if (key == "cam_split") legacy.split = i64() != 0;
            else if (key == "cam_ta") legacy.ta = i64() != 0;
            else if (key == "cam_tb") legacy.tb = i64() != 0;
            else if (key == "cam_inv") legacy.inv = i64() != 0;
            else if (key == "aim_rva") d.aim.rva = u64();
            else if (key == "aim_delta") d.aim.delta = i64();
            else if (key == "aim_kind") d.aimKind = static_cast<int>(i64());
            else if (key == "aim_from_camera") p.aimFromCamera = i64() != 0;
            else if (key == "aim_map") p.aimMap = static_cast<int>(i64());
            else if (key == "auto_aim_map") p.autoAimMap = i64() != 0;
            else if (key == "reverse_aim") p.reverseAim = i64() != 0;
            else if (key == "restitution") p.restitution = flt();
            else if (key == "spin_fit")
            {
                float* f = p.spinFit;
                sscanf_s(v, "%f,%f,%f,%f,%f,%f,%f,%f", &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7]);
            }
            else if (key == "swap_axes") p.swapAxes = i64() != 0;
            else if (key == "flip_h") p.flipH = i64() != 0;
            else if (key == "flip_v") p.flipV = i64() != 0;
            else if (key.rfind("cushion", 0) == 0 && key.size() == 8) p.cushion[(key[7] - '0') & 3] = flt();
            else if (key.rfind("pocket", 0) == 0 && key.size() == 7)
            {
                float x = NAN, z = NAN;
                if (sscanf_s(v, "%f,%f", &x, &z) == 2) p.pocket[(key[6] - '0') % 6][0] = x, p.pocket[(key[6] - '0') % 6][1] = z;
            }
        }
        fclose(f);
        if (legacy.a.Ok() && d.cams.empty()) d.cams.push_back(legacy);

        predict::SetPersist(p);  // table measurements and settings don't depend on the exe build

        uint64_t size = 0, time = 0;
        ExeIdentity(size, time);
        if (d.exeSize != size || d.exeTime != time)
        {
            SetStatus("The game was updated since the profile was saved - run the Auto-Finds again (table settings kept)");
            return;
        }
        g_data = d;
        g_haveData = d.ball.Ok() || !d.cams.empty() || d.aim.Ok();
        if (g_haveData)
        {
            SetStatus("Profile loaded - finding the balls/camera/aim...");
            StartResolve(true);
        }
    }
}  // namespace

bool Save()
{
    FILE* f = nullptr;
    if (fopen_s(&f, ProfilePath().c_str(), "w") || !f) return false;
    const Data& d = g_data;
    fprintf(f, "# Pool Trainer profile - type pointers are exe-relative, so these survive restarts.\n");
    fprintf(f, "exe_size=%llu\nexe_time=%llu\n", static_cast<unsigned long long>(d.exeSize), static_cast<unsigned long long>(d.exeTime));
    if (d.ball.Ok())
    {
        fprintf(f, "ball_rva=0x%llX\nball_delta=0x%llX\nlayout=%d\nheight=%.9g\nradius=%.9g\ncue_rank=%d\n",
                static_cast<unsigned long long>(d.ball.rva), static_cast<unsigned long long>(d.ball.delta), d.layout, d.height, d.radius, d.cueRank);
        for (const CueField& c : d.cueFields) fprintf(f, "cue_field=0x%X:%X\n", c.offset, c.value);
    }
    for (const Data::CamAnchor& ca : d.cams)  // a_rva,a_delta,b_rva,b_delta,split,ta,tb,inv
        fprintf(f, "camera=%llx,%llx,%llx,%llx,%d,%d,%d,%d\n", static_cast<unsigned long long>(ca.a.rva),
                static_cast<unsigned long long>(ca.a.delta), static_cast<unsigned long long>(ca.b.rva),
                static_cast<unsigned long long>(ca.b.delta), ca.split, ca.ta, ca.tb, ca.inv);
    if (d.aim.Ok())
        fprintf(f, "aim_rva=0x%llX\naim_delta=0x%llX\naim_kind=%d\n", static_cast<unsigned long long>(d.aim.rva),
                static_cast<unsigned long long>(d.aim.delta), d.aimKind);

    const predict::Persist p = predict::GetPersist();
    fprintf(f, "aim_from_camera=%d\naim_map=%d\nauto_aim_map=%d\nreverse_aim=%d\n", p.aimFromCamera, p.aimMap, p.autoAimMap, p.reverseAim);
    for (int s = 0; s < 4; ++s)
        if (std::isfinite(p.cushion[s])) fprintf(f, "cushion%d=%.9g\n", s, p.cushion[s]);
    if (std::isfinite(p.restitution)) fprintf(f, "restitution=%.9g\n", p.restitution);
    fprintf(f, "spin_fit=%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\n", p.spinFit[0], p.spinFit[1], p.spinFit[2], p.spinFit[3],
            p.spinFit[4], p.spinFit[5], p.spinFit[6], p.spinFit[7]);
    for (int i = 0; i < 6; ++i)
        if (std::isfinite(p.pocket[i][0])) fprintf(f, "pocket%d=%.9g,%.9g\n", i, p.pocket[i][0], p.pocket[i][1]);
    fprintf(f, "swap_axes=%d\nflip_h=%d\nflip_v=%d\n", p.swapAxes, p.flipH, p.flipV);
    fclose(f);
    Log("Profile saved to %s", ProfilePath().c_str());
    return true;
}

void Tick()
{
    if (!g_started)
    {
        g_started = true;
        ULONG_PTR lo = 0, hi = 0;
        GetCurrentThreadStackLimits(&lo, &hi);
        g_rtStackLow = lo;
        g_rtStackHigh = hi;
        Load();
    }

    if (g_resultReady && !g_busy)
    {
        g_resultReady = false;
        if (g_job == Job::Build) FinishBuild();
        else if (g_job == Job::Resolve) FinishResolve();
        g_job = Job::None;
    }

    if (!autofind::Active()) CheckPendingCamera(GetTickCount64());

    // Don't compete with a running Auto-Find (it uses the scanner and moves the values).
    if (g_busy || autofind::Active() || scan::Busy() || cam::Busy()) return;

    if (g_pendingBuild)
    {
        g_pendingBuild = false;
        if (!PrepareBuild()) Save();  // nothing to anchor, but keep the settings
        return;
    }

    {
        float x, z;
        const autofind::Found& cf = autofind::GetFound();
        if (cf.cue && autofind::ReadCue(x, z)) g_lastCueX = x, g_lastCueZ = z;
    }

    // Settings / table measurements changed (aim calibration, new cushion bounces...): save soon, since
    // closing the game doesn't give the DLL a chance to save on the way out.
    const ULONGLONG now = GetTickCount64();
    {
        static ULONGLONG lastPersistCheck = 0;
        static predict::Persist lastPersist;
        static bool havePersist = false;
        if (now - lastPersistCheck > 2000)
        {
            lastPersistCheck = now;
            const predict::Persist p = predict::GetPersist();
            if (havePersist && memcmp(&p, &lastPersist, sizeof(p)) != 0) Save();
            lastPersist = p;
            havePersist = true;
        }
    }

    // Watchdog: tracked objects that no longer start with their type pointer were freed or replaced.
    if (!g_haveData || now - g_lastCheck < 1000) return;
    g_lastCheck = now;

    bool lost = false;
    const autofind::Found& f = autofind::GetFound();
    if (g_data.ball.Ok())
    {
        if (f.ballObjects.empty()) lost = true;
        for (uintptr_t o : f.ballObjects)
            if (!StartsWith(o, g_base + g_data.ball.rva)) { lost = true; break; }
    }
    lost = lost || CameraBroken() || AimBroken();
    if (now - g_lastFullResolve > 120000)
        StartResolve(false, false);  // occasional full look, for objects that moved to new memory
    else if ((lost && now - g_lastResolve > 1000) || now - g_lastResolve > 20000)
        StartResolve(false, true);
}

void OnFound() { g_pendingBuild = true; }

void Refind()
{
    if (g_haveData) StartResolve(true);
    else SetStatus("Nothing saved yet - run the Auto-Finds once first");
}

void Shutdown()
{
    if (g_worker.joinable()) g_worker.join();
    if (g_started) Save();
}

const char* Status() { return g_status; }
bool        Busy() { return g_busy; }
}  // namespace profile
