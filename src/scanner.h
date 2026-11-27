#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Cheat Engine style in-process value scanner (first scan / next scan narrowing).
namespace scan
{
    enum class ValueType { Byte, Int16, Int32, Int64, Float, Double, Count };

    enum class ScanType
    {
        Exact, Bigger, Smaller, Between, Unknown,                     // first scan
        Increased, IncreasedBy, Decreased, DecreasedBy, Changed, Unchanged,  // next scan only
        ChangedSinceSaved, UnchangedSinceSaved,                       // compare against MarkSaved() / first scan
        Count
    };

    struct Result
    {
        uintptr_t address;
        uint64_t  previous;  // raw bytes of the value at the last scan
        uint64_t  saved;     // raw bytes at the first scan, or at the last MarkSaved()
    };

    const char* TypeName(ValueType t);
    const char* ScanName(ScanType s);
    size_t      TypeSize(ValueType t);
    bool        NeedsValue(ScanType s);
    bool        NeedsSecondValue(ScanType s);
    bool        AllowedOnFirstScan(ScanType s);

    // Scans run on a worker thread; poll Busy()/Progress() from the UI.
    bool StartFirstScan(ValueType type, ScanType st, const char* value, const char* value2);
    bool StartNextScan(ScanType st, const char* value, const char* value2);
    void Cancel();
    void Reset();
    void Shutdown();
    bool MarkSaved();  // remember every result's current value for the *SinceSaved scans
    // Writable game memory the scanner would search (its own storage, this DLL and the calling
    // thread's stack excluded), as base/size pairs.
    std::vector<std::pair<uintptr_t, size_t>> WritableRegions();

    // Synchronously narrows the results to `keep` (sorted ascending), updating each one's previous value.
    bool KeepAddresses(const std::vector<uintptr_t>& keep, const char* why);

    bool        Busy();
    float       Progress();
    bool        HasScanned();
    bool        IsSnapshot();  // after an "unknown initial value" scan, before the first next scan
    size_t      ResultCount();
    ValueType   CurrentType();
    const char* LastError();
    double      LastScanSeconds();
    unsigned    Generation();  // bumps whenever the result list changes

    // Copies up to count results starting at start. Only valid while !Busy().
    size_t GetResults(size_t start, size_t count, Result* out);

    // Memory helpers (exception safe).
    bool        ReadRaw(uintptr_t address, ValueType type, uint64_t& raw);
    bool        ReadBytes(uintptr_t address, void* out, size_t size);
    bool        ReadFloat(uintptr_t address, float& out);
    bool        WriteRaw(uintptr_t address, ValueType type, uint64_t raw);
    bool        ParseValue(ValueType type, const char* text, uint64_t& raw);
    std::string FormatValue(ValueType type, uint64_t raw);
    std::string FormatAddress(uintptr_t address);  // "game.exe+1A2B" when inside a module
}
