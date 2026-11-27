#include <Windows.h>
#include <shellapi.h>
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "autofind.h"
#include "camera.h"
#include "gl_hook.h"
#include "godot.h"
#include "log.h"
#include "menu.h"
#include "prediction.h"
#include "profile.h"
#include "scanner.h"
#include "speedhack.h"

namespace menu
{
namespace
{
    using scan::ScanType;
    using scan::ValueType;

    struct Entry
    {
        char      desc[64] = "No description";
        uintptr_t address = 0;
        ValueType type = ValueType::Int32;
        bool      frozen = false;
        uint64_t  frozenRaw = 0;
        char      edit[64] = "";
    };

    constexpr size_t kMaxShown = 2000;  // results listed in the UI; the scan itself keeps all of them
    const ImVec4 kRed{ 0.86f, 0.20f, 0.22f, 1.0f };
    const ImVec4 kGreen{ 0.35f, 0.85f, 0.45f, 1.0f };
    const ImVec4 kYellow{ 0.95f, 0.80f, 0.30f, 1.0f };

    std::vector<Entry>        g_table;
    std::vector<scan::Result> g_view;
    unsigned                  g_viewGeneration = ~0u;

    int   g_valueType = static_cast<int>(ValueType::Int32);
    int   g_scanType = static_cast<int>(ScanType::Exact);
    char  g_value[64] = "";
    char  g_value2[64] = "";
    char  g_manualAddr[32] = "";
    int   g_manualType = static_cast<int>(ValueType::Int32);
    float g_speed = 1.0f;

    // F8 recorder: writes the found values + cheat table to logs\recording_*.csv.
    FILE*       g_rec = nullptr;
    std::string g_recPath;
    ULONGLONG   g_recStart = 0, g_recLast = 0;
    size_t      g_recColumns = 0;
    int         g_recBalls = 0;

    void AddToTable(uintptr_t address, ValueType type, const char* desc = nullptr)
    {
        Entry e;
        e.address = address;
        e.type = type;
        if (desc) snprintf(e.desc, sizeof(e.desc), "%s", desc);
        g_table.push_back(e);
    }

    bool TypeCombo(const char* label, int* index)
    {
        bool changed = false;
        if (ImGui::BeginCombo(label, scan::TypeName(static_cast<ValueType>(*index))))
        {
            for (int i = 0; i < static_cast<int>(ValueType::Count); ++i)
                if (ImGui::Selectable(scan::TypeName(static_cast<ValueType>(i)), i == *index))
                    *index = i, changed = true;
            ImGui::EndCombo();
        }
        return changed;
    }

    void RefreshView()
    {
        if (scan::Busy() || g_viewGeneration == scan::Generation()) return;
        const size_t n = scan::IsSnapshot() ? 0 : std::min(scan::ResultCount(), kMaxShown);
        g_view.resize(n);
        g_view.resize(scan::GetResults(0, n, g_view.data()));
        g_viewGeneration = scan::Generation();
    }

    void StartRecording()
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char name[64];
        snprintf(name, sizeof(name), "recording_%02d%02d%02d.csv", t.wHour, t.wMinute, t.wSecond);
        g_recPath = logs::Path(name);
        if (fopen_s(&g_rec, g_recPath.c_str(), "w") || !g_rec)
        {
            g_rec = nullptr;
            return;
        }

        const autofind::Found& f = autofind::GetFound();
        g_recBalls = f.ballCount;
        g_recColumns = g_table.size();
        fprintf(g_rec, "t_ms,speed,cue_a,cue_b,aim_a,aim_b");
        for (int i = 0; i < g_recBalls; ++i) fprintf(g_rec, ",ball%d_a,ball%d_b", i, i);
        for (const Entry& e : g_table) fprintf(g_rec, ",\"%s @%s\"", e.desc, scan::FormatAddress(e.address).c_str());
        fputc('\n', g_rec);
        g_recStart = g_recLast = GetTickCount64();
        Log("Recording to %s", g_recPath.c_str());
        predict::LogCurrent();  // so the recording can be checked against what was predicted
    }

    void StopRecording()
    {
        if (!g_rec) return;
        fclose(g_rec);
        g_rec = nullptr;
        Log("Recording stopped (%s)", g_recPath.c_str());
    }

    void RecordRow()
    {
        const ULONGLONG now = GetTickCount64();
        if (!g_rec || now - g_recLast < 33) return;  // ~30 rows per second
        g_recLast = now;

        float a = 0, b = 0;
        fprintf(g_rec, "%llu,%.2f", now - g_recStart, speedhack::GetSpeed());
        if (autofind::ReadCue(a, b)) fprintf(g_rec, ",%.6g,%.6g", a, b); else fprintf(g_rec, ",,");
        if (autofind::ReadAim(a, b)) fprintf(g_rec, ",%.6g,%.6g", a, b); else fprintf(g_rec, ",,");
        for (int i = 0; i < g_recBalls; ++i)
            if (autofind::ReadBall(i, a, b)) fprintf(g_rec, ",%.6g,%.6g", a, b); else fprintf(g_rec, ",,");
        for (size_t i = 0; i < g_recColumns; ++i)
        {
            uint64_t raw = 0;
            if (i < g_table.size() && scan::ReadRaw(g_table[i].address, g_table[i].type, raw))
                fprintf(g_rec, ",%s", scan::FormatValue(g_table[i].type, raw).c_str());
            else
                fprintf(g_rec, ",");
        }
        fputc('\n', g_rec);
    }

    void DrawResults()
    {
        RefreshView();
        const ValueType type = scan::CurrentType();

        if (!scan::HasScanned())
            ImGui::TextDisabled("No scan yet");
        else if (scan::IsSnapshot())
            ImGui::Text("Snapshot of %zu values - change it in game, then Next Scan", scan::ResultCount());
        else
            ImGui::Text("Found: %zu%s", scan::ResultCount(), scan::ResultCount() > kMaxShown ? " (showing first 2000)" : "");

        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
        if (!ImGui::BeginTable("results", 3, flags, ImVec2(0, -ImGui::GetFrameHeightWithSpacing())))
            return;

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Address");
        ImGui::TableSetupColumn("Value");
        ImGui::TableSetupColumn("Previous");
        ImGui::TableHeadersRow();

        if (!scan::Busy())
        {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(g_view.size()));
            while (clipper.Step())
            {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
                {
                    const scan::Result& r = g_view[i];
                    uint64_t raw = 0;
                    const bool readable = scan::ReadRaw(r.address, type, raw);
                    const std::string addr = scan::FormatAddress(r.address);

                    ImGui::PushID(i);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    // Green = inside a module (static address, survives restarts), like Cheat Engine.
                    const bool isStatic = addr.find('+') != std::string::npos;
                    if (isStatic) ImGui::PushStyleColor(ImGuiCol_Text, kGreen);
                    ImGui::Selectable(addr.c_str(), false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick);
                    if (isStatic) ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        AddToTable(r.address, type);
                    if (ImGui::BeginPopupContextItem("ctx"))
                    {
                        if (ImGui::MenuItem("Add to cheat table")) AddToTable(r.address, type);
                        if (ImGui::MenuItem("Copy address"))
                        {
                            char hex[32];
                            snprintf(hex, sizeof(hex), "%llX", static_cast<unsigned long long>(r.address));
                            ImGui::SetClipboardText(hex);
                        }
                        ImGui::EndPopup();
                    }

                    ImGui::TableNextColumn();
                    const bool changed = readable && raw != r.previous;
                    if (changed) ImGui::PushStyleColor(ImGuiCol_Text, kRed);
                    ImGui::TextUnformatted(readable ? scan::FormatValue(type, raw).c_str() : "??");
                    if (changed) ImGui::PopStyleColor();

                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(scan::FormatValue(type, r.previous).c_str());
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndTable();
        ImGui::TextDisabled("Double-click a result to add it to the cheat table");
    }

    void DrawScanControls()
    {
        const bool busy = scan::Busy() || autofind::Active();
        const bool scanned = scan::HasScanned();

        // Keep the scan type valid for the current phase.
        const ScanType st = static_cast<ScanType>(g_scanType);
        if (!scanned && !scan::AllowedOnFirstScan(st)) g_scanType = static_cast<int>(ScanType::Exact);
        if (scanned && st == ScanType::Unknown) g_scanType = static_cast<int>(ScanType::Exact);
        if (scanned) g_valueType = static_cast<int>(scan::CurrentType());  // Auto-Find may have scanned another type

        ImGui::BeginDisabled(busy);
        if (!scanned)
        {
            if (ImGui::Button("First Scan", ImVec2(110, 0)))
                scan::StartFirstScan(static_cast<ValueType>(g_valueType), static_cast<ScanType>(g_scanType), g_value, g_value2);
        }
        else
        {
            if (ImGui::Button("Next Scan", ImVec2(110, 0)))
                scan::StartNextScan(static_cast<ScanType>(g_scanType), g_value, g_value2);
            ImGui::SameLine();
            if (ImGui::Button("New Scan", ImVec2(110, 0)))
                scan::Reset();
            ImGui::BeginDisabled(scan::IsSnapshot());
            if (ImGui::Button("Save values", ImVec2(110, 0)))
                scan::MarkSaved();
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Remember the current values for 'Changed/Unchanged since saved'.\n"
                                  "Without saving, those compare against the first scan.");
        }

        ImGui::Spacing();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##scantype", scan::ScanName(static_cast<ScanType>(g_scanType))))
        {
            for (int i = 0; i < static_cast<int>(ScanType::Count); ++i)
            {
                const ScanType s = static_cast<ScanType>(i);
                const bool valid = scanned ? s != ScanType::Unknown : scan::AllowedOnFirstScan(s);
                if (valid && ImGui::Selectable(scan::ScanName(s), i == g_scanType))
                    g_scanType = i;
            }
            ImGui::EndCombo();
        }

        const ScanType cur = static_cast<ScanType>(g_scanType);
        if (scan::NeedsValue(cur))
        {
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##value", "Value", g_value, sizeof(g_value));
        }
        if (scan::NeedsSecondValue(cur))
        {
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##value2", "and", g_value2, sizeof(g_value2));
        }

        ImGui::BeginDisabled(scanned);
        ImGui::SetNextItemWidth(-1);
        TypeCombo("##valuetype", &g_valueType);
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::Spacing();
        if (scan::Busy())
        {
            ImGui::ProgressBar(scan::Progress(), ImVec2(-1, 0));
            if (!autofind::Active() && ImGui::Button("Cancel", ImVec2(-1, 0))) scan::Cancel();
        }
        else if (scan::LastError()[0])
        {
            ImGui::TextColored(kRed, "%s", scan::LastError());
        }
        else if (scanned)
        {
            ImGui::TextDisabled("Last scan: %.2fs", scan::LastScanSeconds());
        }
        if (autofind::Active())
            ImGui::TextColored(kYellow, "Auto-Find is using the scanner");

        ImGui::Separator();
        ImGui::TextWrapped("Tip: score is probably 4 Bytes; ball positions/speeds and cue power are usually Float. "
                           "Unknown value? Use 'Unknown initial value', then Increased/Decreased/Unchanged as it changes in game.");
    }

    void DrawScannerTab()
    {
        ImGui::BeginChild("left", ImVec2(ImGui::GetContentRegionAvail().x * 0.58f, 0));
        DrawResults();
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("right");
        DrawScanControls();
        ImGui::EndChild();
    }

    void DrawCheatTable()
    {
        // Manual add
        ImGui::SetNextItemWidth(160);
        ImGui::InputTextWithHint("##addr", "Address (hex)", g_manualAddr, sizeof(g_manualAddr), ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(100);
        TypeCombo("##mtype", &g_manualType);
        ImGui::SameLine();
        if (ImGui::Button("Add address") && g_manualAddr[0])
            AddToTable(static_cast<uintptr_t>(strtoull(g_manualAddr, nullptr, 16)), static_cast<ValueType>(g_manualType));
        ImGui::SameLine();
        if (ImGui::Button("Clear table")) g_table.clear();

        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY;
        if (!ImGui::BeginTable("cheattable", 6, flags))
            return;
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Freeze", ImGuiTableColumnFlags_WidthFixed, 50);
        ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 80);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 24);
        ImGui::TableHeadersRow();

        int remove = -1;
        for (int i = 0; i < static_cast<int>(g_table.size()); ++i)
        {
            Entry& e = g_table[i];
            uint64_t raw = 0;
            const bool readable = scan::ReadRaw(e.address, e.type, raw);

            ImGui::PushID(i);
            ImGui::TableNextRow();

            ImGui::TableNextColumn();
            if (ImGui::Checkbox("##freeze", &e.frozen) && e.frozen)
                e.frozenRaw = raw;

            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1);
            ImGui::InputText("##desc", e.desc, sizeof(e.desc));

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(scan::FormatAddress(e.address).c_str());

            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1);
            int t = static_cast<int>(e.type);
            if (TypeCombo("##type", &t))
            {
                e.type = static_cast<ValueType>(t);
                e.frozen = false;
            }

            ImGui::TableNextColumn();
            const std::string shown = readable ? scan::FormatValue(e.type, raw) : "??";
            if (ImGui::Selectable(shown.c_str()))
            {
                snprintf(e.edit, sizeof(e.edit), "%s", shown.c_str());
                ImGui::OpenPopup("edit");
            }
            if (ImGui::BeginPopup("edit"))
            {
                ImGui::Text("New value for %s", e.desc);
                if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
                const bool enter = ImGui::InputText("##newval", e.edit, sizeof(e.edit), ImGuiInputTextFlags_EnterReturnsTrue);
                if (enter || ImGui::Button("Set"))
                {
                    uint64_t value = 0;
                    if (scan::ParseValue(e.type, e.edit, value))
                    {
                        scan::WriteRaw(e.address, e.type, value);
                        e.frozenRaw = value;  // a frozen entry keeps the new value
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::EndPopup();
            }

            ImGui::TableNextColumn();
            if (ImGui::SmallButton("X")) remove = i;
            ImGui::PopID();
        }
        ImGui::EndTable();

        if (remove >= 0) g_table.erase(g_table.begin() + remove);
    }

    void DrawCandidates(const char* id, const std::vector<autofind::Candidate>& cands, bool aim)
    {
        if (cands.empty() || !ImGui::TreeNode(id, "Other candidates (%zu)", cands.size()))
            return;
        const autofind::Found& f = autofind::GetFound();
        for (size_t i = 0; i < std::min<size_t>(cands.size(), 15); ++i)
        {
            const autofind::Candidate& c = cands[i];
            float a = 0, b = 0;
            scan::ReadFloat(c.address, a);
            if (c.second) scan::ReadFloat(c.address + c.second, b);

            ImGui::PushID(static_cast<int>(i));
            const bool current = c.address == (aim ? f.aim : f.cue);
            if (ImGui::SmallButton(current ? "using" : "use"))
                aim ? autofind::UseAim(c) : autofind::UseCue(c);
            ImGui::SameLine();
            ImGui::Text("%3d  %-26s %10.4g %10.4g  %s", c.score, scan::FormatAddress(c.address).c_str(), a, b,
                        aim ? autofind::AimKindName(c.aimKind) : "");
            if (!c.note.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", c.note.c_str());
            ImGui::PopID();
        }
        ImGui::TreePop();
    }

    void DrawAutoFind()
    {
        const bool active = autofind::Active();
        const autofind::Found& f = autofind::GetFound();

        ImGui::TextWrapped("Each Auto-Find walks you through a few in-game actions. Close the menu (Insert), do what the "
                           "yellow prompt says and press F6. F7 cancels. F1/F2/F3 start them without the menu. "
                           "Everything is written to the logs folder.");

        // Profile: found values are remembered and re-found automatically.
        ImGui::Text("Profile");
        ImGui::SameLine(110);
        if (profile::Busy()) ImGui::TextColored(kYellow, "finding...");
        else ImGui::TextWrapped("%s", profile::Status());
        if (ImGui::Button("Re-find now (F5)", ImVec2(150, 0))) profile::Refind();
        ImGui::SameLine();
        if (ImGui::Button("Save profile", ImVec2(130, 0))) profile::Save();
        ImGui::Spacing();

        ImGui::BeginDisabled(active || scan::Busy());
        if (ImGui::Button("Find cue ball", ImVec2(140, 0))) autofind::Start(autofind::Kind::CuePlace);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Uses ball-in-hand: you move the cue ball while placing it. No shots needed.");
        ImGui::SameLine();
        if (ImGui::Button("Cue ball by shot", ImVec2(140, 0))) autofind::Start(autofind::Kind::CueBall);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Shoot the cue ball into open space twice (only if the game doesn't reset it).");
        ImGui::SameLine();
        if (ImGui::Button("Find aim", ImVec2(140, 0))) autofind::Start(autofind::Kind::Aim);
        ImGui::SameLine();
        ImGui::BeginDisabled(!f.cue);
        if (ImGui::Button("Find all balls", ImVec2(140, 0))) autofind::Start(autofind::Kind::Balls);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!f.cue || !f.ballCount);
        if (ImGui::Button("Find camera", ImVec2(140, 0))) autofind::Start(autofind::Kind::Camera);
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::TextDisabled("Auto-Find uses the scanner, so it replaces any scan in progress. Find the cue ball before the balls.");

        if (active)
        {
            ImGui::Separator();
            ImGui::Text("%s - step %d/%d", autofind::Title(), autofind::StepIndex() + 1, autofind::StepCount());
            if (autofind::WaitingForPlayer())
                ImGui::TextColored(kYellow, "%s", autofind::Prompt());
            else
                ImGui::TextDisabled("Working...");
            if (scan::Busy()) ImGui::ProgressBar(scan::Progress(), ImVec2(-1, 0));
            if (cam::Busy()) ImGui::ProgressBar(cam::Progress(), ImVec2(-1, 0));
            if (ImGui::Button("Next (F6)", ImVec2(110, 0))) autofind::Next();
            ImGui::SameLine();
            if (ImGui::Button("Cancel (F7)", ImVec2(110, 0))) autofind::Cancel();
        }
        if (autofind::Status()[0])
            ImGui::TextWrapped("%s", autofind::Status());

        ImGui::Separator();
        float a = 0, b = 0;

        ImGui::Text("Cue ball");
        ImGui::SameLine(110);
        if (f.cue)
        {
            const bool ok = autofind::ReadCue(a, b);
            ImGui::Text("%s  (+%d)   %s", scan::FormatAddress(f.cue).c_str(), f.cueSecond, ok ? "" : "unreadable");
            if (ok) { ImGui::SameLine(); ImGui::TextColored(kGreen, "%.4f, %.4f", a, b); }
            ImGui::SameLine();
            if (ImGui::SmallButton("to table##cue"))
            {
                AddToTable(f.cue, ValueType::Float, "Cue ball A");
                AddToTable(f.cue + f.cueSecond, ValueType::Float, "Cue ball B");
            }
        }
        else
        {
            ImGui::TextDisabled("not found yet");
        }
        DrawCandidates("cuecands", autofind::CueCandidates(), false);

        ImGui::Text("Aim");
        ImGui::SameLine(110);
        if (f.aim)
        {
            ImGui::Text("%s  %s", scan::FormatAddress(f.aim).c_str(), autofind::AimKindName(f.aimKind));
            ImGui::SameLine();
            ImGui::TextColored(kGreen, "%s", autofind::AimText().c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("to table##aim"))
                AddToTable(f.aim, ValueType::Float, "Aim");
        }
        else
        {
            ImGui::TextDisabled("not found yet");
        }
        DrawCandidates("aimcands", autofind::AimCandidates(), true);

        ImGui::Text("Balls");
        ImGui::SameLine(110);
        if (f.ballCount)
        {
            if (f.ballPtrArray)
                ImGui::Text("%d via pointer array %s, pos at +0x%llX", f.ballCount, scan::FormatAddress(f.ballPtrArray).c_str(),
                            static_cast<unsigned long long>(f.ballPosOffset));
            else
                ImGui::Text("%d at %s, stride 0x%zX", f.ballCount, scan::FormatAddress(f.ballBase).c_str(), f.ballStride);
            if (ImGui::TreeNode("ball positions"))
            {
                for (int i = 0; i < f.ballCount; ++i)
                {
                    if (autofind::ReadBall(i, a, b)) ImGui::Text("%2d%s  %10.4f %10.4f", i, i == f.cueIndex ? "*" : " ", a, b);
                    else                             ImGui::Text("%2d   ??", i);
                }
                ImGui::TreePop();
            }
        }
        else
        {
            ImGui::TextDisabled("not found yet");
        }

        ImGui::Text("Camera");
        ImGui::SameLine(110);
        if (cam::Found())
            ImGui::TextColored(kGreen, "%s", cam::Describe(cam::Candidates()[cam::Current()]).c_str());
        else
            ImGui::TextDisabled(cam::Busy() ? "searching..." : "not found yet");
        if (!cam::Busy() && !cam::Candidates().empty() &&
            ImGui::TreeNode("camcands", "Camera candidates (%zu) - pick another if the rings miss the balls", cam::Candidates().size()))
        {
            for (size_t i = 0; i < std::min<size_t>(cam::Candidates().size(), 15); ++i)
            {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton(i == cam::Current() ? "using" : "use")) cam::Use(i);
                ImGui::SameLine();
                ImGui::TextUnformatted(cam::Describe(cam::Candidates()[i]).c_str());
                ImGui::PopID();
            }
            ImGui::TreePop();
        }

        ImGui::Separator();
        if (ImGui::Button("Write report", ImVec2(130, 0))) autofind::WriteReport();
        ImGui::SameLine();
        if (ImGui::Button(g_rec ? "Stop recording (F8)" : "Record (F8)", ImVec2(160, 0)))
            g_rec ? StopRecording() : StartRecording();
        ImGui::SameLine();
        if (ImGui::Button("Open logs folder", ImVec2(150, 0)))
            ShellExecuteA(nullptr, "open", logs::Folder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (g_rec) ImGui::TextColored(kRed, "Recording to %s", g_recPath.c_str());
    }

    void DrawSpeedhack()
    {
        ImGui::TextWrapped("Scales the game's clock (QueryPerformanceCounter, GetTickCount, timeGetTime). "
                           "Slow it down to line up shots, speed it up to fast-forward ball rolls.");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::SliderFloat("##speed", &g_speed, 0.1f, 10.0f, "%.2fx", ImGuiSliderFlags_Logarithmic))
            speedhack::SetSpeed(g_speed);

        for (float preset : { 0.25f, 0.5f, 1.0f, 2.0f, 5.0f })
        {
            char label[16];
            snprintf(label, sizeof(label), "%gx", preset);
            if (ImGui::Button(label, ImVec2(60, 0)))
                speedhack::SetSpeed(g_speed = preset);
            ImGui::SameLine();
        }
        ImGui::NewLine();
    }

    void DrawMisc()
    {
        ImGui::Text("Hotkeys");
        ImGui::BulletText("Insert - show / hide this menu");
        ImGui::BulletText("F1 / F2 / F3 / F4 - start Find cue ball / aim / all balls / camera");
        ImGui::BulletText("F5 - re-find the saved balls / camera / aim now");
        ImGui::BulletText("F6 / F7 - Auto-Find next step / cancel");
        ImGui::BulletText("F8 - start / stop recording values to CSV");
        ImGui::BulletText("F9 - show / hide the shot prediction minimap");
        ImGui::BulletText("F10 - show / hide the prediction drawn on the table");
        ImGui::BulletText("F11 - save logs\\overlay_check.bmp (the frame with where the trainer thinks each ball is)");
        ImGui::BulletText("End - unload the trainer");
        ImGui::Spacing();
        ImGui::Text("Logs: %s", logs::Folder().c_str());
        ImGui::Text("Cheat table rows: %zu   Speed: %.2fx", g_table.size(), speedhack::GetSpeed());
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, kRed);
        if (ImGui::Button("Unload trainer", ImVec2(160, 0)))
            overlay::g_unloadRequested = true;
        ImGui::PopStyleColor();
    }
}  // namespace

void ApplyStyle()
{
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 6;
    s.FrameRounding = 4;
    s.GrabRounding = 4;
    s.TabRounding = 4;
    s.WindowBorderSize = 1;

    ImVec4* c = s.Colors;
    const ImVec4 red = kRed;
    const ImVec4 redDim{ 0.55f, 0.12f, 0.14f, 1.0f };
    const ImVec4 redHover{ 0.70f, 0.16f, 0.18f, 1.0f };
    c[ImGuiCol_WindowBg] = { 0.08f, 0.08f, 0.09f, 0.96f };
    c[ImGuiCol_ChildBg] = { 0.10f, 0.10f, 0.11f, 1.0f };
    c[ImGuiCol_Border] = { 0.30f, 0.12f, 0.13f, 1.0f };
    c[ImGuiCol_FrameBg] = { 0.16f, 0.16f, 0.18f, 1.0f };
    c[ImGuiCol_FrameBgHovered] = { 0.22f, 0.18f, 0.19f, 1.0f };
    c[ImGuiCol_FrameBgActive] = { 0.28f, 0.18f, 0.19f, 1.0f };
    c[ImGuiCol_TitleBg] = redDim;
    c[ImGuiCol_TitleBgActive] = red;
    c[ImGuiCol_CheckMark] = red;
    c[ImGuiCol_SliderGrab] = red;
    c[ImGuiCol_SliderGrabActive] = redHover;
    c[ImGuiCol_Button] = redDim;
    c[ImGuiCol_ButtonHovered] = redHover;
    c[ImGuiCol_ButtonActive] = red;
    c[ImGuiCol_Header] = redDim;
    c[ImGuiCol_HeaderHovered] = redHover;
    c[ImGuiCol_HeaderActive] = red;
    c[ImGuiCol_Tab] = redDim;
    c[ImGuiCol_TabHovered] = redHover;
    c[ImGuiCol_TabActive] = red;
    c[ImGuiCol_PlotHistogram] = red;
    c[ImGuiCol_TableHeaderBg] = { 0.18f, 0.12f, 0.13f, 1.0f };
}

void Draw()
{
    predict::DrawWorld();
    ImGui::SetNextWindowSize(ImVec2(760, 540), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Pool Trainer   [Insert] hide   [End] unload"))
    {
        ImGui::End();
        return;
    }

    if (ImGui::BeginTabBar("tabs"))
    {
        if (ImGui::BeginTabItem("Engine"))      { gd::DrawTab();    ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Scanner"))     { DrawScannerTab(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Auto-Find"))   { DrawAutoFind();   ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Prediction"))  { predict::DrawTab(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Cheat Table")) { DrawCheatTable(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Speedhack"))   { DrawSpeedhack();  ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Misc"))        { DrawMisc();       ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

// The last auto-find status stays on screen for 15 seconds after it changes.
static bool StatusFresh()
{
    static std::string last;
    static ULONGLONG changedAt = 0;
    if (last != autofind::Status())
    {
        last = autofind::Status();
        changedAt = GetTickCount64();
    }
    return !last.empty() && GetTickCount64() - changedAt < 15000;
}

static bool PromptVisible() { return autofind::Active() || g_rec != nullptr || StatusFresh(); }

bool HudVisible() { return PromptVisible() || predict::OverlayVisible() || predict::WorldVisible(); }

void Shutdown() { StopRecording(); }

void DrawHud()
{
    predict::DrawWorld();
    if (predict::OverlayVisible()) predict::DrawOverlay();
    if (!PromptVisible()) return;

    ImGui::SetNextWindowPos(ImVec2(10, 10));
    ImGui::SetNextWindowBgAlpha(0.8f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##hud", nullptr, flags))
    {
        ImGui::PushTextWrapPos(520);
        if (autofind::Active())
        {
            ImGui::Text("%s  %d/%d", autofind::Title(), autofind::StepIndex() + 1, autofind::StepCount());
            if (autofind::WaitingForPlayer())
                ImGui::TextColored(kYellow, "%s", autofind::Prompt());
            else
                ImGui::TextDisabled("Working...");
            if (scan::Busy()) ImGui::ProgressBar(scan::Progress(), ImVec2(300, 0));
            if (cam::Busy()) ImGui::ProgressBar(cam::Progress(), ImVec2(300, 0));
            ImGui::TextDisabled("F6 next   F7 cancel");
        }
        else if (StatusFresh())
        {
            ImGui::Text("%s", autofind::Status());
            ImGui::TextDisabled("Insert opens the menu");
        }
        if (g_rec) ImGui::TextColored(kRed, "REC  (F8 stops)");
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
}

void Tick()
{
    gd::Tick();
    autofind::Tick();
    profile::Tick();
    cam::Tick();
    predict::Tick();

    static bool f5Down = false;
    const bool f5 = (GetAsyncKeyState(VK_F5) & 0x8000) != 0;
    if (f5 && !f5Down && overlay::GameHasFocus()) profile::Refind();
    f5Down = f5;

    // F11: save the frame with where the trainer thinks every ball is (logs\overlay_check.bmp).
    static bool f11Down = false;
    const bool f11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
    if (f11 && !f11Down && overlay::GameHasFocus()) cam::RequestFrame(2);
    f11Down = f11;
    if (cam::FrameReady(2)) cam::WriteOverlayCheck();

    // Home: dump the Godot scene tree right now (e.g. mid-aim) to logs\godot_tree.txt.
    static bool homeDown = false;
    const bool home = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
    if (home && !homeDown && overlay::GameHasFocus()) gd::RequestDump();
    homeDown = home;

    static bool f8Down = false;
    const bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (f8 && !f8Down && overlay::GameHasFocus())
        g_rec ? StopRecording() : StartRecording();
    f8Down = f8;
    RecordRow();

    for (const Entry& e : g_table)
        if (e.frozen)
            scan::WriteRaw(e.address, e.type, e.frozenRaw);
}
}  // namespace menu
