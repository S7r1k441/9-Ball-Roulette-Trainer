#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <type_traits>
#include <vector>

#include "log.h"
#include "scanner.h"

namespace scan
{
namespace
{
    constexpr size_t kChunk = 1 << 20;          // bytes read from the game per copy
    constexpr size_t kReserve = 32ull << 30;    // address space per storage array (committed lazily)
    constexpr size_t kCommitStep = 16ull << 20;

    // Growable array in its own VirtualAlloc reservation. The scanner skips these
    // reservations, otherwise our own copies of the searched values become "results".
    template <typename T>
    class VArray
    {
    public:
        VArray() { m_base = static_cast<T*>(VirtualAlloc(nullptr, kReserve, MEM_RESERVE, PAGE_READWRITE)); }
        ~VArray() { if (m_base) VirtualFree(m_base, 0, MEM_RELEASE); }
        VArray(const VArray&) = delete;
        VArray& operator=(const VArray&) = delete;

        // Returns room for n more elements, or nullptr when out of reserved space.
        T* Grow(size_t n)
        {
            const size_t need = (m_size + n) * sizeof(T);
            if (need > m_committed)
            {
                const size_t step = std::max(need - m_committed, kCommitStep);
                const size_t grow = (step + kCommitStep - 1) / kCommitStep * kCommitStep;
                if (!m_base || m_committed + grow > kReserve ||
                    !VirtualAlloc(reinterpret_cast<char*>(m_base) + m_committed, grow, MEM_COMMIT, PAGE_READWRITE))
                    return nullptr;
                m_committed += grow;
            }
            T* p = m_base + m_size;
            m_size += n;
            return p;
        }

        bool Push(const T& v)
        {
            T* p = Grow(1);
            if (p) *p = v;
            return p != nullptr;
        }

        void Resize(size_t n) { m_size = std::min(n, m_size); }

        void Clear()
        {
            if (m_committed) VirtualFree(m_base, m_committed, MEM_DECOMMIT);
            m_size = m_committed = 0;
        }

        T*     Data() const { return m_base; }
        size_t Size() const { return m_size; }
        void*  Base() const { return m_base; }

    private:
        T*     m_base = nullptr;
        size_t m_size = 0;
        size_t m_committed = 0;
    };

    struct Region
    {
        uintptr_t base;
        size_t    size;
        size_t    snapOffset;
    };

    struct Params
    {
        ScanType st = ScanType::Exact;
        bool     useSaved = false;  // compare against Result::saved instead of Result::previous
        int64_t  ia = 0, ib = 0;
        double   fa = 0, fb = 0, tol = 0;
    };

    VArray<Result>  g_resultsA, g_resultsB;
    VArray<Result>* g_results = &g_resultsA;
    VArray<Result>* g_next = &g_resultsB;
    VArray<uint8_t> g_snapshot;
    VArray<uint8_t> g_chunk;
    std::vector<Region> g_snapRegions;

    std::thread           g_worker;
    std::atomic<bool>     g_busy{ false };
    std::atomic<bool>     g_cancel{ false };
    std::atomic<uint64_t> g_done{ 0 }, g_total{ 1 };

    bool      g_scanned = false;
    bool      g_snapshotMode = false;
    size_t    g_snapshotCount = 0;
    ValueType g_type = ValueType::Int32;
    char      g_error[256] = "";
    double    g_lastSeconds = 0;
    uintptr_t g_stackLow = 0, g_stackHigh = 0;
    char      g_desc[256] = "";  // what the running scan is, for scans.log

    std::atomic<unsigned> g_generation{ 0 };

    bool SafeCopy(void* dst, const void* src, size_t n)
    {
        __try
        {
            memcpy(dst, src, n);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool IsFloat(ValueType t) { return t == ValueType::Float || t == ValueType::Double; }

    size_t Alignment(ValueType t)
    {
        return t == ValueType::Byte ? 1 : t == ValueType::Int16 ? 2 : 4;
    }

    bool IsOwnMemory(const MEMORY_BASIC_INFORMATION& mbi)
    {
        static HMODULE self = [] {
            HMODULE m = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&IsFloat), &m);
            return m;
        }();
        const void* ab = mbi.AllocationBase;
        if (ab == self || ab == g_resultsA.Base() || ab == g_resultsB.Base() || ab == g_snapshot.Base() || ab == g_chunk.Base())
            return true;
        const uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        return lo < g_stackHigh && lo + mbi.RegionSize > g_stackLow;  // the scan thread's own stack
    }

    std::vector<Region> CollectRegions()
    {
        std::vector<Region> regions;
        constexpr DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

        MEMORY_BASIC_INFORMATION mbi{};
        for (uintptr_t addr = 0x10000; addr < 0x7FFFFFFF0000ull; addr += mbi.RegionSize)
        {
            if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)))
                break;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & writable))
                continue;
            if (mbi.Type != MEM_PRIVATE && mbi.Type != MEM_IMAGE)  // skip mapped files, like CE's default
                continue;
            if (IsOwnMemory(mbi))
                continue;
            regions.push_back({ reinterpret_cast<uintptr_t>(mbi.BaseAddress), mbi.RegionSize, 0 });
        }
        return regions;
    }

    void SetError(const char* msg) { snprintf(g_error, sizeof(g_error), "%s", msg); }

    bool ParseNumber(ValueType t, const char* text, int64_t& i, double& f, double& tol)
    {
        if (!text) return false;
        while (*text == ' ') ++text;
        if (!*text) return false;

        char* end = nullptr;
        if (IsFloat(t))
        {
            f = strtod(text, &end);
            const char* dot = strchr(text, '.');
            const int decimals = dot && dot < end ? static_cast<int>(end - dot - 1) : 0;
            tol = 0.5 * std::pow(10.0, -decimals);  // "rounded" match, like CE's default
        }
        else
        {
            const bool hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
            i = strtoll(text, &end, hex ? 16 : 10);
        }
        if (end == text) return false;
        while (*end == ' ') ++end;
        return *end == '\0';
    }

    bool BuildParams(ValueType t, ScanType st, const char* v1, const char* v2, Params& p)
    {
        p.st = st;
        p.useSaved = st == ScanType::ChangedSinceSaved || st == ScanType::UnchangedSinceSaved;
        double unused = 0;
        if (NeedsValue(st) && !ParseNumber(t, v1, p.ia, p.fa, p.tol))
            return SetError("Invalid value"), false;
        if (NeedsSecondValue(st) && !ParseNumber(t, v2, p.ib, p.fb, unused))
            return SetError("Invalid second value"), false;
        return true;
    }

    template <typename T> uint64_t ToRaw(T v) { uint64_t r = 0; memcpy(&r, &v, sizeof(T)); return r; }
    template <typename T> T FromRaw(uint64_t r) { T v; memcpy(&v, &r, sizeof(T)); return v; }
    template <typename T> T Load(const uint8_t* p) { T v; memcpy(&v, p, sizeof(T)); return v; }

    template <typename T>
    bool Match(const Params& p, T cur, T prev)
    {
        if constexpr (std::is_floating_point_v<T>)
        {
            const double c = cur, pv = prev;
            if (std::isnan(c)) return false;
            switch (p.st)
            {
            case ScanType::Exact:       return std::fabs(c - p.fa) <= p.tol;
            case ScanType::Bigger:      return c > p.fa;
            case ScanType::Smaller:     return c < p.fa;
            case ScanType::Between:     return c >= p.fa && c <= p.fb;
            case ScanType::Increased:   return c > pv;
            case ScanType::IncreasedBy: return std::fabs(c - (pv + p.fa)) <= p.tol;
            case ScanType::Decreased:   return c < pv;
            case ScanType::DecreasedBy: return std::fabs(c - (pv - p.fa)) <= p.tol;
            case ScanType::Changed:
            case ScanType::ChangedSinceSaved:   return c != pv;
            case ScanType::Unchanged:
            case ScanType::UnchangedSinceSaved: return c == pv;
            default:                    return true;
            }
        }
        else
        {
            const T a = static_cast<T>(p.ia), b = static_cast<T>(p.ib);
            switch (p.st)
            {
            case ScanType::Exact:       return cur == a;
            case ScanType::Bigger:      return cur > a;
            case ScanType::Smaller:     return cur < a;
            case ScanType::Between:     return cur >= a && cur <= b;
            case ScanType::Increased:   return cur > prev;
            case ScanType::IncreasedBy: return cur == static_cast<T>(prev + a);
            case ScanType::Decreased:   return cur < prev;
            case ScanType::DecreasedBy: return cur == static_cast<T>(prev - a);
            case ScanType::Changed:
            case ScanType::ChangedSinceSaved:   return cur != prev;
            case ScanType::Unchanged:
            case ScanType::UnchangedSinceSaved: return cur == prev;
            default:                    return true;
            }
        }
    }

    template <typename F>
    void WithType(ValueType t, F&& f)
    {
        switch (t)
        {
        case ValueType::Byte:   f(uint8_t{}); break;
        case ValueType::Int16:  f(int16_t{}); break;
        case ValueType::Int32:  f(int32_t{}); break;
        case ValueType::Int64:  f(int64_t{}); break;
        case ValueType::Float:  f(float{}); break;
        case ValueType::Double: f(double{}); break;
        default: break;
        }
    }

    // Walks a region in chunks, calling fn(address, pointerToCopiedBytes, bytesValidFromThere).
    template <typename F>
    void ForEachChunk(const Region& r, F&& fn)
    {
        for (size_t off = 0; off < r.size && !g_cancel; off += kChunk)
        {
            const size_t len = std::min(kChunk + 8, r.size - off);  // small overlap for values on the seam
            if (SafeCopy(g_chunk.Data(), reinterpret_cast<void*>(r.base + off), len))
                fn(off, len);
            g_done += std::min(kChunk, r.size - off);
        }
    }

    template <typename T>
    bool FirstScanValues(const std::vector<Region>& regions, const Params& p, size_t align)
    {
        for (const Region& r : regions)
        {
            bool full = false;
            ForEachChunk(r, [&](size_t off, size_t len) {
                const size_t limit = std::min(kChunk, len);
                for (size_t i = 0; i < limit && i + sizeof(T) <= len && !full; i += align)
                {
                    const T v = Load<T>(g_chunk.Data() + i);
                    if (Match<T>(p, v, v) && !g_next->Push({ r.base + off + i, ToRaw(v), ToRaw(v) }))
                        full = true;
                }
            });
            if (full) return SetError("Too many results - use a more specific first scan"), false;
            if (g_cancel) return false;
        }
        return true;
    }

    bool FirstScanSnapshot(const std::vector<Region>& regions, size_t align)
    {
        for (const Region& r : regions)
        {
            if (g_cancel) return false;
            const size_t offset = g_snapshot.Size();
            uint8_t* dst = g_snapshot.Grow(r.size);
            if (!dst) return SetError("Out of snapshot space"), false;

            if (SafeCopy(dst, reinterpret_cast<void*>(r.base), r.size))
            {
                g_snapRegions.push_back({ r.base, r.size, offset });
                g_snapshotCount += r.size / align;
            }
            else
            {
                g_snapshot.Resize(offset);
            }
            g_done += r.size;
        }
        return true;
    }

    template <typename T>
    bool NextScanSnapshot(const Params& p, size_t align)
    {
        for (const Region& r : g_snapRegions)
        {
            const uint8_t* snap = g_snapshot.Data() + r.snapOffset;
            bool full = false;
            ForEachChunk(r, [&](size_t off, size_t len) {
                const size_t limit = std::min(kChunk, len);
                for (size_t i = 0; i < limit && i + sizeof(T) <= len && !full; i += align)
                {
                    const T cur = Load<T>(g_chunk.Data() + i);
                    const T first = Load<T>(snap + off + i);
                    if (Match<T>(p, cur, first) && !g_next->Push({ r.base + off + i, ToRaw(cur), ToRaw(first) }))
                        full = true;
                }
            });
            if (full) return SetError("Too many results"), false;
            if (g_cancel) return false;
        }
        return true;
    }

    template <typename T>
    bool NextScanResults(const Params& p)
    {
        const Result* res = g_results->Data();
        const size_t count = g_results->Size();
        for (size_t i = 0; i < count; ++i)
        {
            if ((i & 0xFFFF) == 0)
            {
                if (g_cancel) return false;
                g_done = i;
            }
            T cur;
            if (!SafeCopy(&cur, reinterpret_cast<void*>(res[i].address), sizeof(T)))
                continue;  // memory was freed since the last scan
            const T ref = FromRaw<T>(p.useSaved ? res[i].saved : res[i].previous);
            if (Match<T>(p, cur, ref) && !g_next->Push({ res[i].address, ToRaw(cur), res[i].saved }))
                return SetError("Too many results"), false;
        }
        return true;
    }

    void RunWorker(bool first, Params p)
    {
        ULONG_PTR lo = 0, hi = 0;
        GetCurrentThreadStackLimits(&lo, &hi);
        g_stackLow = lo;
        g_stackHigh = hi;

        const auto start = std::chrono::steady_clock::now();
        const size_t align = Alignment(g_type);
        bool ok = false;
        g_next->Clear();

        if (first)
        {
            const std::vector<Region> regions = CollectRegions();
            uint64_t total = 0;
            for (const Region& r : regions) total += r.size;
            g_total = std::max<uint64_t>(total, 1);

            if (p.st == ScanType::Unknown)
            {
                ok = FirstScanSnapshot(regions, align);
                g_snapshotMode = ok;
            }
            else
            {
                WithType(g_type, [&](auto tag) { ok = FirstScanValues<decltype(tag)>(regions, p, align); });
            }
        }
        else if (g_snapshotMode)
        {
            uint64_t total = 0;
            for (const Region& r : g_snapRegions) total += r.size;
            g_total = std::max<uint64_t>(total, 1);
            WithType(g_type, [&](auto tag) { ok = NextScanSnapshot<decltype(tag)>(p, align); });
            if (ok)
            {
                g_snapshotMode = false;
                g_snapshot.Clear();
                g_snapRegions.clear();
                g_snapshotCount = 0;
            }
        }
        else
        {
            g_total = std::max<uint64_t>(g_results->Size(), 1);
            WithType(g_type, [&](auto tag) { ok = NextScanResults<decltype(tag)>(p); });
        }

        if (ok)
        {
            if (!g_snapshotMode)
            {
                std::swap(g_results, g_next);
                g_next->Clear();
            }
            g_scanned = true;
            g_error[0] = '\0';
        }
        else
        {
            g_next->Clear();
            if (g_cancel && !g_error[0]) SetError("Scan cancelled");
            if (first)  // a half-finished first scan is useless
            {
                g_snapshot.Clear();
                g_snapRegions.clear();
                g_snapshotCount = 0;
                g_snapshotMode = false;
            }
        }

        g_lastSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        logs::Write(logs::Channel::Scan, "%s -> %s%zu (%.2fs)%s%s", g_desc, g_snapshotMode ? "snapshot of " : "",
                    ResultCount(), g_lastSeconds, g_error[0] ? "  ERROR: " : "", g_error);
        ++g_generation;
        g_busy = false;
    }

    bool Launch(bool first, const Params& p)
    {
        if (g_busy) return false;
        if (g_worker.joinable()) g_worker.join();
        g_cancel = false;
        g_done = 0;
        g_total = 1;
        g_busy = true;
        if (!g_chunk.Size() && !g_chunk.Grow(kChunk + 8))
        {
            g_busy = false;
            return SetError("Could not allocate scan buffer"), false;
        }
        g_worker = std::thread(RunWorker, first, p);
        return true;
    }
}  // namespace

const char* TypeName(ValueType t)
{
    static const char* names[] = { "Byte", "2 Bytes", "4 Bytes", "8 Bytes", "Float", "Double" };
    return t < ValueType::Count ? names[static_cast<int>(t)] : "?";
}

const char* ScanName(ScanType s)
{
    static const char* names[] = { "Exact value", "Bigger than...", "Smaller than...", "Value between...",
                                   "Unknown initial value", "Increased value", "Increased value by...",
                                   "Decreased value", "Decreased value by...", "Changed value", "Unchanged value",
                                   "Changed since saved", "Unchanged since saved" };
    return s < ScanType::Count ? names[static_cast<int>(s)] : "?";
}

size_t TypeSize(ValueType t)
{
    static const size_t sizes[] = { 1, 2, 4, 8, 4, 8 };
    return t < ValueType::Count ? sizes[static_cast<int>(t)] : 4;
}

bool NeedsValue(ScanType s)
{
    return s == ScanType::Exact || s == ScanType::Bigger || s == ScanType::Smaller || s == ScanType::Between ||
           s == ScanType::IncreasedBy || s == ScanType::DecreasedBy;
}

bool NeedsSecondValue(ScanType s) { return s == ScanType::Between; }
bool AllowedOnFirstScan(ScanType s) { return s <= ScanType::Unknown; }

bool StartFirstScan(ValueType type, ScanType st, const char* value, const char* value2)
{
    if (g_busy || !AllowedOnFirstScan(st)) return false;
    Reset();
    Params p;
    if (!BuildParams(type, st, value, value2, p)) return false;
    g_type = type;
    snprintf(g_desc, sizeof(g_desc), "FIRST %s | %s | '%s' '%s'", TypeName(type), ScanName(st), value ? value : "",
             value2 ? value2 : "");
    return Launch(true, p);
}

bool StartNextScan(ScanType st, const char* value, const char* value2)
{
    if (g_busy || !g_scanned || st == ScanType::Unknown) return false;
    Params p;
    if (!BuildParams(g_type, st, value, value2, p)) return false;
    snprintf(g_desc, sizeof(g_desc), "NEXT  %s | %s | '%s' '%s' (from %zu)", TypeName(g_type), ScanName(st),
             value ? value : "", value2 ? value2 : "", ResultCount());
    return Launch(false, p);
}

bool MarkSaved()
{
    if (g_busy || !g_scanned || g_snapshotMode) return false;
    Result* res = g_results->Data();
    for (size_t i = 0, n = g_results->Size(); i < n; ++i)
        res[i].saved = res[i].previous;
    logs::Write(logs::Channel::Scan, "MARK  saved values of %zu results", g_results->Size());
    return true;
}

std::vector<std::pair<uintptr_t, size_t>> WritableRegions()
{
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    g_stackLow = lo;
    g_stackHigh = hi;

    std::vector<std::pair<uintptr_t, size_t>> out;
    for (const Region& r : CollectRegions())
        out.emplace_back(r.base, r.size);
    return out;
}

bool KeepAddresses(const std::vector<uintptr_t>& keep, const char* why)
{
    if (g_busy || !g_scanned || g_snapshotMode) return false;
    const size_t before = g_results->Size();
    g_next->Clear();
    const Result* res = g_results->Data();
    size_t k = 0;
    for (size_t i = 0; i < before && k < keep.size(); ++i)
    {
        while (k < keep.size() && keep[k] < res[i].address) ++k;
        if (k == keep.size() || keep[k] != res[i].address) continue;
        uint64_t cur = 0;
        if (!SafeCopy(&cur, reinterpret_cast<void*>(res[i].address), TypeSize(g_type))) continue;
        if (!g_next->Push({ res[i].address, cur, res[i].saved }))
        {
            g_next->Clear();
            return SetError("Out of result space"), false;
        }
    }
    std::swap(g_results, g_next);
    g_next->Clear();
    ++g_generation;
    logs::Write(logs::Channel::Scan, "KEEP  %s (from %zu) -> %zu", why, before, g_results->Size());
    return true;
}

void Cancel() { g_cancel = true; }

void Reset()
{
    if (g_busy) return;
    g_resultsA.Clear();
    g_resultsB.Clear();
    g_snapshot.Clear();
    g_snapRegions.clear();
    g_snapshotCount = 0;
    g_snapshotMode = false;
    g_scanned = false;
    g_error[0] = '\0';
    ++g_generation;
}

void Shutdown()
{
    g_cancel = true;
    if (g_worker.joinable()) g_worker.join();
}

bool        Busy() { return g_busy; }
float       Progress() { return static_cast<float>(static_cast<double>(g_done) / static_cast<double>(g_total)); }
bool        HasScanned() { return g_scanned; }
bool        IsSnapshot() { return g_snapshotMode; }
size_t      ResultCount() { return g_snapshotMode ? g_snapshotCount : g_results->Size(); }
ValueType   CurrentType() { return g_type; }
const char* LastError() { return g_error; }
double      LastScanSeconds() { return g_lastSeconds; }
unsigned    Generation() { return g_generation; }

size_t GetResults(size_t start, size_t count, Result* out)
{
    if (g_busy || g_snapshotMode || start >= g_results->Size()) return 0;
    count = std::min(count, g_results->Size() - start);
    memcpy(out, g_results->Data() + start, count * sizeof(Result));
    return count;
}

bool ReadRaw(uintptr_t address, ValueType type, uint64_t& raw)
{
    raw = 0;
    return SafeCopy(&raw, reinterpret_cast<void*>(address), TypeSize(type));
}

bool ReadBytes(uintptr_t address, void* out, size_t size)
{
    return address >= 0x10000 && SafeCopy(out, reinterpret_cast<void*>(address), size);
}

bool ReadFloat(uintptr_t address, float& out)
{
    return ReadBytes(address, &out, sizeof(out));
}

bool WriteRaw(uintptr_t address, ValueType type, uint64_t raw)
{
    void* p = reinterpret_cast<void*>(address);
    const size_t n = TypeSize(type);
    if (SafeCopy(p, &raw, n)) return true;

    DWORD old = 0;
    if (!VirtualProtect(p, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    const bool ok = SafeCopy(p, &raw, n);
    VirtualProtect(p, n, old, &old);
    return ok;
}

bool ParseValue(ValueType type, const char* text, uint64_t& raw)
{
    int64_t i = 0;
    double f = 0, tol = 0;
    if (!ParseNumber(type, text, i, f, tol)) return false;
    switch (type)
    {
    case ValueType::Float:  raw = ToRaw(static_cast<float>(f)); break;
    case ValueType::Double: raw = ToRaw(f); break;
    default:                raw = static_cast<uint64_t>(i); break;  // little-endian: low bytes are the value
    }
    return true;
}

std::string FormatValue(ValueType type, uint64_t raw)
{
    char buf[64];
    switch (type)
    {
    case ValueType::Byte:   snprintf(buf, sizeof(buf), "%u", FromRaw<uint8_t>(raw)); break;
    case ValueType::Int16:  snprintf(buf, sizeof(buf), "%d", FromRaw<int16_t>(raw)); break;
    case ValueType::Int32:  snprintf(buf, sizeof(buf), "%d", FromRaw<int32_t>(raw)); break;
    case ValueType::Int64:  snprintf(buf, sizeof(buf), "%lld", FromRaw<int64_t>(raw)); break;
    case ValueType::Float:  snprintf(buf, sizeof(buf), "%.6g", FromRaw<float>(raw)); break;
    case ValueType::Double: snprintf(buf, sizeof(buf), "%.10g", FromRaw<double>(raw)); break;
    default:                buf[0] = '\0'; break;
    }
    return buf;
}

std::string FormatAddress(uintptr_t address)
{
    char buf[MAX_PATH + 32];
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &mod))
    {
        char path[MAX_PATH];
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        snprintf(buf, sizeof(buf), "%s+%llX", name ? name + 1 : path,
                 static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(mod)));
    }
    else
    {
        snprintf(buf, sizeof(buf), "%llX", static_cast<unsigned long long>(address));
    }
    return buf;
}
}  // namespace scan
