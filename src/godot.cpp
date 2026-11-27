// Godot engine access through the GDExtension interface borrowed from a loaded godot-cpp extension.
// See godot.h for the idea. Only the C interface is used (no godot-cpp), and every engine value is
// read through Variants, so float and double ("precision=double") engine builds both work.
#include "godot.h"

#include <Windows.h>
#include <psapi.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include "imgui.h"
#include "log.h"

namespace gd
{
namespace
{
    // ---- GDExtension C interface (subset; signatures from gdextension_interface.h) ----------------
    enum VType
    {
        NIL = 0, BOOL = 1, INT = 2, FLOAT = 3, STRING = 4, VECTOR2 = 5, VECTOR3 = 9, TRANSFORM3D = 18,
        PROJECTION = 19, STRING_NAME = 21, NODE_PATH = 22, OBJECT = 24, DICTIONARY = 27, ARRAY = 28,
    };
    struct CallError { int32_t error; int32_t argument; int32_t expected; };

    using GetProcFn        = void* (*)(const char*);
    using VariantCallFn    = void (*)(void* self, const void* method, const void* const* args, int64_t argc, void* ret, CallError* err);
    using VariantGetNamed  = void (*)(const void* self, const void* key, void* ret, uint8_t* valid);
    using VariantGetIndex  = void (*)(const void* self, int64_t index, void* ret, uint8_t* valid, uint8_t* oob);
    using VariantDestroy   = void (*)(void* self);
    using VariantGetType   = int (*)(const void* self);
    using VariantStringify = void (*)(const void* self, void* retString);
    using FromTypeFn       = void (*)(void* variant, void* value);
    using ToTypeFn         = void (*)(void* value, void* variant);
    using GetFromTypeCtor  = FromTypeFn (*)(int type);
    using GetToTypeCtor    = ToTypeFn (*)(int type);
    using PtrDestructor    = void (*)(void* value);
    using GetPtrDestructor = PtrDestructor (*)(int type);
    using StringNameNew    = void (*)(void* sn, const char* text, uint8_t isStatic);
    using StringNewUtf8    = void (*)(void* str, const char* text);
    using StringToUtf8     = int64_t (*)(const void* str, char* out, int64_t maxLen);
    using GlobalSingleton  = void* (*)(const void* name);
    using ObjectGetId      = uint64_t (*)(const void* obj);
    using ObjectFromId     = void* (*)(uint64_t id);

    struct Api
    {
        GetProcFn        getProc = nullptr;
        VariantCallFn    call = nullptr;
        VariantGetNamed  getNamed = nullptr;
        VariantGetIndex  getIndexed = nullptr;
        VariantDestroy   destroy = nullptr;
        VariantGetType   getType = nullptr;
        VariantStringify stringify = nullptr;
        StringNameNew    snNew = nullptr;
        StringNewUtf8    strNew = nullptr;
        StringToUtf8     strToUtf8 = nullptr;
        GlobalSingleton  singleton = nullptr;
        ObjectGetId      objId = nullptr;
        ObjectFromId     fromId = nullptr;
        FromTypeFn       fromBool = nullptr, fromInt = nullptr, fromFloat = nullptr, fromString = nullptr, fromObject = nullptr;
        ToTypeFn         toBool = nullptr, toInt = nullptr, toFloat = nullptr, toString = nullptr, toObject = nullptr;
        PtrDestructor    destroyString = nullptr;
    } api;

    bool        g_init = false, g_failed = false, g_ready = false;
    std::string g_status = "Not started";
    ULONGLONG   g_nextTry = 0;
    bool        g_dumpRequested = false;
    std::mutex  g_snapMutex;
    Snapshot    g_snap;         // written on the render thread, copied under the mutex
    Snapshot    g_snapPublic;

    // ---- Variants -----------------------------------------------------------------------------
    // 48 bytes covers both a float (24-byte) and a double (40-byte) engine build.
    struct Var
    {
        alignas(16) uint8_t b[48] = {};  // all zero = NIL
        Var() = default;
        Var(const Var&) = delete;
        Var& operator=(const Var&) = delete;
        Var(Var&& o) noexcept { memcpy(b, o.b, sizeof b); memset(o.b, 0, sizeof o.b); }
        Var& operator=(Var&& o) noexcept
        {
            if (this != &o) { Clear(); memcpy(b, o.b, sizeof b); memset(o.b, 0, sizeof o.b); }
            return *this;
        }
        ~Var() { Clear(); }
        void Clear()
        {
            if (Type() != NIL && api.destroy) api.destroy(b);
            memset(b, 0, sizeof b);
        }
        int  Type() const { return api.getType ? api.getType(b) : NIL; }
        bool Nil() const { return Type() == NIL; }
        void* p() { return b; }
        const void* p() const { return b; }
    };

    // Interned StringNames (static, never freed: fine for a fixed set of method/property names).
    const void* SN(const char* s)
    {
        static std::map<std::string, uint64_t> cache;
        auto it = cache.find(s);
        if (it != cache.end()) return &it->second;
        uint64_t& slot = cache[s];
        api.snNew(&slot, s, 1);
        return &slot;
    }

    Var FromInt(int64_t v)   { Var r; api.fromInt(r.p(), &v); return r; }
    Var FromFloat(double v)  { Var r; api.fromFloat(r.p(), &v); return r; }
    Var FromBool(bool v)     { uint8_t b = v; Var r; api.fromBool(r.p(), &b); return r; }
    Var FromObject(void* o)  { Var r; api.fromObject(r.p(), &o); return r; }
    Var FromString(const char* s)
    {
        uint64_t str = 0;
        api.strNew(&str, s);
        Var r;
        api.fromString(r.p(), &str);
        api.destroyString(&str);
        return r;
    }

    std::string Str(const Var& v)
    {
        if (v.Nil()) return "null";
        uint64_t str = 0;
        if (v.Type() == STRING) api.toString(&str, const_cast<void*>(v.p()));
        else                    api.stringify(v.p(), &str);
        char buf[512];
        int64_t n = api.strToUtf8(&str, buf, sizeof buf - 1);
        api.destroyString(&str);
        if (n < 0) n = 0;
        if (n > (int64_t)sizeof buf - 1) n = sizeof buf - 1;
        buf[n] = 0;
        return buf;
    }
    double Num(const Var& v)
    {
        if (v.Type() == FLOAT) { double d = 0; api.toFloat(&d, const_cast<void*>(v.p())); return d; }
        if (v.Type() == INT)   { int64_t i = 0; api.toInt(&i, const_cast<void*>(v.p())); return (double)i; }
        if (v.Type() == BOOL)  { uint8_t b = 0; api.toBool(&b, const_cast<void*>(v.p())); return b; }
        return NAN;
    }
    int64_t Int(const Var& v)
    {
        if (v.Type() == INT) { int64_t i = 0; api.toInt(&i, const_cast<void*>(v.p())); return i; }
        double d = Num(v);
        return std::isnan(d) ? 0 : (int64_t)d;
    }
    bool Truthy(const Var& v) { return v.Type() == BOOL ? Num(v) != 0 : !v.Nil(); }
    void* Obj(const Var& v)
    {
        if (v.Type() != OBJECT) return nullptr;
        void* o = nullptr;
        api.toObject(&o, const_cast<void*>(v.p()));
        return o;
    }

    Var Call(Var& self, const char* method, std::initializer_list<const Var*> args = {})
    {
        const void* argv[8] = {};
        int64_t argc = 0;
        for (const Var* a : args) if (argc < 8) argv[argc++] = a->p();
        Var ret;
        CallError err{};
        api.call(self.p(), SN(method), argv, argc, ret.p(), &err);
        if (err.error != 0) ret.Clear();
        return ret;
    }
    Var Get(const Var& self, const char* name)
    {
        Var ret;
        uint8_t valid = 0;
        api.getNamed(self.p(), SN(name), ret.p(), &valid);
        if (!valid) ret.Clear();
        return ret;
    }
    Var Index(const Var& self, int64_t i)
    {
        Var ret;
        uint8_t valid = 0, oob = 0;
        api.getIndexed(self.p(), i, ret.p(), &valid, &oob);
        if (!valid || oob) ret.Clear();
        return ret;
    }
    // Object.get("name") - works for script variables and built-in properties alike.
    Var Prop(Var& obj, const char* name)
    {
        Var key = FromString(name);
        return Call(obj, "get", { &key });
    }
    bool Vec3(const Var& v, float out[3])
    {
        if (v.Type() != VECTOR3) return false;
        out[0] = (float)Num(Get(v, "x"));
        out[1] = (float)Num(Get(v, "y"));
        out[2] = (float)Num(Get(v, "z"));
        return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
    }
    bool Vec2(const Var& v, float out[2])
    {
        if (v.Type() != VECTOR2) return false;
        out[0] = (float)Num(Get(v, "x"));
        out[1] = (float)Num(Get(v, "y"));
        return std::isfinite(out[0]) && std::isfinite(out[1]);
    }

    Var ObjVar(uint64_t id)
    {
        if (!id) return {};
        void* o = api.fromId(id);
        return o ? FromObject(o) : Var{};
    }
    uint64_t IdOf(const Var& v) { void* o = Obj(v); return o ? api.objId(o) : 0; }

    bool IsClass(Var& node, const char* cls)
    {
        Var c = FromString(cls);
        return Truthy(Call(node, "is_class", { &c }));
    }

    std::string Lower(std::string s)
    {
        for (char& c : s) c = (char)tolower((unsigned char)c);
        return s;
    }

    // ---- Finding the interface ------------------------------------------------------------------
    struct ModRange { uintptr_t base = 0, end = 0; };
    ModRange ExeRange()
    {
        MODULEINFO mi{};
        GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &mi, sizeof mi);
        return { (uintptr_t)mi.lpBaseOfDll, (uintptr_t)mi.lpBaseOfDll + mi.SizeOfImage };
    }

    // godot-cpp's GDExtensionBinding::init(p_get_proc_address, ...) starts with
    //   call rbx                         ; get_proc_address("get_godot_version")
    //   mov rdx, [rsp+xx]
    //   test rax, rax
    //   mov [rip+X], rax                 ; internal::gdextension_interface_get_godot_version
    //   je ...
    //   mov [rip+Y], rbx                 ; internal::gdextension_interface_get_proc_address  <- we want Y
    // (rbx = p_get_proc_address). A looser second pattern allows other register allocations.
    uintptr_t FindProcGlobal(const uint8_t* base, size_t size)
    {
        for (size_t i = 0; i + 40 < size; ++i)
        {
            const uint8_t* q = base + i;
            if (q[0] != 0xFF || q[1] != 0xD3) continue;  // call rbx
            // look ahead up to 32 bytes for "mov [rip+disp32], rbx" = 48 89 1D
            for (size_t k = 2; k < 32; ++k)
            {
                if (q[k] == 0x48 && q[k + 1] == 0x89 && q[k + 2] == 0x1D)
                {
                    int32_t disp;
                    memcpy(&disp, q + k + 3, 4);
                    // must be preceded somewhere by a "mov [rip+X], rax" (48 89 05) storing the result
                    bool storedRax = false;
                    for (size_t j = 2; j < k; ++j)
                        if (q[j] == 0x48 && q[j + 1] == 0x89 && q[j + 2] == 0x05) storedRax = true;
                    if (storedRax) return (uintptr_t)(q + k + 7) + disp;
                }
            }
        }
        return 0;
    }

    template <class T> bool Load(T& fn, const char* name)
    {
        fn = (T)api.getProc(name);
        if (!fn) Log("[godot] interface function missing: %s", name);
        return fn != nullptr;
    }

    bool SafeCallGetProc(GetProcFn f, const char* name, void** out)
    {
        __try { *out = f(name); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool FindInterface()
    {
        const ModRange exe = ExeRange();
        HMODULE mods[1024];
        DWORD needed = 0;
        if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &needed)) return false;
        const int count = (int)std::min<DWORD>(needed / sizeof(HMODULE), 1024);
        char sysdir[MAX_PATH] = {};
        GetWindowsDirectoryA(sysdir, MAX_PATH);
        const std::string sys = Lower(sysdir);
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&FindInterface, &self);

        for (int m = 0; m < count; ++m)
        {
            if (mods[m] == GetModuleHandleW(nullptr) || mods[m] == self) continue;
            char path[MAX_PATH] = {};
            GetModuleFileNameA(mods[m], path, MAX_PATH);
            if (Lower(path).rfind(sys, 0) == 0) continue;  // skip Windows DLLs
            MODULEINFO mi{};
            if (!GetModuleInformation(GetCurrentProcess(), mods[m], &mi, sizeof mi)) continue;

            // scan executable sections only
            auto* dos = (IMAGE_DOS_HEADER*)mi.lpBaseOfDll;
            auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)dos + dos->e_lfanew);
            auto* sec = IMAGE_FIRST_SECTION(nt);
            for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec)
            {
                if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
                const uint8_t* start = (uint8_t*)dos + sec->VirtualAddress;
                const uintptr_t global = FindProcGlobal(start, sec->Misc.VirtualSize);
                if (!global || global < (uintptr_t)mi.lpBaseOfDll || global >= (uintptr_t)mi.lpBaseOfDll + mi.SizeOfImage) continue;
                const uintptr_t fn = *(uintptr_t*)global;
                if (fn < exe.base || fn >= exe.end)
                {
                    Log("[godot] %s: candidate global %p holds %p (not in the game exe)", path, (void*)global, (void*)fn);
                    continue;
                }
                void* test = nullptr;
                if (!SafeCallGetProc((GetProcFn)fn, "variant_call", &test) || !test ||
                    (uintptr_t)test < exe.base || (uintptr_t)test >= exe.end)
                {
                    Log("[godot] %s: get_proc_address candidate %p failed the test call", path, (void*)fn);
                    continue;
                }
                api.getProc = (GetProcFn)fn;
                Log("[godot] GDExtension interface from %s (global +0x%llX, get_proc_address = exe+0x%llX)", path,
                    (unsigned long long)(global - (uintptr_t)mi.lpBaseOfDll), (unsigned long long)(fn - exe.base));
                return true;
            }
        }
        return false;
    }

    bool LoadApi()
    {
        bool ok = true;
        ok &= Load(api.call, "variant_call");
        ok &= Load(api.getNamed, "variant_get_named");
        ok &= Load(api.getIndexed, "variant_get_indexed");
        ok &= Load(api.destroy, "variant_destroy");
        ok &= Load(api.getType, "variant_get_type");
        ok &= Load(api.stringify, "variant_stringify");
        ok &= Load(api.snNew, "string_name_new_with_latin1_chars");
        ok &= Load(api.strNew, "string_new_with_utf8_chars");
        ok &= Load(api.strToUtf8, "string_to_utf8_chars");
        ok &= Load(api.singleton, "global_get_singleton");
        ok &= Load(api.objId, "object_get_instance_id");
        ok &= Load(api.fromId, "object_get_instance_from_id");
        GetFromTypeCtor from = nullptr;
        GetToTypeCtor to = nullptr;
        GetPtrDestructor dtor = nullptr;
        ok &= Load(from, "get_variant_from_type_constructor");
        ok &= Load(to, "get_variant_to_type_constructor");
        ok &= Load(dtor, "variant_get_ptr_destructor");
        if (!ok) return false;
        api.fromBool = from(BOOL);   api.toBool = to(BOOL);
        api.fromInt = from(INT);     api.toInt = to(INT);
        api.fromFloat = from(FLOAT); api.toFloat = to(FLOAT);
        api.fromString = from(STRING); api.toString = to(STRING);
        api.fromObject = from(OBJECT); api.toObject = to(OBJECT);
        api.destroyString = dtor(STRING);
        return api.fromObject && api.toObject && api.destroyString;
    }

    Var Singleton(const char* name)
    {
        void* o = api.singleton(SN(name));
        return o ? FromObject(o) : Var{};
    }

    Var Root()
    {
        Var engine = Singleton("Engine");
        if (engine.Nil()) return {};
        Var tree = Call(engine, "get_main_loop");
        if (tree.Nil()) return {};
        return Call(tree, "get_root");
    }

    // ---- Scene tree dump ------------------------------------------------------------------------
    // Script sources: written once per script to logs\scripts\ (if the export kept the text).
    std::map<std::string, bool> g_scriptsSeen;
    int g_scriptsWritten = 0, g_scriptsEmpty = 0;

    void SaveScript(Var& script)
    {
        const std::string path = Str(Call(script, "get_path"));
        if (path.empty() || g_scriptsSeen.count(path)) return;
        g_scriptsSeen[path] = true;
        Var src = Prop(script, "source_code");
        std::string text;
        if (src.Type() == STRING)
        {
            // Str() caps at 512 bytes; read the whole string here.
            uint64_t str = 0;
            api.toString(&str, src.p());
            const int64_t n = api.strToUtf8(&str, nullptr, 0);
            if (n > 0)
            {
                text.resize((size_t)n);
                api.strToUtf8(&str, text.data(), n);
            }
            api.destroyString(&str);
        }
        if (text.empty()) ++g_scriptsEmpty;
        else
        {
            std::string file = path;
            if (file.rfind("res://", 0) == 0) file = file.substr(6);
            for (char& c : file) if (c == '/' || c == '\\' || c == ':') c = '_';
            CreateDirectoryA(logs::Path("scripts").c_str(), nullptr);
            FILE* out = nullptr;
            if (fopen_s(&out, logs::Path(("scripts\\" + file).c_str()).c_str(), "wb") == 0 && out)
            {
                fwrite(text.data(), 1, text.size(), out);
                fclose(out);
                ++g_scriptsWritten;
            }
        }
        Var base = Call(script, "get_base_script");  // the script it extends
        if (!base.Nil()) SaveScript(base);
    }

    // Script variables of an object (node or plain object), one line each.
    void DumpVars(FILE* f, Var& obj, const std::string& indent, int nest)
    {
        Var props = Call(obj, "get_property_list");
        const int64_t n = Int(Call(props, "size"));
        for (int64_t i = 0; i < n && i < 400; ++i)
        {
            Var d = Index(props, i);
            Var kName = FromString("name"), kUsage = FromString("usage");
            const int64_t usage = Int(Call(d, "get", { &kUsage }));
            if (!(usage & 4096)) continue;  // PROPERTY_USAGE_SCRIPT_VARIABLE
            const std::string pname = Str(Call(d, "get", { &kName }));
            Var v = Prop(obj, pname.c_str());
            std::string val = Str(v);
            if (val.size() > 160) val = val.substr(0, 160) + "...";
            fprintf(f, "%s    var %s = %s\n", indent.c_str(), pname.c_str(), val.c_str());
            // Expand plain RefCounted objects (e.g. Game.shot). Never touch a freed object: a release build
            // calls into the dangling pointer. Stringify checks the ObjectDB, so "<Freed Object>" is reliable.
            // RefCounted can't dangle while this Variant holds a reference.
            const bool freed = val.rfind("<Freed", 0) == 0;
            if (nest < 2 && !freed && v.Type() == OBJECT && Obj(v) && IsClass(v, "RefCounted") && !IsClass(v, "Resource"))
            {
                Var sc = Call(v, "get_script");
                if (!sc.Nil())
                {
                    SaveScript(sc);
                    fprintf(f, "%s      (%s)\n", indent.c_str(), Str(Call(sc, "get_path")).c_str());
                }
                DumpVars(f, v, indent + "    ", nest + 1);
            }
        }
    }

    void DumpNode(FILE* f, Var& node, int depth, int& budget)
    {
        if (--budget < 0) return;
        const std::string name = Str(Call(node, "get_name"));
        const std::string cls = Str(Call(node, "get_class"));
        std::string line(depth * 2, ' ');
        line += name + "  [" + cls + "]";
        Var script = Call(node, "get_script");
        if (!script.Nil())
            line += "  script=" + Str(Call(script, "get_path"));
        if (IsClass(node, "Node3D"))
            line += "  pos=" + Str(Call(node, "get_global_position")) + " rot=" + Str(Call(node, "get_global_rotation"));
        else if (IsClass(node, "Control") || IsClass(node, "Node2D"))
            line += "  pos=" + Str(Prop(node, "position"));
        if (IsClass(node, "CollisionShape3D"))
        {
            Var shape = Prop(node, "shape");
            if (!shape.Nil())
            {
                line += "  shape=" + Str(Call(shape, "get_class"));
                Var r = Prop(shape, "radius");
                if (!r.Nil()) line += " radius=" + Str(r);
                Var size = Prop(shape, "size");
                if (!size.Nil()) line += " size=" + Str(size);
            }
        }
        if (IsClass(node, "Camera3D"))
            line += "  current=" + Str(Call(node, "is_current")) + " fov=" + Str(Prop(node, "fov"));
        if (IsClass(node, "Label") || IsClass(node, "Button"))
            line += "  text=\"" + Str(Prop(node, "text")) + "\"";
        if (IsClass(node, "CanvasItem") || IsClass(node, "Node3D"))
            line += Truthy(Call(node, "is_visible_in_tree")) ? "" : "  (hidden)";
        fprintf(f, "%s\n", line.c_str());

        // script variables
        if (!script.Nil())
        {
            SaveScript(script);
            DumpVars(f, node, std::string(depth * 2, ' '), 0);
        }

        const int64_t children = Int(Call(node, "get_child_count"));
        for (int64_t i = 0; i < children; ++i)
        {
            Var idx = FromInt(i);
            Var child = Call(node, "get_child", { &idx });
            if (!child.Nil()) DumpNode(f, child, depth + 1, budget);
        }
    }

    bool g_startupDump = false;
    void WriteDump()
    {
        const std::string path = logs::Path(g_startupDump ? "godot_tree_start.txt" : "godot_tree.txt");
        g_startupDump = false;
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "w") != 0 || !f) { Log("[godot] could not write %s", path.c_str()); return; }
        Var engine = Singleton("Engine");
        fprintf(f, "Godot %s\n", Str(Call(engine, "get_version_info")).c_str());
        Var root = Root();
        if (!root.Nil())
        {
            Var cam = Call(root, "get_camera_3d");
            fprintf(f, "Viewport camera: %s\n", cam.Nil() ? "none" : Str(Call(cam, "get_path")).c_str());
            fprintf(f, "Viewport size: %s   window size: %s\n", Str(Call(root, "get_visible_rect")).c_str(),
                    Str(Prop(root, "size")).c_str());
            Var tree = Call(engine, "get_main_loop");
            Var scene = Call(tree, "get_current_scene");
            fprintf(f, "Current scene: %s\n\n", scene.Nil() ? "none" : Str(Call(scene, "get_path")).c_str());
            int budget = 6000;
            g_scriptsSeen.clear();
            g_scriptsWritten = g_scriptsEmpty = 0;
            DumpNode(f, root, 0, budget);
            if (budget < 0) fprintf(f, "\n... stopped after 6000 nodes\n");
        }
        fclose(f);
        Log("[godot] scene tree written to %s; scripts: %d saved to logs\\scripts, %d without source", path.c_str(), g_scriptsWritten,
            g_scriptsEmpty);
    }
}

// =================================================================================================
// Ball / camera / aim discovery
// =================================================================================================
namespace
{
    struct Tracked
    {
        std::vector<uint64_t> balls;  // instance IDs, cue first
        std::vector<std::string> names;
        uint64_t cue = 0;
        float    radius = 0;
        ULONGLONG nextRefresh = 0;
        std::string source;
        std::vector<uint64_t> cues;   // nodes running cue.gd
    } g_track;

    bool NameIsBall(const std::string& lower)
    {
        return lower.find("ball") != std::string::npos || lower.find("cue") != std::string::npos;
    }
    bool NameIsCue(const std::string& lower)
    {
        return lower.find("cue") != std::string::npos || lower.find("white") != std::string::npos ||
               lower == "ball0" || lower == "ball_0" || lower == "0";
    }

    // Sphere radius from a body's CollisionShape3D children (scaled), 0 if none.
    float SphereRadius(Var& body)
    {
        const int64_t n = Int(Call(body, "get_child_count"));
        for (int64_t i = 0; i < n && i < 32; ++i)
        {
            Var idx = FromInt(i);
            Var c = Call(body, "get_child", { &idx });
            if (c.Nil() || !IsClass(c, "CollisionShape3D")) continue;
            Var shape = Prop(c, "shape");
            if (shape.Nil() || !IsClass(shape, "SphereShape3D")) continue;
            float s[3] = { 1, 1, 1 };
            Var gxf = Call(c, "get_global_transform");
            Var basis = Get(gxf, "basis");
            if (!basis.Nil()) Vec3(Call(basis, "get_scale"), s);
            return (float)Num(Prop(shape, "radius")) * std::max({ std::fabs(s[0]), std::fabs(s[1]), std::fabs(s[2]) });
        }
        return 0;
    }

    struct Cand { uint64_t id; std::string name; float r; float pos[3]; bool rigid; bool named; };

    void Collect(Var& node, std::vector<Cand>& out, int depth, int& budget)
    {
        if (--budget < 0 || depth > 24) return;
        if (IsClass(node, "Node3D"))
        {
            const std::string name = Str(Call(node, "get_name"));
            const std::string lower = Lower(name);
            const bool rigid = IsClass(node, "RigidBody3D");
            const bool body = IsClass(node, "PhysicsBody3D");
            const bool named = NameIsBall(lower) && lower.find("hand") == std::string::npos;
            if (lower.rfind("cue", 0) == 0 && !body)
            {
                Var sc = Call(node, "get_script");
                if (!sc.Nil())
                {
                    const std::string path = Str(Call(sc, "get_path"));
                    if (path.size() >= 7 && path.compare(path.size() - 7, 7, "/cue.gd") == 0) g_track.cues.push_back(IdOf(node));
                }
            }
            if (body || named)
            {
                const float r = body ? SphereRadius(node) : 0;
                if (r > 0 || (named && body))
                {
                    Cand c{};
                    c.id = IdOf(node);
                    c.name = name;
                    c.r = r;
                    c.rigid = rigid;
                    c.named = named;
                    Vec3(Call(node, "get_global_position"), c.pos);
                    out.push_back(c);
                }
            }
        }
        const int64_t n = Int(Call(node, "get_child_count"));
        for (int64_t i = 0; i < n; ++i)
        {
            Var idx = FromInt(i);
            Var c = Call(node, "get_child", { &idx });
            if (!c.Nil()) Collect(c, out, depth + 1, budget);
        }
    }

    // Find the balls: physics bodies with a sphere collision shape, all of (about) the same radius.
    void RefreshBalls()
    {
        Var root = Root();
        if (root.Nil()) return;
        std::vector<Cand> cands;
        int budget = 20000;
        g_track.cues.clear();
        Collect(root, cands, 0, budget);

        // the most common sphere radius among physics bodies = the balls
        std::vector<Cand> spheres;
        for (auto& c : cands) if (c.r > 0) spheres.push_back(c);
        float best = 0;
        size_t bestCount = 0;
        for (auto& c : spheres)
        {
            size_t k = 0;
            for (auto& d : spheres) if (std::fabs(d.r - c.r) <= c.r * 0.02f) ++k;
            if (k > bestCount) { bestCount = k; best = c.r; }
        }
        std::vector<Cand> balls;
        if (bestCount >= 2)
        {
            for (auto& c : spheres) if (std::fabs(c.r - best) <= best * 0.02f) balls.push_back(c);
            g_track.source = "sphere bodies r=" + std::to_string(best);
        }
        else
        {
            for (auto& c : cands) if (c.named) balls.push_back(c);
            g_track.source = "bodies named *ball*";
        }
        if (balls.empty()) { g_track.balls.clear(); g_track.cue = 0; return; }

        // cue ball: by name, else keep the previous one if it still exists
        int cue = -1;
        for (size_t i = 0; i < balls.size() && cue < 0; ++i)
            if (NameIsCue(Lower(balls[i].name))) cue = (int)i;
        if (cue < 0)
            for (size_t i = 0; i < balls.size(); ++i)
                if (balls[i].id == g_track.cue) cue = (int)i;
        if (cue < 0) cue = 0;
        std::swap(balls[0], balls[cue]);

        const bool changed = balls.size() != g_track.balls.size() || balls[0].id != g_track.cue;
        g_track.balls.clear();
        g_track.names.clear();
        for (auto& b : balls) { g_track.balls.push_back(b.id); g_track.names.push_back(b.name); }
        g_track.cue = balls[0].id;
        g_track.radius = best;
        if (changed)
            Log("[godot] balls: %zu (%s), cue = %s at (%.3f, %.3f, %.3f)", balls.size(), g_track.source.c_str(),
                balls[0].name.c_str(), balls[0].pos[0], balls[0].pos[1], balls[0].pos[2]);
    }

    // clip = P * V, column-major. P = Camera3D.get_camera_projection(), V = inverse(camera transform).
    bool ReadCamera(Snapshot& s)
    {
        Var root = Root();
        if (root.Nil()) return false;
        Var cam = Call(root, "get_camera_3d");
        if (cam.Nil()) return false;
        Var proj = Call(cam, "get_camera_projection");
        Var xf = Call(cam, "get_camera_transform");
        if (proj.Type() != PROJECTION || xf.Type() != TRANSFORM3D) return false;

        float P[16];
        const char* cols[4] = { "x", "y", "z", "w" };
        for (int c = 0; c < 4; ++c)
        {
            Var col = Get(proj, cols[c]);
            for (int r = 0; r < 4; ++r) P[c * 4 + r] = (float)Num(Get(col, cols[r]));
        }
        Var basis = Get(xf, "basis");
        float bx[3], by[3], bz[3], o[3];
        if (!Vec3(Get(basis, "x"), bx) || !Vec3(Get(basis, "y"), by) || !Vec3(Get(basis, "z"), bz) || !Vec3(Get(xf, "origin"), o))
            return false;
        // B has columns bx, by, bz; world = B*local + o  ->  local = B^-1 (world - o)
        const float B[3][3] = { { bx[0], by[0], bz[0] }, { bx[1], by[1], bz[1] }, { bx[2], by[2], bz[2] } };  // [row][col]
        const float det = B[0][0] * (B[1][1] * B[2][2] - B[1][2] * B[2][1]) - B[0][1] * (B[1][0] * B[2][2] - B[1][2] * B[2][0]) +
                          B[0][2] * (B[1][0] * B[2][1] - B[1][1] * B[2][0]);
        if (std::fabs(det) < 1e-12f) return false;
        float I[3][3];
        I[0][0] = (B[1][1] * B[2][2] - B[1][2] * B[2][1]) / det;
        I[0][1] = (B[0][2] * B[2][1] - B[0][1] * B[2][2]) / det;
        I[0][2] = (B[0][1] * B[1][2] - B[0][2] * B[1][1]) / det;
        I[1][0] = (B[1][2] * B[2][0] - B[1][0] * B[2][2]) / det;
        I[1][1] = (B[0][0] * B[2][2] - B[0][2] * B[2][0]) / det;
        I[1][2] = (B[0][2] * B[1][0] - B[0][0] * B[1][2]) / det;
        I[2][0] = (B[1][0] * B[2][1] - B[1][1] * B[2][0]) / det;
        I[2][1] = (B[0][1] * B[2][0] - B[0][0] * B[2][1]) / det;
        I[2][2] = (B[0][0] * B[1][1] - B[0][1] * B[1][0]) / det;
        float V[16] = {};  // column-major
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c) V[c * 4 + r] = I[r][c];
            V[12 + r] = -(I[r][0] * o[0] + I[r][1] * o[1] + I[r][2] * o[2]);
        }
        V[15] = 1;
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
            {
                float sum = 0;
                for (int k = 0; k < 4; ++k) sum += P[k * 4 + r] * V[c * 4 + k];
                s.vp[c * 4 + r] = sum;
            }
        memcpy(s.camPos, o, sizeof o);
        const float len = std::sqrt(bz[0] * bz[0] + bz[1] * bz[1] + bz[2] * bz[2]);
        for (int i = 0; i < 3; ++i) s.camFwd[i] = len > 0 ? -bz[i] / len : 0;
        s.cameraSource = Str(Call(cam, "get_name"));
        return true;
    }

    // The cue stick in your hands: the visible cue.gd node nearest the cue ball. Its long axis (the
    // basis axis that points at the cue ball) is the shot line; its tilt is the jump elevation.
    Var  FindNamed(Var& node, const char* name, int depth, int& budget);
    bool GlobalXform(Var& node, float B[3][3], float o[3]);

    bool ReadCueAim(Snapshot& s)
    {
        if (!s.balls || s.list.empty()) return false;
        const Ball& cb = s.list[0];
        const float r = s.radius > 0 ? s.radius : 0.25f;
        float bestDist = r * 60, best[3] = {};
        std::string bestName;
        uint64_t bestId = 0;
        bool found = false;
        for (uint64_t id : g_track.cues)
        {
            Var n = ObjVar(id);
            if (n.Nil() || !Truthy(Call(n, "is_visible_in_tree"))) continue;
            Var xf = Call(n, "get_global_transform");
            if (xf.Type() != TRANSFORM3D) continue;
            Var basis = Get(xf, "basis");
            float ax[3][3], o[3];
            if (!Vec3(Get(basis, "x"), ax[0]) || !Vec3(Get(basis, "y"), ax[1]) || !Vec3(Get(basis, "z"), ax[2]) || !Vec3(Get(xf, "origin"), o))
                continue;
            const float t[3] = { cb.x - o[0], cb.y - o[1], cb.z - o[2] };
            const float dist = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
            if (dist >= bestDist) continue;

            // reference direction: towards the ball, or the camera heading when the origin sits on the ball
            float ref[3];
            if (dist > r * 1.5f) for (int i = 0; i < 3; ++i) ref[i] = t[i] / dist;
            else if (s.camera) for (int i = 0; i < 3; ++i) ref[i] = s.camFwd[i];
            else continue;

            int pick = -1;
            float pickDot = 0;
            for (int a = 0; a < 3; ++a)
            {
                const float len = std::sqrt(ax[a][0] * ax[a][0] + ax[a][1] * ax[a][1] + ax[a][2] * ax[a][2]);
                if (len < 1e-6f) continue;
                const float d = (ax[a][0] * ref[0] + ax[a][1] * ref[1] + ax[a][2] * ref[2]) / len;
                if (std::fabs(d) > std::fabs(pickDot)) pickDot = d, pick = a;
            }
            if (pick < 0 || std::fabs(pickDot) < 0.7f) continue;  // not pointing at the ball
            const float len = std::sqrt(ax[pick][0] * ax[pick][0] + ax[pick][1] * ax[pick][1] + ax[pick][2] * ax[pick][2]);
            const float sign = pickDot > 0 ? 1.0f : -1.0f;
            for (int i = 0; i < 3; ++i) best[i] = sign * ax[pick][i] / len;
            bestDist = dist;
            bestName = Str(Call(n, "get_name"));
            bestId = id;
            found = true;
        }
        if (!found) return false;

        // Spin: how far the stick's line passes from the ball centre. The CueStick mesh is what moves
        // when spin is added; fall back to the cue node itself.
        {
            Var n = ObjVar(bestId);
            int budget = 64;
            Var stick = n.Nil() ? Var{} : FindNamed(n, "CueStick", 0, budget);
            Var& src = stick.Nil() ? n : stick;
            float B[3][3], o[3];
            if (!src.Nil() && GlobalXform(src, B, o))
            {
                const float rel[3] = { o[0] - cb.x, o[1] - cb.y, o[2] - cb.z };
                const float along = rel[0] * best[0] + rel[1] * best[1] + rel[2] * best[2];
                const float off[3] = { rel[0] - along * best[0], rel[1] - along * best[1], rel[2] - along * best[2] };
                // right = aim x up, up' = right x aim
                float right[3] = { -best[2], 0, best[0] };
                const float rl = std::sqrt(right[0] * right[0] + right[2] * right[2]);
                if (rl > 1e-6f)
                {
                    right[0] /= rl; right[2] /= rl;
                    const float up[3] = { right[1] * best[2] - right[2] * best[1], right[2] * best[0] - right[0] * best[2],
                                          right[0] * best[1] - right[1] * best[0] };
                    s.spin = true;
                    s.spinSide = (off[0] * right[0] + off[2] * right[2]) / r;
                    s.spinVert = (off[0] * up[0] + off[1] * up[1] + off[2] * up[2]) / r;
                }
            }
        }
        const float h = std::sqrt(best[0] * best[0] + best[2] * best[2]);
        if (h < 0.05f) return false;  // straight down (masse): no table heading
        s.aim = true;
        s.cueStick = true;
        s.aimX = best[0] / h;
        s.aimZ = best[2] / h;
        s.cuePitchDeg = std::asin(std::clamp(-best[1], -1.0f, 1.0f)) * 57.29578f;
        s.aimSource = "cue stick " + bestName;
        return true;
    }
}

// =================================================================================================
// Physics constants + shot log
// =================================================================================================
namespace
{
    std::vector<Constant> g_consts;      // guarded by g_snapMutex
    ULONGLONG             g_nextConsts = 0;

    // Script variables of /root/Physics (the autoload named "Physics").
    void RefreshConstants()
    {
        std::vector<Constant> out;
        Var root = Root();
        if (!root.Nil())
        {
            const int64_t n = Int(Call(root, "get_child_count"));
            for (int64_t i = 0; i < n; ++i)
            {
                Var idx = FromInt(i);
                Var c = Call(root, "get_child", { &idx });
                if (c.Nil() || Str(Call(c, "get_name")) != "Physics") continue;
                Var script = Call(c, "get_script");
                if (script.Nil()) break;
                Var list = Call(script, "get_script_property_list");
                const int64_t m = Int(Call(list, "size"));
                for (int64_t k = 0; k < m && k < 64; ++k)
                {
                    Var entry = Index(list, k);
                    Var key = FromString("name");
                    Var nameV = Call(entry, "get", { &key });
                    const std::string name = Str(nameV);
                    if (name.empty() || name == "null" || name.find('.') != std::string::npos) continue;  // skip the script-file entry
                    out.push_back({ name, Str(Prop(c, name.c_str())) });
                }
                break;
            }
        }
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_consts = std::move(out);
    }

    // ---- lobby check ----------------------------------------------------------------------------
    Lobby     g_lobby;               // guarded by g_snapMutex
    ULONGLONG g_nextLobby = 0;

    Var RootChild(Var& root, const char* name)
    {
        const int64_t n = Int(Call(root, "get_child_count"));
        for (int64_t i = 0; i < n; ++i)
        {
            Var idx = FromInt(i);
            Var c = Call(root, "get_child", { &idx });
            if (!c.Nil() && Str(Call(c, "get_name")) == name) return c;
        }
        return {};
    }

    // ---- table geometry --------------------------------------------------------------------------
    Table     g_table;
    ULONGLONG g_nextTable = 0;

    Var FindNamed(Var& node, const char* name, int depth, int& budget)
    {
        if (--budget < 0 || depth > 24) return {};
        if (Str(Call(node, "get_name")) == name) return FromObject(Obj(node));
        const int64_t n = Int(Call(node, "get_child_count"));
        for (int64_t i = 0; i < n; ++i)
        {
            Var idx = FromInt(i);
            Var c = Call(node, "get_child", { &idx });
            if (c.Nil()) continue;
            Var hit = FindNamed(c, name, depth + 1, budget);
            if (!hit.Nil()) return hit;
        }
        return {};
    }

    // Global transform: B[c] = basis column c, o = origin.
    bool GlobalXform(Var& node, float B[3][3], float o[3])
    {
        Var xf = Call(node, "get_global_transform");
        if (xf.Type() != TRANSFORM3D) return false;
        Var basis = Get(xf, "basis");
        return Vec3(Get(basis, "x"), B[0]) && Vec3(Get(basis, "y"), B[1]) && Vec3(Get(basis, "z"), B[2]) && Vec3(Get(xf, "origin"), o);
    }

    void RefreshTable()
    {
        Table t;
        Var root = Root();
        if (root.Nil()) return;
        int budget = 20000;
        Var bumper = FindNamed(root, "Bumper", 0, budget);
        if (!bumper.Nil())
        {
            t.id = IdOf(bumper);
            const int64_t n = Int(Call(bumper, "get_child_count"));
            for (int64_t i = 0; i < n; ++i)
            {
                Var idx = FromInt(i);
                Var c = Call(bumper, "get_child", { &idx });
                if (c.Nil() || !IsClass(c, "CollisionShape3D") || Truthy(Prop(c, "disabled"))) continue;
                Var shape = Prop(c, "shape");
                if (shape.Nil() || !IsClass(shape, "ConcavePolygonShape3D")) continue;
                float B[3][3], o[3];
                if (!GlobalXform(c, B, o)) continue;
                Var faces = Call(shape, "get_faces");
                const int64_t m = Int(Call(faces, "size"));
                for (int64_t k = 0; k + 2 < m; k += 3)
                {
                    float v[3][3];
                    bool ok = true;
                    for (int j = 0; j < 3 && ok; ++j) ok = Vec3(Index(faces, k + j), v[j]);
                    if (!ok) continue;
                    for (int j = 0; j < 3; ++j)
                        for (int a = 0; a < 3; ++a)
                            t.tris.push_back(B[0][a] * v[j][0] + B[1][a] * v[j][1] + B[2][a] * v[j][2] + o[a]);
                }
            }
        }
        budget = 20000;
        Var area = FindNamed(root, "PocketArea", 0, budget);
        if (!area.Nil())
        {
            const int64_t n = Int(Call(area, "get_child_count"));
            for (int64_t i = 0; i < n; ++i)
            {
                Var idx = FromInt(i);
                Var c = Call(area, "get_child", { &idx });
                if (c.Nil() || !IsClass(c, "CollisionShape3D")) continue;
                Var shape = Prop(c, "shape");
                if (shape.Nil() || !IsClass(shape, "CylinderShape3D")) continue;
                float B[3][3], o[3];
                if (!GlobalXform(c, B, o)) continue;
                const float sx = std::sqrt(B[0][0] * B[0][0] + B[0][1] * B[0][1] + B[0][2] * B[0][2]);
                const float sz = std::sqrt(B[2][0] * B[2][0] + B[2][1] * B[2][1] + B[2][2] * B[2][2]);
                t.pockets.push_back({ o[0], o[2], (float)Num(Prop(shape, "radius")) * std::max(sx, sz) });
            }
        }
        t.valid = !t.tris.empty() && t.pockets.size() >= 4;
        if (t.valid != g_table.valid || t.id != g_table.id)
        {
            Log("[godot] table: %zu bumper triangles, %zu pockets%s", t.tris.size() / 9, t.pockets.size(), t.valid ? "" : " (incomplete)");
            for (auto& p : t.pockets) Log("[godot]   pocket (%.3f, %.3f) r=%.3f", p.x, p.z, p.r);
        }
        g_table = std::move(t);
    }

    void RefreshLobby()
    {
        Lobby l;
        Var root = Root();
        if (root.Nil()) { std::lock_guard<std::mutex> lock(g_snapMutex); g_lobby = l; return; }
        char buf[96];

        Var p2p = RootChild(root, "SteamP2P");
        int64_t lobbyId = 0;
        if (!p2p.Nil())
        {
            Var id = Prop(p2p, "lobby_id");
            if (id.Type() == INT) lobbyId = Int(id);
        }

        // Steam itself
        int64_t self = 0;
        Var engine = Singleton("Engine");
        Var steamName = FromString("Steam");
        if (!engine.Nil() && Truthy(Call(engine, "has_singleton", { &steamName })))
        {
            Var steam = Singleton("Steam");
            if (!steam.Nil())
            {
                self = Int(Call(steam, "getSteamID"));
                int others = 0;
                if (lobbyId != 0)
                {
                    Var lid = FromInt(lobbyId);
                    const int64_t members = Int(Call(steam, "getNumLobbyMembers", { &lid }));
                    others = (int)std::max<int64_t>(0, members - 1);
                }
                l.known = true;
                l.otherHumans = std::max(l.otherHumans, others);
                snprintf(buf, sizeof buf, "steam lobby %s: %d other", lobbyId ? "open" : "none", others);
                l.detail += buf;
            }
        }

        // the game's own member list (AI players excluded)
        if (!p2p.Nil())
        {
            Var members = Prop(p2p, "member_list");
            Var ai = Prop(p2p, "ai_member_list");
            if (members.Type() == DICTIONARY)
            {
                Var keys = Call(members, "keys");
                const int64_t n = Int(Call(keys, "size"));
                int others = 0;
                for (int64_t i = 0; i < n; ++i)
                {
                    Var k = Index(keys, i);
                    if (self && k.Type() == INT && Int(k) == self) continue;
                    if (ai.Type() == DICTIONARY && Truthy(Call(ai, "has", { &k }))) continue;
                    ++others;
                }
                if (!self && others > 0) --others;  // own entry, when the Steam ID couldn't be read
                l.known = true;
                l.otherHumans = std::max(l.otherHumans, others);
                snprintf(buf, sizeof buf, "%smember list: %d other", l.detail.empty() ? "" : ", ", others);
                l.detail += buf;
            }
        }

        // Godot multiplayer peers
        Var mp = Call(root, "get_multiplayer");
        if (!mp.Nil())
        {
            Var peers = Call(mp, "get_peers");
            if (!peers.Nil())
            {
                const int others = (int)Int(Call(peers, "size"));
                l.known = true;
                l.otherHumans = std::max(l.otherHumans, others);
                snprintf(buf, sizeof buf, "%speers: %d", l.detail.empty() ? "" : ", ", others);
                l.detail += buf;
            }
        }

        static int lastOthers = -1;
        if (l.otherHumans != lastOthers)
        {
            Log("[godot] lobby: %d other human(s) (%s)", l.otherHumans, l.detail.c_str());
            lastOthers = l.otherHumans;
        }
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_lobby = l;
    }

    std::string ShortName(const std::string& n)
    {
        const std::string l = Lower(n);
        if (l.find("cue") != std::string::npos) return "cue";
        if (l.rfind("ball", 0) == 0 && l.size() > 4) return n.substr(4);
        return n;
    }

    struct ShotTracker
    {
        bool       active = false;
        ULONGLONG  stillSince = 0;       // every on-table ball still since (0 = something moving)
        ULONGLONG  lastTick = 0;
        std::map<uint64_t, std::array<float, 3>> prev;
        std::map<uint64_t, bool> onTableAtStart;
        Shot       cur;
        ULONGLONG  started = 0;
        bool       haveAngle = false;
        int        count = 0;
        float      lastElev = 0;         // cue stick tilt while aiming
        float      lastAim = NAN;        // aim heading while aiming
        std::string lastAimSource;
        float      restY = 0;            // cue ball height at the start of the shot
        bool       airborne = false;
        std::vector<Shot> recent;        // guarded by g_snapMutex
    } g_shots;

    void WriteShot(const Shot& s)
    {
        const std::string path = logs::Path("shots.csv");
        FILE* f = nullptr;
        bool fresh = GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES;
        if (!fresh)
        {
            // older file without the jump columns: keep it as shots_old.csv
            char head[512] = {};
            FILE* r = nullptr;
            if (fopen_s(&r, path.c_str(), "r") == 0 && r) { fgets(head, sizeof head, r); fclose(r); }
            if (!strstr(head, "aim_error"))
            {
                const std::string old = logs::Path("shots_old.csv");
                DeleteFileA(old.c_str());
                MoveFileA(path.c_str(), old.c_str());
                fresh = true;
            }
        }
        if (fopen_s(&f, path.c_str(), "a") != 0 || !f) return;
        if (fresh)
            fprintf(f, "shot,time,cue_start_x,cue_start_z,cue_end_x,cue_end_z,angle_deg,peak_speed,cue_travel,first_hit,pocketed,scratch,seconds,"
                       "elevation_deg,game_speed,jumped,air_dist,max_height,aim_deg,aim_error_deg,aim_source\n");
        std::string pocketed;
        for (auto& p : s.pocketed) pocketed += (pocketed.empty() ? "" : " ") + p;
        fprintf(f, "%d,%s,%.3f,%.3f,%.3f,%.3f,%.2f,%.3f,%.3f,%s,%s,%d,%.2f,%.2f,%.3f,%d,%.3f,%.3f,%.2f,%.2f,%s\n", s.number, s.time.c_str(), s.cueStart[0],
                s.cueStart[1], s.cueEnd[0], s.cueEnd[1], s.angleDeg, s.peakSpeed, s.cueTravel, s.firstHit.c_str(), pocketed.c_str(),
                s.scratch ? 1 : 0, s.seconds, s.elevationDeg, s.gameSpeed, s.jumped ? 1 : 0, s.airDist, s.maxHeight, s.aimDeg, s.aimErrDeg,
                s.aimSource.c_str());
        fclose(f);
    }

    void TrackShots(const Snapshot& s)
    {
        const ULONGLONG now = GetTickCount64();
        const float dt = g_shots.lastTick ? (now - g_shots.lastTick) / 1000.0f : 0;
        g_shots.lastTick = now;
        if (!s.balls) { g_shots.prev.clear(); g_shots.active = false; g_shots.stillSince = 0; return; }

        const float eps = std::max(s.radius, 0.05f) * 0.002f;  // per-frame movement that counts as "moving"
        const Ball& cue = s.list[0];
        bool anyMoving = false, cueMoving = false;
        float cueStep = 0;
        std::vector<const Ball*> movers;
        for (const Ball& b : s.list)
        {
            auto it = g_shots.prev.find(b.id);
            if (it == g_shots.prev.end() || !b.onTable) continue;
            const float dx = b.x - it->second[0], dy = b.y - it->second[1], dz = b.z - it->second[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d > s.radius * 4 && s.radius > 0) continue;  // teleport (re-rack, placement), not motion
            if (d > eps)
            {
                anyMoving = true;
                if (b.cue) { cueMoving = true; cueStep = d; }
                else movers.push_back(&b);
            }
        }

        if (!g_shots.active)
        {
            if (s.cueStick && !cueMoving) g_shots.lastElev = s.cuePitchDeg;
            if (!cueMoving)
            {
                g_shots.lastAim = s.aim ? std::atan2(s.aimZ, s.aimX) * 57.29578f : NAN;
                g_shots.lastAimSource = s.aim ? s.aimSource : "";
            }
            if (cueMoving && g_shots.stillSince && now - g_shots.stillSince >= 300)
            {
                Shot sh;
                sh.number = ++g_shots.count;
                SYSTEMTIME t;
                GetLocalTime(&t);
                char buf[16];
                snprintf(buf, sizeof buf, "%02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
                sh.time = buf;
                auto it = g_shots.prev.find(cue.id);
                sh.cueStart[0] = it->second[0];
                sh.cueStart[1] = it->second[2];
                sh.elevationDeg = g_shots.lastElev;
                sh.aimDeg = g_shots.lastAim;
                sh.aimSource = g_shots.lastAimSource;
                g_shots.restY = it->second[1];
                g_shots.airborne = false;
                g_shots.cur = sh;
                g_shots.started = now;
                g_shots.haveAngle = false;
                g_shots.onTableAtStart.clear();
                for (const Ball& b : s.list) g_shots.onTableAtStart[b.id] = b.onTable;
                g_shots.active = true;
            }
        }

        if (g_shots.active)
        {
            Shot& sh = g_shots.cur;
            if (cueMoving)
            {
                sh.cueTravel += cueStep;
                if (dt > 0) sh.peakSpeed = std::max(sh.peakSpeed, cueStep / dt);
            }
            if (!g_shots.haveAngle)
            {
                const float dx = cue.x - sh.cueStart[0], dz = cue.z - sh.cueStart[1];
                if (dx * dx + dz * dz > (s.radius * 0.5f) * (s.radius * 0.5f))
                {
                    sh.angleDeg = std::atan2(dz, dx) * 57.29578f;
                    g_shots.haveAngle = true;
                    if (std::isfinite(sh.aimDeg))
                    {
                        float e = sh.angleDeg - sh.aimDeg;
                        while (e > 180) e -= 360;
                        while (e < -180) e += 360;
                        sh.aimErrDeg = e;
                    }
                }
            }
            if (sh.firstHit.empty() && !movers.empty()) sh.firstHit = ShortName(movers[0]->name);

            // jump: height of the cue ball above where it rested
            if (cue.onTable)
            {
                const float h = cue.y - g_shots.restY;
                sh.maxHeight = std::max(sh.maxHeight, h);
                if (h > s.radius * 0.15f) { sh.jumped = true; g_shots.airborne = true; }
                else if (g_shots.airborne && h < s.radius * 0.05f && sh.airDist == 0)
                {
                    const float dx = cue.x - sh.cueStart[0], dz = cue.z - sh.cueStart[1];
                    sh.airDist = std::sqrt(dx * dx + dz * dz);
                    g_shots.airborne = false;
                }
            }
            // the game's own shot speed (Game.shot.shoot_speed), read during the first second
            if (now - g_shots.started < 1000)
            {
                Var root = Root();
                Var game = root.Nil() ? Var{} : RootChild(root, "Game");
                Var gs = game.Nil() ? Var{} : Prop(game, "shot");
                if (!gs.Nil())
                {
                    const double v = Num(Prop(gs, "shoot_speed"));
                    if (std::isfinite(v) && v > 0 && !(sh.gameSpeed >= (float)v)) sh.gameSpeed = (float)v;
                }
            }
            for (const Ball& b : s.list)
            {
                auto it = g_shots.onTableAtStart.find(b.id);
                if (it == g_shots.onTableAtStart.end() || !it->second || b.onTable) continue;
                it->second = false;  // count once
                if (b.cue) sh.scratch = true;
                else sh.pocketed.push_back(ShortName(b.name));
            }
            // a ball whose node vanished mid-shot also counts as pocketed
            for (auto& [id, was] : g_shots.onTableAtStart)
            {
                if (!was) continue;
                bool present = false;
                for (const Ball& b : s.list) if (b.id == id) { present = true; break; }
                if (!present) { was = false; sh.pocketed.push_back("?"); }
            }

            const bool settled = !anyMoving && g_shots.stillSince && now - g_shots.stillSince >= 500;
            if (settled || now - g_shots.started > 30000)
            {
                sh.cueEnd[0] = cue.x;
                sh.cueEnd[1] = cue.z;
                sh.seconds = (now - g_shots.started) / 1000.0f;
                const float ndx = sh.cueEnd[0] - sh.cueStart[0], ndz = sh.cueEnd[1] - sh.cueStart[1];
                if (ndx * ndx + ndz * ndz < s.radius * s.radius && sh.firstHit.empty() && sh.pocketed.empty() && !sh.scratch)
                {
                    // the placement drop / settle wobble, not a shot
                    --g_shots.count;
                    g_shots.active = false;
                    goto done;
                }
                std::string pocketed;
                for (auto& p : sh.pocketed) pocketed += (pocketed.empty() ? "" : " ") + p;
                Log("[shots] #%d angle %.1f, peak %.2f u/s, game speed %.2f, elevation %.1f, first hit %s, pocketed [%s]%s%s", sh.number,
                    sh.angleDeg, sh.peakSpeed, sh.gameSpeed, sh.elevationDeg, sh.firstHit.empty() ? "none" : sh.firstHit.c_str(),
                    pocketed.c_str(), sh.scratch ? ", SCRATCH" : "", sh.jumped ? ", JUMP" : "");
                Log("[shots] #%d aim %.1f (%s) vs actual %.1f: error %.2f deg", sh.number, sh.aimDeg, sh.aimSource.c_str(), sh.angleDeg,
                    sh.aimErrDeg);
                if (sh.jumped) Log("[shots] #%d jump: air distance %.3f, max height %.3f", sh.number, sh.airDist, sh.maxHeight);
                WriteShot(sh);
                std::lock_guard<std::mutex> lock(g_snapMutex);
                g_shots.recent.push_back(sh);
                if (g_shots.recent.size() > 50) g_shots.recent.erase(g_shots.recent.begin());
                g_shots.active = false;
            }
        }
    done:

        if (anyMoving) g_shots.stillSince = 0;
        else if (!g_shots.stillSince) g_shots.stillSince = now;

        g_shots.prev.clear();
        for (const Ball& b : s.list) g_shots.prev[b.id] = { b.x, b.y, b.z };
    }
}

// =================================================================================================
bool Init()
{
    if (g_init) return true;
    if (g_failed) return false;
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextTry) return false;
    g_nextTry = now + 2000;
    if (!FindInterface())
    {
        g_status = "GDExtension interface not found (no godot-cpp extension loaded yet?)";
        return false;
    }
    if (!LoadApi())
    {
        g_status = "GDExtension interface incomplete (see trainer.log)";
        g_failed = true;
        return false;
    }
    g_init = true;
    g_status = "Interface found";
    return true;
}

bool        Ready()  { return g_ready; }
const char* Status() { return g_status.c_str(); }
void        RequestDump() { g_dumpRequested = true; }

void Tick()
{
    if (!Init()) return;
    if (!g_ready)
    {
        // engine calls are only safe from Godot's main thread
        Var os = Singleton("OS");
        if (os.Nil()) { g_status = "OS singleton missing"; return; }
        const int64_t mainId = Int(Call(os, "get_main_thread_id"));
        const int64_t callerId = Int(Call(os, "get_thread_caller_id"));
        if (mainId != callerId)
        {
            g_status = "Rendering runs on a separate thread; engine reads disabled";
            Log("[godot] render thread %lld != main thread %lld; not reading the engine", callerId, mainId);
            g_failed = true;
            g_init = false;
            return;
        }
        g_ready = true;
        g_status = "Connected to the engine";
        Var engine = Singleton("Engine");
        Log("[godot] connected (main thread), %s", Str(Call(engine, "get_version_info")).c_str());
        g_dumpRequested = true;  // one dump per session helps when something isn't recognised
        g_startupDump = true;    // to its own file, so it never replaces a Home dump
    }

    if (g_dumpRequested)
    {
        g_dumpRequested = false;
        WriteDump();
    }

    Snapshot s;
    const ULONGLONG now = GetTickCount64();

    // balls: re-scan the tree every 2 s, or at once when a tracked node is gone
    bool missing = g_track.balls.empty();
    for (uint64_t id : g_track.balls) if (!api.fromId(id)) { missing = true; break; }
    if (missing || now >= g_track.nextRefresh)
    {
        RefreshBalls();
        g_track.nextRefresh = now + (g_track.balls.empty() ? 1000 : 2000);
    }
    for (size_t i = 0; i < g_track.balls.size(); ++i)
    {
        Var node = ObjVar(g_track.balls[i]);
        if (node.Nil()) continue;
        if (!Truthy(Call(node, "is_inside_tree"))) continue;
        Ball b;
        float p[3];
        if (!Vec3(Call(node, "get_global_position"), p)) continue;
        b.x = p[0]; b.y = p[1]; b.z = p[2];
        b.cue = g_track.balls[i] == g_track.cue;
        Var onTable = Prop(node, "on_table");
        b.onTable = onTable.Type() == BOOL ? Truthy(onTable) : true;
        b.id = g_track.balls[i];
        b.name = g_track.names[i];
        s.list.push_back(b);
    }
    s.balls = !s.list.empty() && s.list[0].cue;
    s.radius = g_track.radius;
    s.ballSource = g_track.source;

    s.camera = ReadCamera(s);
    if (!ReadCueAim(s) && s.camera)
    {
        // The shooter camera sits behind the cue, so its heading on the table is the aim.
        const float len = std::sqrt(s.camFwd[0] * s.camFwd[0] + s.camFwd[2] * s.camFwd[2]);
        if (len > 0.1f)
        {
            s.aim = true;
            s.aimX = s.camFwd[0] / len;
            s.aimZ = s.camFwd[2] / len;
            s.aimSource = s.cameraSource + " heading";
        }
    }

    TrackShots(s);
    if ((!g_table.valid || !api.fromId(g_table.id)) && now >= g_nextTable)
    {
        RefreshTable();
        g_nextTable = now + 3000;
    }
    if (now >= g_nextLobby)
    {
        RefreshLobby();
        g_nextLobby = now + 500;
    }
    if (now >= g_nextConsts)
    {
        RefreshConstants();
        g_nextConsts = now + 2000;
    }

    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        g_snap = std::move(s);
    }
}

const Snapshot& Get()
{
    std::lock_guard<std::mutex> lock(g_snapMutex);
    g_snapPublic = g_snap;
    return g_snapPublic;
}

std::vector<std::string> Describe()
{
    std::vector<std::string> out;
    const Snapshot& s = Get();
    out.push_back(std::string("Engine: ") + g_status);
    char buf[256];
    snprintf(buf, sizeof buf, "Balls: %zu (%s), radius %.4f", s.list.size(), s.ballSource.c_str(), s.radius);
    out.push_back(buf);
    if (!s.list.empty())
    {
        snprintf(buf, sizeof buf, "Cue: %s at (%.3f, %.3f, %.3f)", s.list[0].name.c_str(), s.list[0].x, s.list[0].y, s.list[0].z);
        out.push_back(buf);
    }
    out.push_back(std::string("Camera: ") + (s.camera ? s.cameraSource : "none"));
    if (s.aim && s.cueStick)
    {
        snprintf(buf, sizeof buf, "Aim: %s, elevation %.1f deg", s.aimSource.c_str(), s.cuePitchDeg);
        out.push_back(buf);
        if (s.spin)
        {
            snprintf(buf, sizeof buf, "Spin (tip offset, ball radii): side %+.3f, vertical %+.3f", s.spinSide, s.spinVert);
            out.push_back(buf);
        }
    }
    else out.push_back(std::string("Aim: ") + (s.aim ? s.aimSource : "none"));
    const Lobby l = GetLobby();
    out.push_back(std::string("Lobby: ") + (l.known ? l.detail : "unknown"));
    return out;
}

const Table& GetTable() { return g_table; }

Lobby GetLobby()
{
    std::lock_guard<std::mutex> lock(g_snapMutex);
    return g_lobby;
}

std::vector<Constant> PhysicsConstants()
{
    std::lock_guard<std::mutex> lock(g_snapMutex);
    return g_consts;
}

std::vector<Shot> RecentShots()
{
    std::lock_guard<std::mutex> lock(g_snapMutex);
    return g_shots.recent;
}

void DrawTab()
{
    for (const auto& l : Describe()) ImGui::TextUnformatted(l.c_str());
    if (ImGui::Button("Dump scene tree (logs\\godot_tree.txt)")) RequestDump();

    if (ImGui::CollapsingHeader("Physics constants (/root/Physics)", ImGuiTreeNodeFlags_DefaultOpen))
    {
        const auto consts = PhysicsConstants();
        if (consts.empty()) ImGui::TextDisabled("Not found yet");
        else if (ImGui::BeginTable("##consts", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV))
        {
            for (const auto& c : consts)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(c.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(c.value.c_str());
            }
            ImGui::EndTable();
        }
    }

    if (ImGui::CollapsingHeader("Shot log (logs\\shots.csv)", ImGuiTreeNodeFlags_DefaultOpen))
    {
        const auto shots = RecentShots();
        ImGui::Text("%zu shot(s) this session%s", shots.size(), g_shots.active ? "  - shot in progress" : "");
        if (ImGui::Button("Open shots.csv"))
            ShellExecuteA(nullptr, "open", logs::Path("shots.csv").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
        if (!shots.empty() && ImGui::BeginTable("##shots", 10, flags, ImVec2(0, 220)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            for (const char* h : { "#", "Time", "Angle", "Aim err", "Peak u/s", "First hit", "Pocketed", "Secs", "Elev", "Jump" }) ImGui::TableSetupColumn(h);
            ImGui::TableHeadersRow();
            for (auto it = shots.rbegin(); it != shots.rend(); ++it)
            {
                std::string pocketed;
                for (auto& p : it->pocketed) pocketed += (pocketed.empty() ? "" : " ") + p;
                if (it->scratch) pocketed += pocketed.empty() ? "SCRATCH" : " +SCRATCH";
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%d", it->number);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(it->time.c_str());
                ImGui::TableNextColumn(); ImGui::Text("%.1f", it->angleDeg);
                ImGui::TableNextColumn();
                if (std::isfinite(it->aimErrDeg)) ImGui::Text("%+.2f", it->aimErrDeg);
                else ImGui::TextUnformatted("-");
                ImGui::TableNextColumn(); ImGui::Text("%.2f", it->peakSpeed);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(it->firstHit.empty() ? "-" : it->firstHit.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(pocketed.empty() ? "-" : pocketed.c_str());
                ImGui::TableNextColumn(); ImGui::Text("%.1f", it->seconds);
                ImGui::TableNextColumn(); ImGui::Text("%.1f", it->elevationDeg);
                ImGui::TableNextColumn();
                if (it->jumped) ImGui::Text("%.2f air, %.2f high", it->airDist, it->maxHeight);
                else ImGui::TextUnformatted("-");
            }
            ImGui::EndTable();
        }
    }
}
}
