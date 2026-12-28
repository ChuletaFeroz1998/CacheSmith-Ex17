#include "preload.h"
// DirectX 12 precompiler process for Unreal Engine games. Like worker.h, it runs as a copy of this
// program named like the game, so the NVIDIA driver files the results under the game's name.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include "lanes.h"
#include "poe2_plan.h"
#include "re_plan.h"
#include "red_plan.h"
#include "messiah_plan.h"
#include "frost_plan.h"
#include "stingray_plan.h"
#include "halo.h"
#include "unity_plan.h"
#include "unreal_plan.h"
#include "worker.h"

namespace worker12 {
using namespace unreal;
using worker::Com;

// What every thread is compiling (item + 1). The parent reads it to find the culprit after a crash.
static const int MAX_THREADS = 64;
struct Flight { volatile LONG item[MAX_THREADS]; volatile LONG low; };  // low: all the items before it are done

struct Job {
    std::vector<fs::path> paks;
    std::vector<PlanShader> shaders;
    std::vector<PlanItem> items;
    struct Own { std::vector<uint8_t> cbs; std::vector<uint32_t> res; };
    std::vector<poe2::Form> forms;
    std::vector<Own> own;  // Path of Exile 2: what each shader uses, by register
    uint32_t known = 0, rules = 0;
    bool kuro = false;
    aes::Key key;
    // <game>\<project>\Content\Paks\x.pak -> <game>
    fs::path game() const { return rules == poe2::RULES && !paks.empty() ? paks.back().parent_path() : (rules == reengine::RULES || rules == frostbite::OURS || rules == stingray::OURS || rules == halo::OURS) && paks.size() > 1 ? paks[1].parent_path() : paks.empty() ? fs::path() : paks[0].parent_path().parent_path().parent_path().parent_path(); }
    bool open(const wchar_t* path) {
        std::vector<uint8_t> d;
        if (!worker::readFile(path, d)) return false;
        try {
            Reader r(d.data(), d.size());
            PlanHeader h = r.get<PlanHeader>();
            if (h.magic != PLAN_MAGIC) return false;
            if (h.keyed & 1) key.load(h.key);
            kuro = h.keyed & 2;
            for (uint32_t i = 0; i < h.paks; i++) {
                uint32_t n = r.get<uint32_t>();
                r.need(n);
                std::string s((const char*)r.d + r.at, n);
                r.skip(n);
                int w = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
                std::wstring p(w, 0);
                if (w) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &p[0], w);
                paks.push_back(p);
            }
            for (uint32_t i = 0; i < h.shaders; i++) shaders.push_back(r.get<PlanShader>());
            for (uint32_t i = 0; i < h.items; i++) {
                items.push_back(r.get<PlanItem>());
                for (uint32_t s : items.back().s) if (s != NOTHING && s >= h.shaders) return false;
                if (h.rules == poe2::RULES) { }  // there it is the root signature
                else for (uint32_t s : items.back().spare) if (s != NOTHING && s >= h.shaders) return false;
                if (items.back().s[front(items.back())] == NOTHING) return false;
            }
            known = h.known;
            rules = h.rules;
            if (rules == poe2::RULES) {
                std::vector<uint8_t> e;
                if (!worker::readFile((fs::path(path).parent_path() / L"poe2_shaders.bin").c_str(), e)) return false;
                Reader q(e.data(), e.size());
                for (uint32_t i = 0; i < h.shaders; i++) {
                    Own o;
                    o.cbs.resize(q.get<uint8_t>());
                    o.res.resize(q.get<uint8_t>());
                    for (auto& x : o.cbs) x = q.get<uint8_t>();
                    for (auto& x : o.res) x = q.get<uint32_t>();
                    own.push_back(o);
                }
                std::vector<uint8_t> l;
                if (!worker::readFile((fs::path(path).parent_path() / L"poe2_layouts.txt").c_str(), l)) return false;
                for (size_t a = 0, b; a < l.size(); a = b + 1) { b = a; while (b < l.size() && l[b] != '\n') b++; forms.push_back(poe2::readForm(std::string(l.begin() + a, l.begin() + b).c_str())); }
                for (const PlanItem& x : items) if (x.spare[0] >= forms.size()) return false;
            }
            return known <= h.items;
        } catch (std::exception&) { return false; }
    }
};

// The two NVAPI calls Unreal uses for shaders with NVIDIA extensions (identifiers and layout from NVIDIA's public
// nvapi headers, MIT). nvapi64.dll comes with the driver.
struct Nvapi {
    struct Slot { uint32_t baseVersion, extension, version, uav, space; };
    typedef int(__cdecl* InitFn)();
    typedef int(__cdecl* ComputeFn)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, uint32_t, const Slot**, ID3D12PipelineState**);
    typedef int(__cdecl* GraphicsFn)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, uint32_t, const Slot**, ID3D12PipelineState**);
    ComputeFn c = nullptr;
    GraphicsFn g = nullptr;
    void open() {
        HMODULE dll = LoadLibraryW(L"nvapi64.dll");
        auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
        InitFn init = query ? (InitFn)query(0x0150e828) : nullptr;
        if (!init || init() != 0) return;
        c = (ComputeFn)query(0x2762deac);
        g = (GraphicsFn)query(0x2fc28856);
    }
    void askAtomics(ID3D12Device* d) {
        HMODULE dll = GetModuleHandleW(L"nvapi64.dll");
        auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
        auto ask = query ? (int(__cdecl*)(ID3D12Device*, uint32_t, bool*))query(0x3dfacec8) : nullptr;
        bool yes = false;
        if (ask) ask(d, 20, &yes);
    }
    // Settings for everything the device creates from now on. `states`: NVAPI_D3D12_PIPELINE_CREATION_STATE_FLAGS.
    int told[2] = {1, 1};  // what the library answered; 0 = fine
    void device(ID3D12Device* d, bool slots, uint32_t states) {
        HMODULE dll = GetModuleHandleW(L"nvapi64.dll");
        auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
        if (!query) return;
        if (slots) if (auto f = (int(__cdecl*)(IUnknown*, uint32_t, uint32_t))query(0xac2dfeb5)) told[0] = f(d, 0, 1001);
        if (states) if (auto f = (int(__cdecl*)(IUnknown*, const void*))query(0x5c607a27)) {
            ID3D12Device5* five = nullptr;
            uint32_t wanted[2] = {8 | 1 << 16, states};
            if (SUCCEEDED(d->QueryInterface(__uuidof(ID3D12Device5), (void**)&five))) { told[1] = f(five, wanted); five->Release(); }
        }
    }
    // Where the extensions are, for what this thread creates from now on; ~0 = nowhere. What Unreal does since 5.6.
    bool local(ID3D12Device* d, uint32_t uav, uint32_t where) const {
        HMODULE dll = GetModuleHandleW(L"nvapi64.dll");
        auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
        auto f = query ? (int(__cdecl*)(IUnknown*, uint32_t, uint32_t))query(0x43d867c0) : nullptr;
        return f && !f(d, uav, where);
    }
    bool ready() const { return c && g; }
    uint32_t space = 0;  // of the registers: 1001 from Unreal 5.8 on
    Slot slot(uint32_t uav, bool apart) const { return {8 | 1 << 16, 5, sizeof(Slot) | 1 << 16, uav, apart ? 1001 : space}; }
    static HRESULT result(int status) { return status == 0 ? S_OK : MAKE_HRESULT(1, 0x7FF, status & 0xffff); }
    HRESULT compute(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* p, uint32_t uav, bool apart, ID3D12PipelineState** out) {
        Slot s = slot(uav, apart);
        const Slot* list[1] = {&s};
        return result(c(d, p, 1, list, out));
    }
    HRESULT graphics(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* p, uint32_t uav, bool apart, ID3D12PipelineState** out) {
        Slot s = slot(uav, apart);
        const Slot* list[1] = {&s};
        return result(g(d, p, 1, list, out));
    }
};

// How a game creates its pipelines. The defaults are Unreal's; a studio may have changed any of this, and the
// driver's cache only recognizes a pipeline when all of it is the same. `find` works out what a game uses.
struct Spec {
    // About the whole process: the game's own DirectX runtime, device level 12_1, asking NVAPI for 64-bit atomics,
    // what is passed as shader (0 = up to its optional data, 1 = its own length, 2 = everything).
    unsigned runtime = 0, level = 0, atomics = 0, code = 0;
    // About the root signature: table sizes; fixed samplers (0 = yes, 1 = none, 2 = as in 4.25); data flags
    // (0 = yes, 1 = none, 2 = version 1.0); 1 = do not deny access to unused stages; more flags.
    // In `extra`, besides the flags of DirectX: 0x1000 = UAVs of vertex shaders count too, 0x2000 = no diagnostic buffer,
    // 0x4000 = every table, as in 4.x, 0x8000 = UAVs of mesh shaders count too. Of every pipeline: 0x10000 = NVIDIA's table,
    // 0x100000 = diagnostic buffer, 0x200000 = root constants, 0x400000 = AMD's buffer.
    // (0x800000 and 0x1000000: NVIDIA's table goes first or last of those four.)
    // Without a mesh shader: 0x2000000 = created through NVIDIA's call, 0x4000000 = with the extensions set for the thread.
    // 0x8000000 = mesh and amplification shaders are never denied,
    // 0x10000000 = only mesh shaders (Gears of War: E-Day, seen in a recording).
    // 0x20000000 = the two ways above only for compute, 0x40000000 = compute created as a list of parts, 0x80000000 = with
    // the extensions set to nowhere for the thread, what Unreal leaves after one that used them. Told to NVIDIA's library for the whole
    // device: 0x20000 = where its extensions are, 0x40000 = support for clusters of triangles, 0x80000 = for opacity micromaps.
    unsigned srv = 64, samplers = 16, uav = 16, fixed = 0, data = 0, open = 0, extra = 0;
    // NVIDIA's crash reports (Aftermath), from the game's own copy: 0 = no, 1 = only loaded, 2 = crash dumps,
    // 3 = the same, keeping shader data for later; + 10 = also started on the device; + 20, 30, 40, 50 = and with
    // resource tracking, with everything Unreal offers, with shader data, with shader errors;
    // + 60 = everything, as in NVIDIA's own sample; + 70 = the same without call stacks; + 80 and more: see Aftermath::after.
    // 4 and 5 are 2 and 3 with a function to receive the shader data, as Unreal does.
    unsigned aftermath = 0;
    // What the process creates before anything else, which can change the keys of what comes after (found by the user with
    // FSR in Stellar Blade). 1 = the smallest shaders with an empty root signature, 2 = 16 of FSR, from the game's library,
    // 3 = all those of FSR, 4 = 1 and 2, 5 = 1 and 3; 8 = some graphics pipelines of the game; 16 = Intel's XeSS, started
    // from the game's own copy, as Unreal's plugin does when the game opens; 32 = a DirectX 11 device with its window, made
    // and closed before DirectX 12, as the overlay of Epic Online Services does (The Outlast Trials); 64 = the same, kept open;
    // 128 = that overlay's own library loaded, from where Windows says it is, without starting it;
    // 256 = the game's own Epic Online Services SDK started (EOS_Initialize + EOS_Platform_Create, with made-up ids, never the
    // game's), before DirectX, which is when the overlay puts in its hooks (Epic's documentation); its log goes to eos_log.txt.
    // 512 = one graphics pipeline that draws a texture, like the one that overlay creates on the game's device just before the
    // game's own (seen in a recording of Ready or Not), with shaders of ours; 1024 = the same with the overlay's, read from the
    // copy Windows says is installed, only to compare; 2048 = only the root signature of that pipeline.
    unsigned first = 0;
    static const int COUNT = 13, OLD = 12;  // OLD: without `first`, as saved by earlier versions
    unsigned* at(int i) { unsigned* p[COUNT] = {&runtime, &level, &atomics, &code, &srv, &samplers, &uav, &fixed, &data, &open, &extra, &aftermath, &first}; return p[i]; }
    std::string text() const {
        std::string s;
        Spec c = *this;
        for (int i = 0; i < COUNT; i++) s += (i ? "," : "") + std::to_string(*c.at(i));
        return s;
    }
    bool parse(const char* t) {
        Spec c;
        for (int i = 0; i < COUNT; i++) {
            char* e;
            unsigned long v = strtoul(t, &e, 10);
            if (e == t || (i + 1 < OLD && *e != ',')) return false;
            *c.at(i) = (unsigned)v;
            if (*e != ',') break;
            t = e + 1;
        }
        *this = c;
        return true;
    }
    int changes() const { Spec a = *this, b; int n = 0; for (int i = 0; i < COUNT; i++) n += *a.at(i) != *b.at(i); return n; }
    std::string words() const {  // what differs from Unreal's
        static const char* names[COUNT] = {"game's DirectX", "level 12_1", "atomics", "code", "textures", "samplers", "UAVs", "fixed samplers", "data flags", "no deny", "flags", "Aftermath", "first"};
        Spec a = *this, b;
        std::string s;
        for (int i = 0; i < COUNT; i++) if (*a.at(i) != *b.at(i)) s += (s.empty() ? "" : ", ") + std::string(names[i]) + (i < 3 || i == 9 ? "" : " " + std::to_string(*a.at(i)));
        return s.empty() ? "as Unreal" : s;
    }
};

// Starts the game's own copy of NVIDIA's Aftermath library, with the calls and values in NVIDIA's public documentation.
struct Aftermath {
    static void __cdecl dump(const void*, uint32_t, void*) {}
    // The library only takes the version it was made with, or older ones.
    template <class F> static int call(F f) {
        int r = 0;
        for (int v = 0x21B; v >= 0x20B; v--) if ((r = f(v)) == 1) break;
        return r;
    }
    HMODULE dll = nullptr;
    int dumps = 0, device = 0;  // results: 1 = success, -1 = the library is not there
    static fs::path file(const fs::path& game) {
        std::error_code ec;
        fs::path here = game / "GFSDK_Aftermath_Lib.x64.dll";  // RE Engine
        return fs::exists(here, ec) ? here : game / "Engine/Binaries/ThirdParty/NVIDIA/NVaftermath/Win64/GFSDK_Aftermath_Lib.x64.dll";
    }
    void before(unsigned mode, const fs::path& game) {  // has to happen before the device is created
        if (!mode) return;
        dll = LoadLibraryW(fs::path(file(game)).make_preferred().c_str());
        if (!dll) { dumps = device = -1; return; }
        if (mode % 10 < 2) return;
        auto f = (int(__cdecl*)(int, uint32_t, uint32_t, void*, void*, void*, void*, void*))(void*)GetProcAddress(dll, "GFSDK_Aftermath_EnableGpuCrashDumps");
        dumps = f ? call([&](int v) { return f(v, 1, mode % 10 == 3 || mode % 10 == 5, (void*)dump, mode % 10 >= 4 ? (void*)dump : nullptr, nullptr, nullptr, nullptr); }) : -1;
    }
    void after(unsigned mode, ID3D12Device* d) {
        if (mode < 10 || !dll) return;
        // 1 = markers, 2 = resources, 0x40000000 = call stacks, 8 = shader data, 16 = shader errors
        static const uint32_t C = 0x40000000, flags[18] = {0, 0, 2, 1 | 2 | C, 8, 16, 1 | 2 | C | 8, 1 | 2 | 8, 2 | 8, 1 | 8, 1 | C | 8, 1, 1 | C, 1 | 2, 8 | 16, 2 | 8 | 16, 1 | 2 | 8 | 16, 1 | 2 | C | 8 | 16};
        auto f = (int(__cdecl*)(int, uint32_t, ID3D12Device*))(void*)GetProcAddress(dll, "GFSDK_Aftermath_DX12_Initialize");
        device = f ? call([&](int v) { return f(v, flags[mode / 10 % 18], d); }) : -1;
    }
};

// The driver's profile for a program: it changes how shaders are kept in the cache, and some games are recognized not
// only by the name of the .exe but also by the folders or files around it. (Identifiers and layout from NVIDIA's public
// nvapi headers, MIT.) Nothing is changed in the profiles.
struct Profile {
    std::string name, text;        // name: empty if there is none; text: everything, for the report
    std::wstring files;            // files that must be next to the .exe, separated by ':'
    int error = -1;
    explicit Profile(const std::wstring& exe) {
        HMODULE dll = LoadLibraryW(L"nvapi64.dll");
        auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
        if (!query) { text = "no NVIDIA driver"; return; }
        auto init = (int(__cdecl*)())query(0x0150e828);
        auto create = (int(__cdecl*)(void**))query(0x0694d52e);
        auto load = (int(__cdecl*)(void*))query(0x375dbd6b);
        auto find = (int(__cdecl*)(void*, wchar_t*, void**, void*))query(0xeee566b2);
        auto info = (int(__cdecl*)(void*, void*, void*))query(0x61cd6fd6);
        auto list = (int(__cdecl*)(void*, void*, uint32_t, uint32_t*, void*))query(0xae3039da);
        auto close = (int(__cdecl*)(void*))query(0xdad9cff8);
        void *session = nullptr, *profile = nullptr;
        if (!init || !create || !load || !find || !info || !list || !close || init() || create(&session)) { text = "not available"; return; }
        auto word = [](const uint8_t* p) { std::wstring s((const wchar_t*)p, 2048); return s.substr(0, s.find(L'\0')); };
        auto plain = [](const std::wstring& w) { std::string s; for (wchar_t c : w) s += c < 128 ? (char)c : '?'; return s; };
        std::vector<wchar_t> path(2048);
        wcsncpy(path.data(), exe.c_str(), 2047);
        std::vector<uint32_t> app(20492 / 4), p(4116 / 4);
        app[0] = 20492 | 4 << 16;
        p[0] = 4116 | 1 << 16;
        error = load(session);
        if (!error) error = find(session, path.data(), &profile, app.data());
        if (!error) error = info(session, profile, p.data());
        if (error) text = "none (" + std::to_string(error) + ")";
        else {
            const uint8_t* a = (const uint8_t*)app.data();  // version, predefined, name, friendly name, launcher, files, flags, command line
            name = plain(word((const uint8_t*)&p[1]));
            files = word(a + 8 + 3 * 4096);
            text = name + "\n  program: " + plain(word(a + 8)) + "\n  launcher: " + plain(word(a + 8 + 2 * 4096)) + "\n  files next to it: " + plain(files) +
                   "\n  command line: " + (app[2 + 4 * 1024] & 2 ? plain(word(a + 12 + 4 * 4096)) : "") + "\n  settings:";
            std::vector<uint8_t> s(12320);
            for (uint32_t i = 0; i < std::min<uint32_t>(p[1028], 40); i++) {
                uint32_t n = 1, version = 12320 | 1 << 16, id, type, value;
                memcpy(&s[0], &version, 4);
                if (list(session, profile, i, &n, s.data()) || !n) break;
                memcpy(&id, &s[4100], 4); memcpy(&type, &s[4104], 4); memcpy(&value, &s[4120 + 4100], 4);
                char line[64];
                snprintf(line, sizeof line, " %08X=%08X(%u)", id, value, type);
                text += line;
            }
        }
        close(session);
    }
};

struct Gpu {
    unsigned rules = 0;  // see PlanHeader
    bool mesh = false;   // the GPU has mesh shaders
    fs::path game;  // its folder, for Aftermath
    std::wstring notes;  // the job's folder, for eos_log.txt
    Aftermath aftermath;
    Spec spec;
    Com<ID3D12Device> dev;
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
    D3D12_RESOURCE_BINDING_TIER tier = D3D12_RESOURCE_BINDING_TIER_1;
    std::mutex m;
    struct Root { ID3D12RootSignature* made = nullptr; std::string bytes; };
    std::map<std::vector<uint32_t>, Root> roots;
    Nvapi nvapi;
    float bias = 0;  // anything but 0 gives root signatures no game uses; only for the check

    int open() {
        if (spec.first & 256) eosStart();  // before DXGI too: the overlay detours the factory, and the adapter comes from it
        Com<IDXGIFactory1> factory;
        if (FAILED(preload::factory1(__uuidof(IDXGIFactory1), (void**)factory.out()))) return 3;
        Com<IDXGIAdapter1> adapter;
        bool found = false;
        wchar_t any[4];
        bool test = GetEnvironmentVariableW(L"SHADERWARM_ANY_GPU", any, 4) != 0;
        for (UINT i = 0; factory->EnumAdapters1(i, adapter.out()) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d;
            adapter->GetDesc1(&d);
            if (d.VendorId == 0x10DE || test) { found = true; break; }
        }
        if (!found) return 8;
        if (spec.first & 128) epicOverlay();
        if (spec.first & 96) overlay(spec.first & 64);
        aftermath.before(spec.aftermath, game);
        HMODULE dll = LoadLibraryW(L"d3d12.dll");
        auto create = (PFN_D3D12_CREATE_DEVICE)(void*)preload::find("D3D12CreateDevice", L"d3d12.dll");  // a d3d12.dll of ReShade, if one was picked
        serialize = dll ? (PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE)(void*)GetProcAddress(dll, "D3D12SerializeVersionedRootSignature") : nullptr;
        if (!create || !serialize) return 4;
        for (auto level : {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0})  // the highest, as Unreal does
            if ((spec.level || level == D3D_FEATURE_LEVEL_11_0) && SUCCEEDED(create(adapter.p, level, __uuidof(ID3D12Device), (void**)dev.out()))) break;
        if (!dev.p) return 4;
        aftermath.after(spec.aftermath, dev);
        D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o))) tier = o.ResourceBindingTier;
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 m7 = {};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &m7, sizeof m7))) mesh = m7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
        if (rules == poe2::RULES) return 0;  // nothing of NVIDIA's: seen with a separate program
        nvapi.open();
        if (spec.atomics) nvapi.askAtomics(dev);
        nvapi.device(dev, spec.extra & 0x20000, (spec.extra & 0x80000 ? 1 : 0) | (spec.extra & 0x40000 ? 4 : 0));
        prelude();
        return 0;
    }

    std::vector<ID3D12PipelineState*> kept;  // alive until the process ends
    unsigned preluded = 0, wanted = 0;
    void epicOverlay() {
        wchar_t folder[1024] = L"";
        for (const wchar_t* name : {L"OverlayPath", L"OverlayPath_off"}) {  // the second: turned off by hand, for a test
            DWORD size = sizeof folder;
            if (!*folder && RegGetValueW(HKEY_CURRENT_USER, L"SOFTWARE\\Epic Games\\EOS", name, RRF_RT_REG_SZ, nullptr, folder, &size)) *folder = 0;
        }
        if (!*folder) return;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(folder, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string n = lower(it->path().filename().string());
            if (n.compare(0, 12, "eosovh-win64") || it->path().extension() != ".dll") continue;
            wanted++;
            if (LoadLibraryExW(fs::path(it->path()).make_preferred().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) preluded++;
            return;
        }
    }
    // Epic Online Services, as a game starts it: only the public C functions of the SDK, from the game's own copy.
    // The ids are made up on purpose: nothing is sent in the game's name. The overlay installs its graphics hooks
    // in EOS_Platform_Create, before any device exists. A thread keeps ticking the platform until the process ends.
    void eosStart() {
        fs::path dll;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(game, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it.depth() > 7) { it.disable_recursion_pending(); continue; }
            if (lower(it->path().filename().string()) == "eossdk-win64-shipping.dll") { dll = it->path(); break; }
        }
        static FILE* log = nullptr;
        if (!log && !notes.empty()) log = _wfopen((notes + L"eos_log.txt").c_str(), L"wb");
        auto note = [](const char* a, const char* b) { if (log) { fprintf(log, "%s %s\n", a, b ? b : ""); fflush(log); } };
        wanted++;
        if (dll.empty()) { note("no EOSSDK-Win64-Shipping.dll in", game.string().c_str()); return; }
        note("SDK:", dll.string().c_str());
        HMODULE m = LoadLibraryExW(dll.make_preferred().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) { note("could not load it", nullptr); return; }
        struct Msg { const char* category; const char* message; int level; };
        typedef void (*LogFn)(const Msg*);
        auto setLog = (int (*)(LogFn))(void*)GetProcAddress(m, "EOS_Logging_SetCallback");
        auto setLevel = (int (*)(int, int))(void*)GetProcAddress(m, "EOS_Logging_SetLogLevel");
        auto init = (int (*)(const void*))(void*)GetProcAddress(m, "EOS_Initialize");
        auto create = (void* (*)(const void*))(void*)GetProcAddress(m, "EOS_Platform_Create");
        auto tick = (void (*)(void*))(void*)GetProcAddress(m, "EOS_Platform_Tick");
        if (!init || !create || !tick) { note("the SDK lacks its functions", nullptr); return; }
        struct Init { int api; void *alloc, *realloc, *release; const char *product, *version; void *reserved, *system, *affinity; } io = {};
        io.product = "CacheSmith"; io.version = "1.0";
        int r = -1;
        for (int api : {5, 4, 3, 2, 1}) { io.api = api; if ((r = init(&io)) == 0 || r == 15 /* already */) break; }
        char line[96];
        snprintf(line, sizeof line, "EOS_Initialize: %d (api %d)", r, io.api);
        note(line, nullptr);
        if (r != 0 && r != 15) return;
        // Logging works only once the SDK is initialized.
        if (setLog) {
            int lr = setLog([](const Msg* x) { if (log && x) { fprintf(log, "[%d] %s: %s\n", x->level, x->category ? x->category : "", x->message ? x->message : ""); fflush(log); } });
            int vr = setLevel ? setLevel(0x7fffffff, 600) : -1;  // every category, very verbose
            snprintf(line, sizeof line, "log: %d, level: %d", lr, vr);
            note(line, nullptr);
        }
        // EOS_Platform_Options as in Epic's public header; fields of later versions are appended, so they stay zero here.
        struct Options {
            int api; const void* reserved; const char *product, *sandbox, *clientId, *clientSecret; int isServer; const char *key, *country, *locale, *deployment;
            unsigned long long flags; const char* cache; unsigned tick; const void *rtc, *integrated, *system; double* timeout; const void* later[8];
        };
        static char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        Options o = {};
        o.product = o.sandbox = o.deployment = o.clientId = "shaderwarmtest00000000000000000";  // made up: no product of anyone
        o.clientSecret = "shaderwarmtest";
        o.cache = tmp;
        o.flags = 0x100;  // EOS_PF_ENABLE_OVERLAY_DEBUG_LOGGING: the overlay says more in the log
        void* platform = nullptr;
        for (int api : {15, 14, 13, 12, 11, 10, 9, 8}) {
            o.api = api;
            platform = create(&o);
            snprintf(line, sizeof line, "EOS_Platform_Create, api %d: %s", api, platform ? "made" : "refused");
            note(line, nullptr);
            if (platform) break;
        }
        if (!platform) return;
        preluded++;
        std::thread([=] { for (;;) { tick(platform); Sleep(16); } }).detach();  // the only thread that ticks it
        Sleep(1500);  // so whatever it starts is in place before DirectX
        // EOS_Platform_GetDesktopCrossplayStatus says whether the overlay loaded (only informational, per Epic):
        // 0 ok, 1 not started by the bootstrapper, 2-4 service, 5 overlay off, 6 not installed, 7 trust check failed, 8 load failed.
        if (auto status = (int (*)(void*, const int*, int*))(void*)GetProcAddress(m, "EOS_Platform_GetDesktopCrossplayStatus")) {
            int ask = 1, out[2] = {-1, 0};
            int r2 = status(platform, &ask, out);
            snprintf(line, sizeof line, "overlay status: result %d, status %d, service %d", r2, out[0], out[1]);
            note(line, nullptr);
        }
        // The plainest proof: is the overlay's own library in this process now?
        for (const wchar_t* name : {L"EOSOVH-Win64-Shipping.dll", L"EOSOverlayRenderer-Win64-Shipping.exe"}) {
            wchar_t where[MAX_PATH] = L"";
            HMODULE h = GetModuleHandleW(name);
            if (h) GetModuleFileNameW(h, where, MAX_PATH);
            snprintf(line, sizeof line, "%ls: %s", name, h ? "loaded" : "not loaded");
            note(line, h ? fs::path(where).string().c_str() : nullptr);
        }
        note("ticking; DirectX 12 starts now", nullptr);
    }
    void overlay(bool keep) {
        HMODULE dll = LoadLibraryW(L"d3d11.dll");
        auto make = dll ? (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)(void*)GetProcAddress(dll, "D3D11CreateDeviceAndSwapChain") : nullptr;
        HWND window = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!make || !window) return;
        DXGI_SWAP_CHAIN_DESC d = {};
        d.BufferCount = 1;
        d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.OutputWindow = window;
        d.SampleDesc.Count = 1;
        d.Windowed = TRUE;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        IDXGISwapChain* chain = nullptr;
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        if (SUCCEEDED(make(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &d, &chain, &device, nullptr, &context))) preluded++;
        if (keep) return;  // they stay until the process ends
        if (context) context->Release();
        if (device) device->Release();
        if (chain) chain->Release();
        DestroyWindow(window);
    }
    void xess() {  // the calls and their parameters are those of Intel's public header
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(game, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (lower(it->path().filename().string()) != "libxess.dll") continue;
            HMODULE dll = LoadLibraryExW(fs::path(it->path()).make_preferred().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            auto make = dll ? (int(__cdecl*)(ID3D12Device*, void**))(void*)GetProcAddress(dll, "xessD3D12CreateContext") : nullptr;
            auto build = dll ? (int(__cdecl*)(void*, void*, bool, uint32_t))(void*)GetProcAddress(dll, "xessD3D12BuildPipelines") : nullptr;
            void* context = nullptr;
            wanted++;
            const int got = make ? make(dev, &context) : dll ? -1000 : -2000 - (int)GetLastError();
            worker::say("XESS %u %u\n", (unsigned)-got, build ? 1u : 0u);  // 0 = fine; 1000: without the function; 2000 and more: not loaded
            if (got >= 0 && context) { preluded++; if (build && build(context, nullptr, true, 0) >= 0) preluded++; }
            return;  // the context stays until the process ends
        }
    }
    // What Epic's overlay leaves on the device before the game's first pipeline: the description is the one in the recording.
    void overlayPipeline(unsigned how) {
        D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
        D3D12_ROOT_PARAMETER table = {};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {1, &range};
        table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0 = {1, &table, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        Com<ID3DBlob> blob, error, vs, ps;
        Com<ID3D12RootSignature> r;
        wanted++;
        if (FAILED(serialize(&d, blob.out(), error.out())) ||
            FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)r.out()))) return;
        preluded++;
        r->AddRef();  // stays, as the overlay's
        if (how == 2048) return;
        wanted++;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC g = {};
        std::vector<uint8_t> file;
        if (how == 1024) {
            wchar_t folder[1024] = L"";
            for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) for (const wchar_t* name : {L"OverlayPath", L"OverlayPath_off"}) {
                DWORD size = sizeof folder;
                if (!*folder && RegGetValueW(root, L"SOFTWARE\\Epic Games\\EOS", name, RRF_RT_REG_SZ, nullptr, folder, &size)) *folder = 0;
            }
            if (!*folder || !worker::readFile((std::wstring(folder) + L"\\EOSOVH-Win64-Shipping.dll").c_str(), file)) return;
            static const uint8_t mine[2][16] = {{0xf5, 0xb3, 0xcc, 0x86, 0xf9, 0xdf, 0xce, 0x35, 0xf1, 0x3b, 0x56, 0xbd, 0x8f, 0x23, 0x0f, 0x59},
                                                {0x34, 0x9b, 0x9b, 0xa7, 0x06, 0xf5, 0x90, 0xe3, 0xc6, 0x5d, 0x5c, 0x06, 0x21, 0xd3, 0x4c, 0xe9}};
            for (size_t i = 0; i + 64 < file.size(); i++) {
                if (file[i] != 'D' || memcmp(&file[i], "DXBC", 4)) continue;
                const uint32_t size = dxbc::u32(&file[i + 24]);
                if (size > file.size() - i) continue;
                if (!memcmp(&file[i + 4], mine[0], 16)) g.VS = {&file[i], size};
                if (!memcmp(&file[i + 4], mine[1], 16)) g.PS = {&file[i], size};
            }
            if (!g.VS.pShaderBytecode || !g.PS.pShaderBytecode) return;
        } else {
            HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = dc ? (pD3DCompile)(void*)GetProcAddress(dc, "D3DCompile") : nullptr;
            const char v[] = "void main(float2 t:TEXCOORD0,out float4 p:SV_Position,out float2 u:TEXCOORD0){p=float4(t.x*2-1,1-t.y*2,0,1);u=t;}";
            const char c[] = "Texture2D shown:register(t0);SamplerState how:register(s0);float4 main(float4 p:SV_Position,float2 u:TEXCOORD0):SV_Target{return shown.Sample(how,u);}";
            if (!compile || FAILED(compile(v, sizeof v - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs.out(), error.out())) ||
                FAILED(compile(c, sizeof c - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, ps.out(), error.out()))) return;
            g.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            g.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        }
        const D3D12_INPUT_ELEMENT_DESC input = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        g.pRootSignature = r;
        g.InputLayout = {&input, 1};
        g.SampleMask = ~0u;
        g.BlendState.RenderTarget[0] = {TRUE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
        g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        g.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        g.RasterizerState.DepthClipEnable = TRUE;
        g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        g.NumRenderTargets = 1;
        g.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
        g.SampleDesc.Count = 1;
        ID3D12PipelineState* p = nullptr;
        if (SUCCEEDED(dev->CreateGraphicsPipelineState(&g, __uuidof(ID3D12PipelineState), (void**)&p))) { kept.push_back(p); preluded++; }
    }
    void prelude() {
        for (unsigned how : {2048u, 512u, 1024u}) if (spec.first & how) overlayPipeline(how);
        if (spec.first & 16 && !game.empty()) xess();
        if ((spec.first & 7) == 1 || (spec.first & 7) == 4 || (spec.first & 7) == 5) {
            HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
            auto compile = dc ? (pD3DCompile)(void*)GetProcAddress(dc, "D3DCompile") : nullptr;
            Com<ID3DBlob> vs, cs, blob, error;
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
            d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            Com<ID3D12RootSignature> r;
            const char v[] = "float4 main(uint i:SV_VertexID):SV_Position{return float4(i&1,i>>1,0,1);}", c[] = "[numthreads(1,1,1)]void main(){}";
            if (compile && SUCCEEDED(compile(v, sizeof v - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs.out(), error.out())) &&
                SUCCEEDED(compile(c, sizeof c - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, cs.out(), error.out())) &&
                SUCCEEDED(serialize(&d, blob.out(), error.out())) &&
                SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)r.out()))) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC g = {};
                g.pRootSignature = r;
                g.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
                g.SampleMask = ~0u;
                g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                g.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                g.SampleDesc.Count = 1;
                ID3D12PipelineState* p = nullptr;
                if (SUCCEEDED(dev->CreateGraphicsPipelineState(&g, __uuidof(ID3D12PipelineState), (void**)&p))) { kept.push_back(p); preluded++; }
                D3D12_COMPUTE_PIPELINE_STATE_DESC k = {};
                k.pRootSignature = r;
                k.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
                p = nullptr;
                if (SUCCEEDED(dev->CreateComputePipelineState(&k, __uuidof(ID3D12PipelineState), (void**)&p))) { kept.push_back(p); preluded++; }
            }
        }
        const unsigned most = spec.first & 7, limit = most == 2 || most == 4 ? 16 : most == 3 || most == 5 ? 400 : 0;
        if (!limit || game.empty()) return;
        std::error_code ec;
        unsigned made = 0;
        for (auto it = fs::recursive_directory_iterator(game, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::string name = lower(it->path().filename().string());
            if (name.find("fidelityfx") == std::string::npos || it->path().extension() != ".dll") continue;
            std::vector<uint8_t> b;
            if (!worker::readFile(it->path().c_str(), b)) continue;
            for (size_t i = 0; i + 64 < b.size() && made < limit; i++) {  // compute shaders with their root signature inside
                if (b[i] != 'D' || memcmp(&b[i], "DXBC", 4)) continue;
                uint32_t size = dxbc::u32(&b[i + 24]), len = 0;
                if (size < 64 || size > b.size() - i || dxbc::u32(&b[i + 28]) > 20) continue;
                if (!dxbc::chunk(&b[i], size, "RTS0", &len)) continue;
                const uint8_t* code = dxbc::chunk(&b[i], size, "DXIL", &len);
                if (!code || len < 8 || dxbc::u32(code) >> 16 != 5) continue;
                wanted++;
                Com<ID3D12RootSignature> r;
                if (FAILED(dev->CreateRootSignature(0, &b[i], size, __uuidof(ID3D12RootSignature), (void**)r.out()))) continue;
                D3D12_COMPUTE_PIPELINE_STATE_DESC k = {};
                k.pRootSignature = r;
                k.CS = {&b[i], size};
                ID3D12PipelineState* p = nullptr;
                if (SUCCEEDED(dev->CreateComputePipelineState(&k, __uuidof(ID3D12PipelineState), (void**)&p))) { kept.push_back(p); preluded++; made++; }
            }
        }
    }

    struct Counts { uint32_t srv = 0, cbv = 0, sampler = 0, uav = 0, flags = 0; uint64_t spaces = 0; bool any() const { return srv || cbv || sampler || uav || spaces; } };
    // Unreal rounds the counts up so that many shaders share a root signature; how far depends on the GPU.
    Counts round(const PlanShader& s, bool uavs) const {
        auto up = [](uint32_t n, uint32_t most) { uint32_t p = 1; while (p < n) p *= 2; return n ? std::min(p, most) : 0; };
        Counts c;
        bool t2 = tier >= D3D12_RESOURCE_BINDING_TIER_2, t3 = tier >= D3D12_RESOURCE_BINDING_TIER_3;
        c.srv = t2 ? spec.srv : up(s.srvs, 64);
        // 5.4 and later have room for 32 samplers where the earlier ones have 16; in `spec`, 16 means Unreal's number and 32 the other.
        unsigned samplers = manySamplers(rules) && spec.samplers <= 32 ? 48 - spec.samplers : spec.samplers;
        c.sampler = t2 ? samplers : up(s.samplers, samplers);
        c.cbv = std::min<uint32_t>(s.cbs, 16);
        c.uav = !uavs ? 0 : t3 ? spec.uav : up(s.uavs, 16);
        if (rules) {  // 5.x: only what the stage needs
            bool all = everyTable(rules) || spec.extra & 0x4000;
            if (!s.srvs && !all) c.srv = 0;
            if (!s.samplers && !all) c.sampler = 0;
            if (!s.uavs && !all) c.uav = 0;
            c.flags = flagsOf(s, rules);
            if (s.flags & 64) { c.sampler = s.samplers; c.spaces = s.spaces; }  // Final Fantasy VII Rebirth, from a recording
        }
        return c;
    }

    // `stage` holds the counts for pixel, vertex, geometry, hull, domain and all, the order Unreal lays them out in.
    // In 5.x, mesh and amplification instead of hull and domain. `input`: the pipeline has vertex buffers.
    const Root& root(const Counts (&stage)[6], bool compute, bool input) {
        std::vector<uint32_t> key{compute, input, (uint32_t)(bias * 1e6f)};
        Spec now = spec;
        for (int i = 4; i < 11; i++) key.push_back(*now.at(i));
        uint32_t extra = 0;
        for (const Counts& c : stage) { key.insert(key.end(), {c.srv, c.cbv, c.sampler, c.uav, (uint32_t)c.spaces, (uint32_t)(c.spaces >> 32)}); extra |= c.flags; }
        key.push_back(extra);
        std::lock_guard<std::mutex> guard(m);
        auto it = roots.find(key);
        if (it != roots.end()) return it->second;

        static const D3D12_SHADER_VISIBILITY see[6] = {D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_VERTEX,
            D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_ALL};
        static const D3D12_ROOT_SIGNATURE_FLAGS deny[6] = {D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS,
            D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS, D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS,
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS, D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS,
            D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const int F_STATIC = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, F_LOOSE = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
        bool t2 = tier >= D3D12_RESOURCE_BINDING_TIER_2, t3 = tier >= D3D12_RESOURCE_BINDING_TIER_3;
        auto sees = [&](int i) { return rules && i == 3 ? D3D12_SHADER_VISIBILITY_MESH : rules && i == 4 ? D3D12_SHADER_VISIBILITY_AMPLIFICATION : see[i]; };

        std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
        std::vector<D3D12_ROOT_PARAMETER1> params;
        auto buffer = [&](uint32_t space) {  // a UAV every stage can see
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            p.Descriptor.RegisterSpace = space;
            p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params.push_back(p);
        };
        ranges.reserve(20 + 6 * 32);  // the parameters point into it
        auto table = [&](int i, D3D12_DESCRIPTOR_RANGE_TYPE type, uint32_t n, int flags) {
            if (!n) return;
            if (spec.data == 1) flags = 0;
            ranges.push_back({type, n, 0, 0, (D3D12_DESCRIPTOR_RANGE_FLAGS)flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable.NumDescriptorRanges = 1;
            p.DescriptorTable.pDescriptorRanges = &ranges.back();
            p.ShaderVisibility = sees(i);
            params.push_back(p);
        };
        for (int i = 0; i < 6; i++) {
            table(i, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, stage[i].srv, F_STATIC | (t2 ? F_LOOSE : 0));
            table(i, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, stage[i].sampler, t2 ? F_LOOSE : 0);
            table(i, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, stage[i].uav, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE | (t3 ? F_LOOSE : 0));
        }
        for (int i = 0; i < 6; i++)
            for (uint32_t r = 0; r < stage[i].cbv; r++) {
                D3D12_ROOT_PARAMETER1 p = {};
                p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                p.Descriptor.ShaderRegister = r;
                p.Descriptor.Flags = spec.data == 1 ? D3D12_ROOT_DESCRIPTOR_FLAG_NONE : D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC;
                p.ShaderVisibility = sees(i);
                params.push_back(p);
            }
        for (int i = 0; i < 6; i++) for (uint64_t left = stage[i].spaces; left; left >>= 5) {
            const uint32_t space = left & 31;
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, space, (D3D12_DESCRIPTOR_RANGE_FLAGS)(F_STATIC | F_LOOSE), D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable.NumDescriptorRanges = 1;
            p.DescriptorTable.pDescriptorRanges = &ranges.back();
            p.ShaderVisibility = sees(i);
            params.push_back(p);
        }
        const bool nvidia = extra & 32 || spec.extra & 0x10000;
        auto nvidiaTable = [&] {  // NVIDIA's extensions, from 5.8 on
            ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1001, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0});
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable.NumDescriptorRanges = 1;
            p.DescriptorTable.pDescriptorRanges = &ranges.back();
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params.push_back(p);
        };
        if (nvidia && spec.extra & 0x800000) nvidiaTable();
        if (extra & 8 || spec.extra & 0x400000) buffer(0x7FFF0ADE);  // AMD's intrinsics
        if (extra & 16 || spec.extra & 0x200000) {  // the "root constants" of 5.6
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants.RegisterSpace = 3;
            p.Constants.Num32BitValues = 4;
            params.push_back(p);
        }
        if (nvidia && !(spec.extra & 0x1800000)) nvidiaTable();
        if ((extra & 1 && !(spec.extra & 0x2000)) || spec.extra & 0x100000) buffer(999);         // Unreal's diagnostic buffer
        if (nvidia && (spec.extra & 0x1800000) == 0x1000000) nvidiaTable();
        // Six fixed samplers in register space 1000: point, bilinear and trilinear, each wrap and clamp.
        D3D12_STATIC_SAMPLER_DESC samplers[6] = {};
        static const D3D12_FILTER filters[3] = {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR};
        for (int i = 0; i < 6; i++) {
            D3D12_STATIC_SAMPLER_DESC& s = samplers[i];
            s.Filter = filters[i / 2];
            s.AddressU = s.AddressV = s.AddressW = i % 2 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            s.MipLODBias = bias;
            s.MaxAnisotropy = 1;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            s.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            s.MaxLOD = 3.402823466e+38f;
            s.ShaderRegister = spec.fixed == 2 ? 1000 + i : i;
            s.RegisterSpace = spec.fixed == 2 ? 0 : 1000;
            s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        int flags = compute || !input ? 0 : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        for (int i = 0; i < 6; i++) if (!stage[i].any() && !spec.open && !(rules && (i == 3 || i == 4))) flags |= deny[i];
        if (rules) flags |= (mesh && !spec.open ? (stage[3].any() ? 0 : 0x200) | (stage[4].any() ? 0 : 0x100) : 0) | (extra & 2 ? 0x400 : 0) | (extra & 4 ? 0x800 : 0);
        if (kuro) flags |= 0x300;
        flags |= (int)spec.extra & 0xFFF;
        if (spec.extra & 0x8000000) flags &= ~0x300;
        if (spec.extra & 0x10000000) flags &= ~0x200;

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1.NumParameters = (UINT)params.size();
        d.Desc_1_1.pParameters = params.data();
        bool fixed = t2 && spec.fixed != 1;
        d.Desc_1_1.NumStaticSamplers = fixed ? 6 : 0;
        d.Desc_1_1.pStaticSamplers = fixed ? samplers : nullptr;
        d.Desc_1_1.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)flags;
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges0;
        std::vector<D3D12_ROOT_PARAMETER> params0;
        if (spec.data == 2) {  // the same, without the flags that version 1.1 added
            ranges0.reserve(ranges.size());
            for (const D3D12_ROOT_PARAMETER1& p : params) {
                D3D12_ROOT_PARAMETER q = {};
                q.ParameterType = p.ParameterType;
                q.ShaderVisibility = p.ShaderVisibility;
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) q.Constants = p.Constants;
                else if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) q.Descriptor = {p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace};
                else {
                    const D3D12_DESCRIPTOR_RANGE1& g = *p.DescriptorTable.pDescriptorRanges;
                    ranges0.push_back({g.RangeType, g.NumDescriptors, g.BaseShaderRegister, g.RegisterSpace, g.OffsetInDescriptorsFromTableStart});
                    q.DescriptorTable.NumDescriptorRanges = 1;
                    q.DescriptorTable.pDescriptorRanges = &ranges0.back();
                }
                params0.push_back(q);
            }
            d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            d.Desc_1_0 = {(UINT)params0.size(), params0.data(), fixed ? 6u : 0u, fixed ? samplers : nullptr, (D3D12_ROOT_SIGNATURE_FLAGS)flags};
        }
        Com<ID3DBlob> blob, error;
        Root& r = roots[key];
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(1, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }

    // For `find`: the same device with other settings.
    void share(Gpu& g) { g.dev->AddRef(); *dev.out() = g.dev; serialize = g.serialize; tier = g.tier; nvapi = g.nvapi; rules = g.rules; kuro = g.kuro; mesh = g.mesh; notes = g.notes; haloLine = g.haloLine; }
    uint32_t where() const { return spec.extra & 0x10000 ? 1001 : nvapi.space; }  // NVIDIA's extensions, when all pipelines have them
    bool kuro = false;  // its 4.26 has mesh shaders, so it denies them in every root signature (0x300)
    void follow(unsigned r, bool k = false) { rules = r; kuro = k; nvapi.space = nvidiaTable(r) ? 1001 : 0; }
    void forget() { for (auto& r : roots) if (r.second.made) r.second.made->Release(); roots.clear(); }

    // REDengine 4: the same for every shader of a kind. Each range of registers has a table of its own.
    // Version 1.0: the game only uses 1.1 when told to, and the driver compiles other code for it.
    const Root& redRoot(bool compute) {
        std::lock_guard<std::mutex> guard(m);
        Root& r = roots[{compute}];
        if (r.made) return r;
        struct Slot { D3D12_DESCRIPTOR_RANGE_TYPE type; UINT first, count, space; };
        static const auto T = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, U = D3D12_DESCRIPTOR_RANGE_TYPE_UAV, B = D3D12_DESCRIPTOR_RANGE_TYPE_CBV, S = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        static const UINT ALL = UINT_MAX;
        static const std::vector<Slot> graphics = {
            {B, 0, 4, 0}, {B, 4, 1, 0}, {B, 5, 2, 0}, {B, 7, 1, 0}, {B, 8, 6, 0}, {T, 0, 8, 0}, {T, 8, 24, 0}, {T, 32, 22, 0}, {T, 54, 39, 0}, {T, 93, 34, 0},
            {U, 0, 19, 0}, {S, 0, 8, 0}, {S, 8, 8, 0}, {T, 0, ALL, 1}, {T, 0, ALL, 2}, {T, 0, ALL, 3}, {T, 0, ALL, 4}, {T, 0, ALL, 5}};
        static const std::vector<Slot> other = {
            {B, 0, 14, 0}, {T, 0, 8, 0}, {T, 8, 24, 0}, {T, 32, 22, 0}, {T, 54, 39, 0}, {U, 0, 19, 0}, {S, 0, 8, 0}, {S, 8, 8, 0},
            {T, 0, ALL, 1}, {T, 0, ALL, 2}, {T, 0, ALL, 3}, {T, 0, ALL, 4}, {T, 0, ALL, 5}, {T, 0, ALL, 100}};
        const std::vector<Slot>& slots = compute ? other : graphics;
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
        std::vector<D3D12_ROOT_PARAMETER> params;
        ranges.reserve(slots.size() * 2);  // the parameters point into it
        for (auto see : {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL}) {
            if (compute && see == D3D12_SHADER_VISIBILITY_PIXEL) break;
            for (const Slot& s : slots) {
                ranges.push_back({s.type, s.count, s.first, s.space, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
                D3D12_ROOT_PARAMETER p = {};
                p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                p.DescriptorTable.NumDescriptorRanges = 1;
                p.DescriptorTable.pDescriptorRanges = &ranges.back();
                p.ShaderVisibility = compute ? D3D12_SHADER_VISIBILITY_ALL : see;
                params.push_back(p);
            }
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = (UINT)params.size();
        d.Desc_1_0.pParameters = params.data();
        d.Desc_1_0.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        Com<ID3DBlob> blob, error;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(1, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }

    // Path of Exile 2 (see poe2_plan.h). Version 1.1.
    const std::vector<Job::Own>* own = nullptr;
    const std::vector<poe2::Form>* poeForms = nullptr;
    std::map<std::string, Root> poeRoots;
    std::string poeBytes(const PlanItem& t, bool compute) {
        const poe2::Form& form = (*poeForms)[t.spare[0]];
        std::vector<D3D12_ROOT_PARAMETER1> params;
        std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> tables;
        tables.reserve(form.groups.size() + 3);  // the parameters point into them
        const int stages[2] = {0, compute ? -1 : (int)SP};
        auto seeOf = [&](int i) { return compute ? D3D12_SHADER_VISIBILITY_ALL : i ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX; };
        for (int i = 0; i < 2; i++) if (stages[i] >= 0) for (uint8_t b : (*own)[t.s[stages[i]]].cbs) {
            D3D12_ROOT_PARAMETER1 q = {};
            q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            q.Descriptor = {b, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
            q.ShaderVisibility = seeOf(i);
            params.push_back(q);
        }
        auto table = [&](std::vector<D3D12_DESCRIPTOR_RANGE1> g, D3D12_SHADER_VISIBILITY see) {
            if (g.empty()) return;
            tables.push_back(std::move(g));
            D3D12_ROOT_PARAMETER1 q = {};
            q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            q.DescriptorTable = {(UINT)tables.back().size(), tables.back().data()};
            q.ShaderVisibility = see;
            params.push_back(q);
        };
        auto range = [](bool uav, UINT reg, UINT count, UINT place) {
            const int checked = 0x10000;  // DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS
            return D3D12_DESCRIPTOR_RANGE1{uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV, count, reg, 0,
                                           (D3D12_DESCRIPTOR_RANGE_FLAGS)(checked | (uav ? D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE : D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE)), place};
        };
        table({{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}}, D3D12_SHADER_VISIBILITY_ALL);
        for (auto& g : form.groups) {
            std::vector<D3D12_DESCRIPTOR_RANGE1> all;
            for (auto& x : g) all.push_back(range(x.uav, x.reg, x.count, x.place));
            table(std::move(all), D3D12_SHADER_VISIBILITY_ALL);
        }
        for (int i = 0; i < 2; i++) if (stages[i] >= 0) {  // what is not in the groups: one after another
            std::set<std::pair<bool, UINT>> left;
            for (uint32_t x : (*own)[t.s[stages[i]]].res) if (!form.has[(x >> 15 & 1 ? 128 : 0) + (x & 127)]) left.insert({x >> 15 & 1, x & 127});
            std::vector<D3D12_DESCRIPTOR_RANGE1> all;
            UINT place = 0;
            for (auto& x : left) {
                if (!all.empty() && (all.back().RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) == x.first && all.back().BaseShaderRegister + all.back().NumDescriptors == x.second) all.back().NumDescriptors++;
                else all.push_back(range(x.first, x.second, 1, place));
                place++;
            }
            table(std::move(all), seeOf(i));
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1.NumParameters = (UINT)params.size();
        d.Desc_1_1.pParameters = params.data();
        d.Desc_1_1.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)(compute ? 0x3e : 0x1d);
        Com<ID3DBlob> blob, error;
        std::string bytes;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
        return bytes;
    }
    const Root& poeRoot(const PlanItem& t, bool compute) {
        const std::string bytes = poeBytes(t, compute);
        std::lock_guard<std::mutex> guard(m);
        Root& r = poeRoots[bytes];
        if (r.made || bytes.empty()) return r;
        r.bytes = bytes;
        dev->CreateRootSignature(0, bytes.data(), bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        return r;
    }

    // Unity (since 6, at least): a root descriptor for each constant buffer, stage by stage, and then the tables of each
    // stage: textures, UAVs, samplers. Version 1.0. Seen in a recording of PEAK.
    // Where Winds Meet: one for all, from a recording. Six constant buffers, a constant and five tables, for every stage.
    const Root& messiahRoot() {
        std::lock_guard<std::mutex> guard(m);
        Root& r = unityRoots[{(unsigned)messiah::RULES}];
        if (r.made) return r;
        D3D12_ROOT_PARAMETER params[12] = {};
        for (UINT i = 0; i < 6; i++) {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].Descriptor = {i, 0};
        }
        params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[6].Constants = {6, 0, 1};
        const D3D12_DESCRIPTOR_RANGE ranges[5] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 32, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
                                                  {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 49152, 0, 1, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
                                                  {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 32768, 0, 2, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}};
        for (int i = 0; i < 5; i++) {
            params[7 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[7 + i].DescriptorTable = {1, &ranges[i]};
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0 = {12, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        Com<ID3DBlob> blob, error;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(1, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }
    // Battlefield V: one of the seven it has, as it makes them, by the stages there are.
    const Root& frostRoot(const std::vector<PlanShader>& shaders, const PlanItem& t, bool compute) {
        const bool system = shaders[t.s[front(t)]].flags & 64, patches = !compute && t.s[SH] != NOTHING, pixel = t.s[SP] != NOTHING;
        const uint8_t buffers = compute ? shaders[t.s[0]].cbs : 0;  // 0: the ordinary compute one
        const int which = compute ? buffers ? frostbite::SYSTEM_COMPUTE + std::min<int>(buffers, 14) - 1 : frostbite::COMPUTE : system ? frostbite::SYSTEM_PAIR : patches ? pixel ? frostbite::ALL : frostbite::NO_PIXEL : pixel ? frostbite::PAIR : frostbite::VERTEX;
        std::lock_guard<std::mutex> guard(m);
        Root& r = unityRoots[{(unsigned)frostbite::OURS, (unsigned)which}];
        if (r.made) return r;
        r.bytes.clear();
        for (const char* p = frostbite::ROOTS[which]; *p; p += 2) { const char two[3] = {p[0], p[1], 0}; r.bytes += (char)strtoul(two, nullptr, 16); }
        dev->CreateRootSignature(0, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        return r;
    }
    // Halo Infinite: one written as text (see halo.h). `haloLine` empty: the first of halo_roots.txt, or of the built-in ones.
    std::string haloLine;
    const Root& haloRoot() {
        std::lock_guard<std::mutex> guard(m);
        if (haloLine.empty()) haloLine = halo::tries(notes)[0];
        Root& r = roots[{(uint32_t)halo::OURS, (uint32_t)std::hash<std::string>()(haloLine), (uint32_t)(bias * 1e6f)}];
        if (r.made || !r.bytes.empty()) return r;
        const halo::Shape h = halo::parse(haloLine);
        r.bytes = "x";  // tried, even if it fails
        if (!h.ok) return r;
        std::vector<D3D12_ROOT_PARAMETER1> p1;
        std::vector<D3D12_ROOT_PARAMETER> p0;
        std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> r1(h.params.size());
        std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> r0(h.params.size());
        for (size_t i = 0; i < h.params.size(); i++) {
            const halo::Param& q = h.params[i];
            D3D12_ROOT_PARAMETER1 a = {};
            D3D12_ROOT_PARAMETER b = {};
            a.ShaderVisibility = b.ShaderVisibility = (D3D12_SHADER_VISIBILITY)q.vis;
            if (q.kind == 0) {
                for (auto& g : q.ranges) {
                    r1[i].push_back({(D3D12_DESCRIPTOR_RANGE_TYPE)g.type, g.count == 0xffffffffu ? UINT_MAX : g.count, g.first, g.space, (D3D12_DESCRIPTOR_RANGE_FLAGS)g.flags, g.offset});
                    r0[i].push_back({(D3D12_DESCRIPTOR_RANGE_TYPE)g.type, g.count == 0xffffffffu ? UINT_MAX : g.count, g.first, g.space, g.offset});
                }
                a.ParameterType = b.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                a.DescriptorTable = {(UINT)r1[i].size(), r1[i].data()};
                b.DescriptorTable = {(UINT)r0[i].size(), r0[i].data()};
            } else if (q.kind == 1) {
                a.ParameterType = b.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                a.Constants = b.Constants = {q.reg, q.space, q.count};
            } else {
                a.ParameterType = b.ParameterType = q.kind == 2 ? D3D12_ROOT_PARAMETER_TYPE_CBV : q.kind == 3 ? D3D12_ROOT_PARAMETER_TYPE_SRV : D3D12_ROOT_PARAMETER_TYPE_UAV;
                a.Descriptor = {q.reg, q.space, (D3D12_ROOT_DESCRIPTOR_FLAGS)q.flags};
                b.Descriptor = {q.reg, q.space};
            }
            p1.push_back(a);
            p0.push_back(b);
        }
        std::vector<D3D12_STATIC_SAMPLER_DESC> fixed;
        for (auto& f : h.fixed) {
            D3D12_STATIC_SAMPLER_DESC x = {};
            x.Filter = (D3D12_FILTER)f.filter;
            x.AddressU = (D3D12_TEXTURE_ADDRESS_MODE)f.u; x.AddressV = (D3D12_TEXTURE_ADDRESS_MODE)f.v; x.AddressW = (D3D12_TEXTURE_ADDRESS_MODE)f.w;
            x.MipLODBias = f.bias; x.MaxAnisotropy = f.aniso; x.ComparisonFunc = (D3D12_COMPARISON_FUNC)f.cmp; x.BorderColor = (D3D12_STATIC_BORDER_COLOR)f.border;
            x.MinLOD = f.minlod; x.MaxLOD = f.maxlod; x.ShaderRegister = f.reg; x.RegisterSpace = f.space; x.ShaderVisibility = (D3D12_SHADER_VISIBILITY)f.vis;
            fixed.push_back(x);
        }
        if (bias != 0) {  // a sampler nobody has: a root signature no game uses, to time the shaders cold
            D3D12_STATIC_SAMPLER_DESC x = {};
            x.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            x.AddressU = x.AddressV = x.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            x.MipLODBias = bias; x.MaxAnisotropy = 1; x.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER; x.MaxLOD = 3.402823466e+38f;
            x.ShaderRegister = 2000; x.RegisterSpace = 77;
            fixed.push_back(x);
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        if (h.version == 10) {
            d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            d.Desc_1_0 = {(UINT)p0.size(), p0.data(), (UINT)fixed.size(), fixed.data(), (D3D12_ROOT_SIGNATURE_FLAGS)h.flags};
        } else {
            d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            d.Desc_1_1 = {(UINT)p1.size(), p1.data(), (UINT)fixed.size(), fixed.data(), (D3D12_ROOT_SIGNATURE_FLAGS)h.flags};
        }
        Com<ID3DBlob> blob, error;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(0, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }
    const Root& stingrayRoot(bool compute) {
        std::lock_guard<std::mutex> guard(m);
        Root& r = unityRoots[{(unsigned)stingray::OURS, (unsigned)compute}];
        if (r.made) return r;
        r.bytes.clear();
        for (const char* p = stingray::ROOTS[compute ? 0 : 1]; *p; p += 2) { const char two[3] = {p[0], p[1], 0}; r.bytes += (char)strtoul(two, nullptr, 16); }
        dev->CreateRootSignature(0, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        return r;
    }
    const Root& unityRoot(const std::vector<PlanShader>& shaders, const PlanItem& t, bool compute) {
        static const int order[5] = {SV, SH, SD, SG, SP};
        static const D3D12_SHADER_VISIBILITY sees[5] = {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN,
                                                        D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_PIXEL};
        struct Part { const PlanShader* s; D3D12_SHADER_VISIBILITY see; };
        std::vector<Part> parts;
        std::vector<unsigned> key = {compute};
        if (compute) parts.push_back({&shaders[t.s[0]], D3D12_SHADER_VISIBILITY_ALL});
        else for (int i = 0; i < 5; i++) if (t.s[order[i]] != NOTHING) parts.push_back({&shaders[t.s[order[i]]], sees[i]});
        for (const Part& p : parts) for (unsigned v : {(unsigned)p.see, (unsigned)p.s->cbs, (unsigned)p.s->srvs, (unsigned)p.s->uavs, (unsigned)p.s->samplers}) key.push_back(v);
        std::lock_guard<std::mutex> guard(m);
        Root& r = unityRoots[key];
        if (r.made) return r;
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
        std::vector<D3D12_ROOT_PARAMETER> params;
        ranges.reserve(parts.size() * 3);  // the parameters point into it
        for (const Part& p : parts) for (UINT b = 0; b < p.s->cbs; b++) {
            D3D12_ROOT_PARAMETER q = {};
            q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            q.Descriptor = {b, 0};
            q.ShaderVisibility = p.see;
            params.push_back(q);
        }
        for (const Part& p : parts) {
            auto table = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT count) {
                if (!count) return;
                ranges.push_back({type, count, 0, 0, type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? 0 : D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
                D3D12_ROOT_PARAMETER q = {};
                q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                q.DescriptorTable = {1, &ranges.back()};
                q.ShaderVisibility = p.see;
                params.push_back(q);
            };
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, p.s->srvs);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, p.s->uavs);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, p.s->samplers);
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = (UINT)params.size();
        d.Desc_1_0.pParameters = params.data();
        d.Desc_1_0.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        Com<ID3DBlob> blob, error;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(1, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }
    std::map<std::vector<unsigned>, Root> unityRoots;

    // RE Engine: for each stage, four constant buffers on their own and two tables, with everything else and with the samplers.
    // All the stages get the same sizes, the first of a few that is above what the shaders use. Compute: always the same.
    // Version 1.0. Seen in a recording of Resident Evil 4.
    const Root& reRoot(const std::vector<PlanShader>& shaders, const PlanItem& t, bool compute) {
        unsigned cbs = 0, srvs = 0, uavs = 0, there = 0;
        bool wide = false;  // Monster Hunter Wilds: 16 UAVs or more
        bool spaced = false;  // Resident Evil 2 (2022): 8 open tables of textures at the end, and no flags of mesh shaders
        const bool mesh = !compute && t.s[SV] == NOTHING;
        for (int i = 0; i < 5; i++) if (t.s[i] != NOTHING) {
            const PlanShader& s = shaders[t.s[i]];
            cbs = std::max<unsigned>(cbs, s.cbs);
            srvs = std::max<unsigned>(srvs, s.srvs);
            if (i == SP) uavs = s.uavs;
            wide |= s.flags & 128;
            spaced |= (s.flags & 16) != 0;
            there |= 1u << i;
        }
        auto up = [](unsigned n, unsigned most) { unsigned p = 2; while (p <= n && p < most) p *= 2; return p; };
        if (compute) { cbs = 10; srvs = 128; uavs = wide ? 64 : 8; there = 0; }
        else { cbs = cbs > 6 ? 10 : 3; srvs = up(srvs, 128); uavs = wide ? std::max(16u, up(uavs, 64)) : up(uavs, 8); if (!(there & 1u << SP)) uavs = 0; }
        std::lock_guard<std::mutex> guard(m);
        Root& r = unityRoots[{spaced ? 301u : 300u, compute, cbs, srvs, uavs, there, mesh}];
        if (r.made) return r;
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
        std::vector<D3D12_ROOT_PARAMETER> params;
        ranges.reserve(32);  // the parameters point into it
        D3D12_ROOT_PARAMETER first = {};
        first.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        first.Constants = {0, 32, 1};
        params.push_back(first);
        auto table = [&](D3D12_SHADER_VISIBILITY see, std::initializer_list<D3D12_DESCRIPTOR_RANGE> list) {
            const size_t at = ranges.size();
            for (auto& x : list) if (x.NumDescriptors) ranges.push_back(x);
            D3D12_ROOT_PARAMETER q = {};
            q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            q.DescriptorTable = {(UINT)(ranges.size() - at), &ranges[at]};
            q.ShaderVisibility = see;
            params.push_back(q);
        };
        auto some = [](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT n, UINT from) { return D3D12_DESCRIPTOR_RANGE{type, n, from, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}; };
        const auto B = D3D12_DESCRIPTOR_RANGE_TYPE_CBV, T = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, U = D3D12_DESCRIPTOR_RANGE_TYPE_UAV, S = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        auto buffers = [&](D3D12_SHADER_VISIBILITY see) {
            for (UINT i = 0; i < 4; i++) {
                D3D12_ROOT_PARAMETER q = {};
                q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                q.Descriptor = {i, 0};
                q.ShaderVisibility = see;
                params.push_back(q);
            }
        };
        UINT flags = 0x700;  // no mesh shaders, and resources straight from the heap
        if (compute) {
            const auto all = D3D12_SHADER_VISIBILITY_ALL;
            table(all, {some(B, cbs, 4)});
            table(all, {some(T, srvs, 0)});
            table(all, {some(U, uavs, 0)});
            table(all, {some(S, spec.samplers, 0)});
            buffers(all);
            flags |= 0x3E;
        } else {
            const struct { int stage; D3D12_SHADER_VISIBILITY see; UINT deny; } meshes[3] = {
                {SP, D3D12_SHADER_VISIBILITY_PIXEL, 0x20}, {SH, D3D12_SHADER_VISIBILITY_MESH, 0x200}, {SD, D3D12_SHADER_VISIBILITY_AMPLIFICATION, 0x100}};
            static const struct { int stage; D3D12_SHADER_VISIBILITY see; UINT deny; } order[5] = {
                {SP, D3D12_SHADER_VISIBILITY_PIXEL, 0x20}, {SV, D3D12_SHADER_VISIBILITY_VERTEX, 2}, {SH, D3D12_SHADER_VISIBILITY_HULL, 4},
                {SD, D3D12_SHADER_VISIBILITY_DOMAIN, 8}, {SG, D3D12_SHADER_VISIBILITY_GEOMETRY, 0x10}};
            auto stage = [&](int which, D3D12_SHADER_VISIBILITY see, UINT deny) {
                if (!(there & 1u << which)) { flags |= deny; return; }
                flags &= ~(mesh ? deny : 0);
                table(see, {some(B, cbs, 4), some(T, srvs, 0), some(U, which == SP ? uavs : 0, 0)});
                table(see, {some(S, spec.samplers, 0)});
                buffers(see);
            };
            if (mesh) { flags |= 0x1E; for (auto& o : meshes) stage(o.stage, o.see, o.deny); }
            else flags |= 1;
            if (!mesh) for (auto& o : order) stage(o.stage, o.see, o.deny);
        }
        if (spaced) {  // as recorded in Resident Evil 2: one unbounded range of SRVs per space, offset 0, seen by all
            for (UINT space = 1; space <= 8; space++) table(D3D12_SHADER_VISIBILITY_ALL, {D3D12_DESCRIPTOR_RANGE{T, UINT_MAX, 0, space, 0}});
            flags &= ~0x700u;
        }
        D3D12_STATIC_SAMPLER_DESC fixed[14] = {};
        static const D3D12_FILTER filters[3] = {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR};
        static const D3D12_TEXTURE_ADDRESS_MODE edges[4] = {D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR};
        for (UINT i = 0; i < 14; i++) {
            D3D12_STATIC_SAMPLER_DESC& s = fixed[i];
            s.Filter = i < 12 ? filters[i / 4] : i == 12 ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT : filters[0];
            s.AddressU = s.AddressV = s.AddressW = i < 12 ? edges[i % 4] : edges[1];
            s.MaxAnisotropy = 1;
            s.ComparisonFunc = i < 12 ? D3D12_COMPARISON_FUNC_NEVER : D3D12_COMPARISON_FUNC_LESS;
            s.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            s.MaxLOD = D3D12_FLOAT32_MAX;
            s.ShaderRegister = i;
            s.RegisterSpace = 32;
        }
        // What `learn` tries: other flags, no fixed samplers and version 1.1, with its usual promises or with those of 1.0.
        flags |= spec.extra & 0xFFF;
        if (spec.extra & 0x8000000) flags &= ~0x300u;
        if (spec.open) flags &= ~0x33Eu;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0 = {(UINT)params.size(), params.data(), spec.fixed ? 0u : 14u, fixed, (D3D12_ROOT_SIGNATURE_FLAGS)flags};
        std::vector<D3D12_DESCRIPTOR_RANGE1> newRanges;
        std::vector<D3D12_ROOT_PARAMETER1> newParams;
        if (spec.data) {
            newRanges.reserve(ranges.size());
            for (auto& p : params) {
                D3D12_ROOT_PARAMETER1 q = {};
                q.ParameterType = p.ParameterType;
                q.ShaderVisibility = p.ShaderVisibility;
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) q.Constants = p.Constants;
                else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) q.Descriptor = {p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace, spec.data == 2 ? D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE : D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
                else {
                    const size_t at = newRanges.size();
                    for (UINT i = 0; i < p.DescriptorTable.NumDescriptorRanges; i++) {
                        const D3D12_DESCRIPTOR_RANGE& x = p.DescriptorTable.pDescriptorRanges[i];
                        const int old = x.RangeType == S ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE : D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
                        newRanges.push_back({x.RangeType, x.NumDescriptors, x.BaseShaderRegister, x.RegisterSpace, (D3D12_DESCRIPTOR_RANGE_FLAGS)(spec.data == 2 ? old : 0), x.OffsetInDescriptorsFromTableStart});
                    }
                    q.DescriptorTable = {p.DescriptorTable.NumDescriptorRanges, &newRanges[at]};
                }
                newParams.push_back(q);
            }
            d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            d.Desc_1_1 = {(UINT)newParams.size(), newParams.data(), spec.fixed ? 0u : 14u, fixed, (D3D12_ROOT_SIGNATURE_FLAGS)flags};
        }
        Com<ID3DBlob> blob, error;
        if (SUCCEEDED(serialize(&d, blob.out(), error.out()))) {
            r.bytes.assign((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
            dev->CreateRootSignature(1, r.bytes.data(), r.bytes.size(), __uuidof(ID3D12RootSignature), (void**)&r.made);
        }
        return r;
    }

    const Root& rootFor(const std::vector<PlanShader>& shaders, const PlanItem& t) {
        Counts c[6];
        bool compute = shaders[t.s[front(t)]].stage == SC;
        if (rules == redengine::RULES) return redRoot(compute);
        if (rules == reengine::RULES) return reRoot(shaders, t, compute);
        if (rules == unityplan::RULES) return unityRoot(shaders, t, compute);
        if (rules == messiah::RULES) return messiahRoot();
        if (rules == frostbite::OURS) return frostRoot(shaders, t, compute);
        if (rules == halo::OURS) return haloRoot();
        if (rules == stingray::OURS) return stingrayRoot(compute);
        if (rules == poe2::RULES) return poeRoot(t, compute);
        if (compute) c[5] = round(shaders[t.s[0]], true);
        else {
            static const int from[5] = {SP, SV, SG, SH, SD};
            for (int i = 0; i < 5; i++) if (t.s[from[i]] != NOTHING) c[i] = round(shaders[t.s[from[i]]], from[i] == SP || ((vertexUavs(rules) || spec.extra & 0x1000) && from[i] == SV) || ((meshUavs(rules) || spec.extra & 0x8000) && rules && (from[i] == SH || from[i] == SD)));
        }
        return root(c, compute, t.s[SV] != NOTHING);
    }
};

// One per thread: its own file handles.
struct Maker {
    const Job& job;
    Gpu& gpu;
    std::vector<std::unique_ptr<Pak>> paks;
    const char* step = "";
    double ms = 0;  // time of the last creation, reading aside
    struct Open { uint32_t pak; uint64_t at; Bytes data; };
    std::vector<Open> near_;  // the last groups of shaders, unpacked
    size_t turn = 0;
    int way = 0;         // how mesh pipelines are described: 0 as Unreal; the others are tried by `why`
    fs::path keepIn;     // if set, the shaders and the root signature of every pipeline are saved there
    std::string keepAs;
    static const int WAYS = 9;

    Maker(const Job& j, Gpu& g) : job(j), gpu(g), paks(j.paks.size()) {}

    std::map<uint16_t, std::unique_ptr<poe2::Piece>> pieces;
    bool fetch(const PlanShader& s, Bytes& b, Body& d) {
        if (job.rules == poe2::RULES) {
            auto& p = pieces[s.pak];
            if (!p) p.reset(new poe2::Piece(job.paks[s.pak]));
            const bool ok = p->get(s.at, s.size, b);
            if (pieces.size() > 400 / MAX_THREADS) pieces.clear();  // a process can have 512 files open
            if (!ok) return false;
            d = Body();
            d.code = b.data();
            d.size = d.whole = (uint32_t)b.size();
            return true;
        }
        if (s.length)
            for (Open& g : near_) if (g.pak == s.pak && g.at == s.at) return piece(s, g.data, b, d);
        auto& p = paks[s.pak];
        if (!p) {
            p.reset(new Pak);
            p->key = job.key.set ? &job.key : nullptr;
            p->f.open(job.paks[s.pak], std::ios::binary);
            std::error_code ec;
            p->length = fs::file_size(job.paks[s.pak], ec);
            if (ec) p->length = 0;
        }
        b = s.lock ? p->readLocked(s.at, s.size, s.lock % 16) : p->read(s.at, s.size);
        if (job.rules == redengine::RULES || job.rules == reengine::RULES || job.rules == unityplan::RULES || job.rules == frostbite::OURS || job.rules == stingray::OURS || job.rules == halo::OURS) {  // the shader as it is
            if (b.size() < 32) return false;
            d = Body();
            d.code = b.data();
            d.size = d.whole = (uint32_t)b.size();
            return true;
        }
        if (job.rules == messiah::RULES) {
            Bytes plain(s.plain);
            if (!blob::lz4(b.data(), b.size(), plain.data(), plain.size()) || plain.size() < 32) return false;
            b.swap(plain);
            d = Body();
            d.code = b.data();
            d.size = d.whole = (uint32_t)b.size();
            return true;
        }
        if (!unpack(s.size, s.plain, b)) return false;
        if (s.length) {
            if (near_.size() < 24) { near_.emplace_back(); turn = near_.size() - 1; }
            else turn = (turn + 1) % near_.size();
            near_[turn] = {s.pak, s.at, std::move(b)};
            return piece(s, near_[turn].data, b, d);
        }
        d = body(b);
        return d.code != nullptr;
    }
    static bool piece(const PlanShader& s, const Bytes& group, Bytes& b, Body& d) {
        if (s.skip > group.size() || s.length > group.size() - s.skip) return false;
        b.assign(group.begin() + s.skip, group.begin() + s.skip + s.length);
        d = body(b);
        return d.code != nullptr;
    }

    HRESULT make(const PlanItem& t, bool asList = false) {
        Bytes bytes[5];
        Body d[5];
        step = "read";
        try {
            for (int i = 0; i < 5; i++)
                if (t.s[i] != NOTHING && !fetch(job.shaders[t.s[i]], bytes[i], d[i])) return E_FAIL;
        } catch (std::exception&) { return E_FAIL; }
        auto code = [&](int i) {
            uint32_t n = gpu.spec.code == 2 ? d[i].whole : d[i].size;
            if (gpu.spec.code == 1) n = std::min(n, dxbc::u32(d[i].code + 24));
            return D3D12_SHADER_BYTECODE{d[i].code, n};
        };
        bool compute = job.shaders[t.s[front(t)]].stage == SC;
        step = "root signature";
        ID3D12RootSignature* root = gpu.rootFor(job.shaders, t).made;
        if (!root) return E_FAIL;
        if (!keepIn.empty()) {
            auto save = [&](const std::string& n, const void* p, size_t size) { if (FILE* f = _wfopen((keepIn / (keepAs + n)).c_str(), L"wb")) { fwrite(p, 1, size, f); fclose(f); } };
            const std::string& rs = gpu.rootFor(job.shaders, t).bytes;
            save(".root", rs.data(), rs.size());
            for (int i = 0; i < 5; i++) if (d[i].code) save("_" + std::to_string(i) + ".shader", bytes[i].data(), bytes[i].size());
        }
        uint32_t nv = 0;  // a shader with NVIDIA extensions has to be created through NVIDIA's own call
        bool apart = false;  // the extensions are in the space of their own
        for (uint32_t s : t.s) if (s != NOTHING && job.shaders[s].nv) { nv = job.shaders[s].nv; apart = job.shaders[s].flags & 32; }
        if (apart && gpu.spec.extra & 0x20000) nv = 0;  // the whole device was told already
        const bool newer = gpu.rules && gpu.rules != unityplan::RULES && gpu.rules != messiah::RULES && gpu.rules != frostbite::OURS && gpu.rules != stingray::OURS && gpu.rules != halo::OURS && gpu.rules != poe2::RULES && (gpu.rules != reengine::RULES || (!compute && t.s[SV] == NOTHING));  // mesh shaders in the places of hull and domain
        const bool meshes = newer && !compute && d[SH].code;
        struct Local {  // the extensions, only while this pipeline is created
            Gpu& g; bool on = false;
            bool set(uint32_t uav, uint32_t where) { return on = g.nvapi.local(g.dev, uav, where); }
            ~Local() { if (on) g.nvapi.local(g.dev, ~0u, 0); }
        } local{gpu};
        step = "NVAPI";
        if (nv && meshes) {
            if (!local.set(nv - 1, apart ? 1001 : gpu.nvapi.space)) return E_NOTIMPL;
            nv = 0;
        }
        const bool slots = !meshes && (compute || !(gpu.spec.extra & 0x20000000));
        if (!nv && slots && gpu.spec.extra & 0x2000000) { nv = 1; apart = gpu.where() == 1001; }
        if (!nv && slots && gpu.spec.extra & 0x4000000 && !local.set(0, gpu.where())) return E_NOTIMPL;
        if (!nv && slots && gpu.spec.extra & 0x80000000) gpu.nvapi.local(gpu.dev, ~0u, 0);
        if (nv && !gpu.nvapi.ready()) return E_NOTIMPL;
        step = "create";
        struct Timer {  // the descriptions built below take microseconds
            double& out;
            LARGE_INTEGER t0;
            explicit Timer(double& o) : out(o) { QueryPerformanceCounter(&t0); }
            ~Timer() { LARGE_INTEGER t1, hz; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&hz); out = (t1.QuadPart - t0.QuadPart) * 1000.0 / hz.QuadPart; }
        } timer(ms);
        Com<ID3D12PipelineState> pso;
        HRESULT hr;
        if (compute && gpu.rules == frostbite::OURS && job.shaders[t.s[0]].flags & 128 && !local.set(7, 0)) return E_NOTIMPL;
        if (compute) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC p = {};
            p.pRootSignature = root;
            p.CS = code(0);
            if (nv) hr = gpu.nvapi.compute(gpu.dev, &p, nv - 1, apart, pso.out());
            else if (gpu.spec.extra & 0x40000000) {  // as Unreal does
                struct alignas(8) Node { uint32_t type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK; UINT v = 0; };
                struct alignas(8) RootPart { uint32_t type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* v; };
                struct alignas(8) Code { uint32_t type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS; D3D12_SHADER_BYTECODE v; };
                struct alignas(8) Cached { uint32_t type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO; D3D12_CACHED_PIPELINE_STATE v = {}; };
                struct { Node node; RootPart root; Code cs; Cached cached; } parts;
                parts.root.v = p.pRootSignature;
                parts.cs.v = p.CS;
                D3D12_PIPELINE_STATE_STREAM_DESC all = {sizeof parts, &parts};
                Com<ID3D12Device2> dev2;
                hr = gpu.dev->QueryInterface(__uuidof(ID3D12Device2), (void**)dev2.out());
                if (SUCCEEDED(hr)) hr = dev2->CreatePipelineState(&all, __uuidof(ID3D12PipelineState), (void**)pso.out());
            }
            else hr = gpu.dev->CreateComputePipelineState(&p, __uuidof(ID3D12PipelineState), (void**)pso.out());
        } else {
            // Any state the runtime accepts will do: the driver's cache does not depend on it.
            D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
            p.pRootSignature = root;
            if (d[SV].code) p.VS = code(SV);
            bool mesh = newer && d[SH].code;
            if (d[SH].code && !mesh) p.HS = code(SH);
            if (d[SD].code && !mesh) p.DS = code(SD);
            if (d[SP].code) p.PS = code(SP);
            if (d[SG].code) p.GS = code(SG);
            for (auto& r : p.BlendState.RenderTarget) {
                r.SrcBlend = r.SrcBlendAlpha = D3D12_BLEND_ONE;
                r.DestBlend = r.DestBlendAlpha = D3D12_BLEND_ZERO;
                r.BlendOp = r.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                r.LogicOp = D3D12_LOGIC_OP_NOOP;
                r.RenderTargetWriteMask = 15;
            }
            p.SampleMask = 0xffffffffu;
            p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            p.RasterizerState.DepthClipEnable = TRUE;
            p.DepthStencilState.DepthEnable = TRUE;
            p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            p.DepthStencilState.FrontFace = p.DepthStencilState.BackFace =
                {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
            p.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            p.SampleDesc.Count = 1;
            p.PrimitiveTopologyType = d[SH].code ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            if (d[SG].code) {  // what the geometry shader takes in: 1 point, 2 or 6 lines, else triangles
                uint32_t n = 0;
                const uint8_t* v = dxbc::chunk(d[SG].code, d[SG].size, "PSV0", &n);
                uint32_t in = v && n >= 8 ? dxbc::u32(v + 4) : 3;
                if (!v) in = dxbc::takenIn(d[SG].code, d[SG].size);
                if (in == 1) p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
                if (in == 2 || in == 6) p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            }
            std::vector<dxbc::Element> in;
            if (d[SV].code) in = dxbc::inputs(d[SV].code, d[SV].size);
            std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
            for (const dxbc::Element& e : in) {
                if (e.sysValue) continue;
                DXGI_FORMAT f = e.compType == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e.compType == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                                                                  : DXGI_FORMAT_R32G32B32A32_FLOAT;
                layout.push_back({e.name.c_str(), e.index, f, 0, (UINT)layout.size() * 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
            }
            p.InputLayout = {layout.data(), (UINT)layout.size()};
            if (d[SP].code) targets(d[SP], p);
            if (mesh) hr = nv ? E_NOTIMPL : meshPipeline(p, code(SH), d[SD].code ? code(SD) : D3D12_SHADER_BYTECODE{}, pso.out());
            else if (asList) hr = meshPipeline(p, {}, {}, pso.out());
            else if (nv) hr = gpu.nvapi.graphics(gpu.dev, &p, nv - 1, apart, pso.out());
            else hr = gpu.dev->CreateGraphicsPipelineState(&p, __uuidof(ID3D12PipelineState), (void**)pso.out());
        }
        return hr;
    }

    // Mesh shaders need the newer way to describe a pipeline: a list of parts, each with its type before it.
    HRESULT meshPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& g, D3D12_SHADER_BYTECODE ms, D3D12_SHADER_BYTECODE as, ID3D12PipelineState** out) {
        Com<ID3D12Device2> dev2;
        HRESULT hr = gpu.dev->QueryInterface(__uuidof(ID3D12Device2), (void**)dev2.out());
        if (FAILED(hr)) return hr;
        alignas(8) uint8_t list[2048];
        size_t n = 0;
        auto part = [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const void* v, size_t size, size_t align) {
            n = (n + 7) & ~(size_t)7;
            memcpy(list + n, &type, sizeof type);
            n = (n + sizeof type + align - 1) & ~(align - 1);
            memcpy(list + n, v, size);
            n += size;
        };
        #define PART(type, v) part(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##type, &v, sizeof v, alignof(decltype(v)))
        D3D12_RT_FORMAT_ARRAY formats = {};
        formats.NumRenderTargets = g.NumRenderTargets;
        memcpy(formats.RTFormats, g.RTVFormats, sizeof formats.RTFormats);
        auto root = g.pRootSignature;
        auto ps = g.PS;
        auto blend = g.BlendState;
        auto mask = g.SampleMask;
        auto raster = g.RasterizerState;
        auto depth = g.DepthStencilState;
        auto topology = g.PrimitiveTopologyType;
        auto dsv = g.DSVFormat;
        auto sample = g.SampleDesc;
        if (way == 2) dsv = DXGI_FORMAT_UNKNOWN, depth = {};
        if (way == 5) { UINT node = 0; PART(NODE_MASK, node); }
        if (way == 7) ps = {};
        PART(ROOT_SIGNATURE, root);
        if (as.pShaderBytecode) PART(AS, as);
        if (ms.pShaderBytecode) PART(MS, ms);
        else {  // only in `why`
            auto vs = g.VS, gs = g.GS;
            auto layout = g.InputLayout;
            PART(VS, vs);
            if (gs.pShaderBytecode) PART(GS, gs);
            PART(INPUT_LAYOUT, layout);
        }
        if (ps.pShaderBytecode) PART(PS, ps);
        if (way != 3) {  // 3: only the shaders
            PART(BLEND, blend);
            PART(SAMPLE_MASK, mask);
            PART(RASTERIZER, raster);
            if (way == 4 || way == 5) {
                D3D12_DEPTH_STENCIL_DESC1 one = {depth.DepthEnable, depth.DepthWriteMask, depth.DepthFunc, depth.StencilEnable, depth.StencilReadMask,
                                                 depth.StencilWriteMask, depth.FrontFace, depth.BackFace, FALSE};
                PART(DEPTH_STENCIL1, one);
            } else PART(DEPTH_STENCIL, depth);
            // A mesh shader says itself what it draws; with this part the runtime rejects it.
            if (way == 1 || !ms.pShaderBytecode) PART(PRIMITIVE_TOPOLOGY, topology);
            PART(RENDER_TARGET_FORMATS, formats);
            PART(DEPTH_STENCIL_FORMAT, dsv);
            PART(SAMPLE_DESC, sample);
        }
        if (way == 5) { D3D12_CACHED_PIPELINE_STATE none = {}; PART(CACHED_PSO, none); }
        #undef PART
        D3D12_PIPELINE_STATE_STREAM_DESC all = {(n + 7) & ~(size_t)7, list};
        return dev2->CreatePipelineState(&all, __uuidof(ID3D12PipelineState), (void**)out);
    }

    // Render target formats that match what the pixel shader writes.
    static void targets(const Body& ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC& p) {
        uint32_t len = 0, stride = 32, lead = 4;
        const uint8_t* c = dxbc::chunk(ps.code, ps.size, "OSG1", &len);
        if (!c) { c = dxbc::chunk(ps.code, ps.size, "OSGN", &len); stride = 24; lead = 0; }
        if (!c || len < 8) return;
        uint32_t n = dxbc::u32(c);
        if (n > 64 || 8ull + (uint64_t)n * stride > len) return;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* e = c + 8 + i * stride + lead;
            uint32_t at = dxbc::u32(e), index = dxbc::u32(e + 4), type = dxbc::u32(e + 12);
            if (at >= len || index >= 8) continue;
            if (lower(std::string((const char*)c + at, strnlen((const char*)c + at, len - at))) != "sv_target") continue;
            p.RTVFormats[index] = type == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : type == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                                                        : DXGI_FORMAT_R16G16B16A16_FLOAT;
            p.NumRenderTargets = std::max<UINT>(p.NumRenderTargets, index + 1);
        }
    }
};

inline std::wstring folderOf(const wchar_t* path) {
    std::wstring s(path);
    return s.substr(0, s.find_last_of(L'\\') + 1);
}

// Numbers in a text file, one per line.
inline std::vector<uint32_t> numbers(const std::wstring& file, size_t below) {
    std::vector<uint32_t> out;
    std::vector<uint8_t> text;
    if (!worker::readFile(file.c_str(), text)) return out;
    text.push_back(0);
    for (char* p = (char*)text.data(); *p;) { char* e; unsigned long v = strtoul(p, &e, 10); if (e == p) break; if (v < below) out.push_back((uint32_t)v); p = e; }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Spec::first 8: a few graphics pipelines before anything else.
inline void graphicsFirst(const Job& job, Gpu& gpu) {
    if (!(gpu.spec.first & 8)) return;
    Maker m(job, gpu);
    for (uint32_t i = 0, tries = 0; i < job.items.size() && gpu.preluded < 8 && tries < 50; i++) {
        const PlanItem& t = job.items[i];
        if (job.shaders[t.s[front(t)]].stage == SC) continue;
        tries++;
        gpu.preluded += SUCCEEDED(m.make(t));
    }
}

// Compiles the plan from item `first` on. `again`: only the items in failed.txt, which an earlier run leaves.
inline int run(const wchar_t* path, unsigned first, const Spec& spec, bool again = false) {
    Job job;
    if (!job.open(path)) return 2;
    Gpu gpu;
    gpu.spec = spec;
    gpu.follow(job.rules, job.kuro);
    gpu.own = &job.own;
    gpu.poeForms = &job.forms;
    gpu.game = job.game();
    gpu.notes = folderOf(path);
    if (int e = gpu.open()) return e;
    std::wstring folder = folderOf(path);

    HANDLE file = CreateFileW((folder + L"flight.bin").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    HANDLE map = file == INVALID_HANDLE_VALUE ? nullptr : CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(Flight), nullptr);
    Flight* flight = map ? (Flight*)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(Flight)) : nullptr;
    if (!flight) return 6;

    std::set<unsigned> skip;  // items that stopped an earlier run
    std::vector<uint8_t> text;
    if (worker::readFile((folder + L"crashed.txt").c_str(), text)) {
        text.push_back(0);
        for (char* p = (char*)text.data(); *p;) { char* e; unsigned long v = strtoul(p, &e, 10); if (e == p) break; skip.insert((unsigned)v); p = e; }
    }

    std::vector<uint32_t> order, chosen = again ? numbers(folder + L"mesh.txt", Maker::WAYS) : std::vector<uint32_t>();
    int way = chosen.empty() ? 0 : (int)chosen[0];
    if (way == 6) gpu.spec.open = 1;
    if (way == 8) gpu.spec.code = 1;
    if (again) order = numbers(folder + L"failed.txt", job.items.size());
    else for (uint32_t i = 0; i < job.items.size(); i++) order.push_back(i);
    first = (unsigned)(std::lower_bound(order.begin(), order.end(), first) - order.begin());
    FILE* failed = again ? nullptr : _wfopen((folder + L"failed.txt").c_str(), first ? L"ab" : L"wb");
    FILE* samples = again ? nullptr : _wfopen((folder + L"samples.txt").c_str(), first ? L"ab" : L"wb");

    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    int n = (int)std::thread::hardware_concurrency() - 2;
    n = std::max(1, std::min(n, MAX_THREADS));
    graphicsFirst(job, gpu);
    std::atomic<unsigned> finished{first}, errors{0}, longOnes{0};
    Lanes lanes(first, (unsigned)order.size(), (unsigned)n);
    InterlockedExchange(&flight->low, first < order.size() ? (LONG)order[first] : 0);
    FILE* slow = again ? nullptr : _wfopen((folder + L"slow.txt").c_str(), first ? L"ab" : L"wb");  // to study: the ones that take long
    const unsigned long long begun = GetTickCount64();
    std::atomic<bool> lost{false};
    std::mutex logLock;
    std::map<std::tuple<std::string, std::string, long>, unsigned> reasons, logged;  // stages, step, code
    std::atomic<unsigned> rescued{0};
    // RE Engine: the driver turns down a few of the pipelines in the game's lists, and the game gets the same answer for them
    // (0x80070057 when creating; 28 in the recording of Requiem, a game that never uses its amplification shaders). While they
    // are few, they are not errors.
    // The same for the pairs that are only an attempt, at the end of the plan (loose.txt says where they begin).
    std::atomic<unsigned> expected{0};
    const std::vector<uint32_t> looseAt = numbers(folder + L"loose.txt", job.items.size() + 1);
    const uint32_t firstLoose = looseAt.empty() || job.rules >= 6 ? NOTHING : looseAt[0];
    std::atomic<unsigned> looseMade{0}, looseTurned{0};
    std::vector<std::atomic<char>> built(job.shaders.size());
    auto shape = [&](const PlanItem& x) {
        if (job.shaders[x.s[front(x)]].stage == SC) return std::string("compute");
        std::string n;
        static const char* names[5] = {"vertex", "hull", "domain", "pixel", "geometry"};
        for (int k = 0; k < 5; k++) if (x.s[k] != NOTHING) n += (n.empty() ? "" : "+") + std::string(job.rules && k == SH ? "mesh" : job.rules && k == SD ? "amplification" : names[k]);
        return n;
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < n; t++)
        threads.emplace_back([&, t] {
            Maker maker(job, gpu);
            maker.way = way;
            for (unsigned at; !lost && (at = lanes.take((unsigned)t, GetTickCount64())) != Lanes::NONE; finished++) {
                unsigned i = order[at], low = lanes.low();
                if (low < order.size()) InterlockedExchange(&flight->low, (LONG)order[low]);
                if (skip.count(i)) continue;
                InterlockedExchange(&flight->item[t], (LONG)i + 1);
                PlanItem x = job.items[i];
                HRESULT hr = maker.make(x);
                if (maker.ms >= Lanes::SLOW_MS && longOnes++ < 5000) {
                    const PlanShader& s = job.shaders[x.s[x.s[SP] != NOTHING ? (int)SP : front(x)]];
                    std::lock_guard<std::mutex> guard(logLock);
                    if (slow) { fprintf(slow, "%llu s: pipeline %u, stage %u, %u bytes, %.0f ms\n", (unsigned long long)(GetTickCount64() - begun) / 1000, i, s.stage, s.length ? s.length : s.plain, maker.ms); fflush(slow); }
                }
                if (job.rules != poe2::RULES) for (uint32_t other : job.items[i].spare) {
                    if (hr != E_INVALIDARG || other == NOTHING) break;
                    x.s[front(x)] = other;
                    if (SUCCEEDED(hr = maker.make(x))) rescued++;
                }
                if (SUCCEEDED(hr)) for (uint32_t s : x.s) if (s != NOTHING) built[s] = 1;
                if (i >= firstLoose && SUCCEEDED(hr)) looseMade++;
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) { lost = true; return; }
                InterlockedExchange(&flight->item[t], 0);
                if (i >= firstLoose && hr == E_INVALIDARG) { looseTurned++; continue; }
                if (FAILED(hr)) {
                    errors++;
                    if (job.rules == reengine::RULES && hr == E_INVALIDARG && !strcmp(maker.step, "create")) expected++;
                    std::lock_guard<std::mutex> guard(logLock);
                    auto why = std::make_tuple(shape(x), std::string(maker.step), (long)hr);
                    reasons[why]++;
                    if (failed) { fprintf(failed, "%u\n", i); fflush(failed); }
                    if (samples && logged[why] < 6) { fprintf(samples, "%u\n", i); fflush(samples); }
                    if (logged[why]++ < 200)
                        if (FILE* f = _wfopen((folder + L"skipped.txt").c_str(), L"ab")) {
                            fprintf(f, "pipeline %u (shaders %d %d %d %d %d): %s failed, code 0x%08lX\n", i, (int)x.s[0], (int)x.s[1],
                                    (int)x.s[2], (int)x.s[3], (int)x.s[4], maker.step, (unsigned long)hr);
                            fclose(f);
                        }
                }
            }
        });
    std::atomic<bool> stop{false};
    std::thread talk([&] { while (!stop) { worker::say("AT %u %u\n", (unsigned)finished, (unsigned)(errors - expected)); Sleep(150); } });
    for (auto& t : threads) t.join();
    stop = true;
    talk.join();
    if (failed) fclose(failed);
    if (samples) fclose(samples);
    if (slow) { fprintf(slow, "%u took more than %u ms; %u were put aside\n", (unsigned)longOnes, (unsigned)Lanes::SLOW_MS, lanes.moved); fclose(slow); }
    if (lost) return 7;
    if (FILE* f = _wfopen((folder + (again ? L"result_again.txt" : L"result.txt")).c_str(), L"wb")) {
        fprintf(f, "Pipelines %u to %u: %u rejected, %u saved by trying another vertex shader\n%s\nRejected, by reason:\n",
                first, (unsigned)order.size(), (unsigned)errors, (unsigned)rescued,
                looseMade + looseTurned ? ("Second chance: " + std::to_string(looseMade) + " created, " + std::to_string(looseTurned) + " turned down (not errors)\n").c_str() : "");
        for (auto& r : reasons) fprintf(f, "  %-24s %-15s 0x%08lX  %u\n", std::get<0>(r.first).c_str(), std::get<1>(r.first).c_str(),
                                        (unsigned long)std::get<2>(r.first), r.second);
        std::vector<char> planned(job.shaders.size());
        for (unsigned i = first; i < order.size(); i++)
            for (uint32_t s : job.items[order[i]].s) if (s != NOTHING) planned[s] = 1;
        unsigned want[6] = {}, miss[6] = {};
        for (size_t i = 0; i < planned.size(); i++)
            if (planned[i] && job.shaders[i].stage < 6) { want[job.shaders[i].stage]++; if (!built[i]) miss[job.shaders[i].stage]++; }
        if (expected) fprintf(f, "\nOf them, %u turned down when created, as the game's own are (RE Engine): %s\n", (unsigned)expected,
                              expected <= (order.size() - first) / 20 + 1 ? "not counted as errors" : "too many, counted as errors");
        static const char* names[6] = {"vertex", "hull", "domain", "pixel", "geometry", "compute"};
        fprintf(f, "\nShaders that no pipeline could include:\n");
        for (int i = 0; i < 6; i++) if (want[i]) fprintf(f, "  %-9s %u of %u\n", job.rules && i == SH ? "mesh" : job.rules && i == SD ? "amplif." : names[i], miss[i], want[i]);
        worker::closeSafely(f);
    }
    unsigned counted = errors;
    if (expected && expected <= (order.size() - first) / 20 + 1) counted -= expected;
    worker::say("DONE %u %u\n", (unsigned)order.size(), counted);
    return 0;
}

// Tries a few of the rejected pipelines again (samples.txt) with the process set up in another way, and, with `explain`,
// asks Microsoft's debug layer why. Adds to why.txt. Says "WHY created tried".
inline int why(const wchar_t* path, const Spec& spec, bool explain) {
    Job job;
    if (!job.open(path)) return 2;
    std::wstring folder = folderOf(path);
    FILE* f = _wfopen((folder + L"why.txt").c_str(), L"ab");
    if (!f) return 6;
    bool layer = false;
    if (explain) {
        HMODULE dll = LoadLibraryW(L"d3d12.dll");
        auto get = dll ? (PFN_D3D12_GET_DEBUG_INTERFACE)(void*)GetProcAddress(dll, "D3D12GetDebugInterface") : nullptr;
        Com<ID3D12Debug> debug;
        if (get && SUCCEEDED(get(__uuidof(ID3D12Debug), (void**)debug.out()))) { debug->EnableDebugLayer(); layer = true; }
    }
    Gpu gpu;
    gpu.spec = spec;
    gpu.follow(job.rules, job.kuro);
    gpu.own = &job.own;
    gpu.poeForms = &job.forms;
    gpu.game = job.game();
    gpu.notes = folderOf(path);
    if (int e = gpu.open()) { fprintf(f, "%s: DirectX 12 did not start (%d)\n", spec.words().c_str(), e); fclose(f); return e; }
    wchar_t core[MAX_PATH] = L"?";
    if (HMODULE d = GetModuleHandleW(L"D3D12Core.dll")) GetModuleFileNameW(d, core, MAX_PATH);
    D3D12_FEATURE_DATA_SHADER_MODEL model = {(D3D_SHADER_MODEL)0x69};
    while (model.HighestShaderModel > 0x51 && FAILED(gpu.dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof model)))
        model.HighestShaderModel = (D3D_SHADER_MODEL)(model.HighestShaderModel > 0x60 ? model.HighestShaderModel - 1 : 0x51);
    fprintf(f, "PROCESS: %s\n  runtime %ls, shader model %x, mesh shaders %d%s\n", spec.words().c_str(), core, (unsigned)model.HighestShaderModel,
            gpu.mesh, !explain ? "" : layer ? ", with the debug layer" : ", the debug layer is not there");
    Com<ID3D12InfoQueue> queue;
    if (layer) gpu.dev->QueryInterface(__uuidof(ID3D12InfoQueue), (void**)queue.out());
    Maker maker(job, gpu);
    fs::path keep = fs::path(folder) / "why";
    if (explain) { std::error_code ec; fs::create_directory(keep, ec); }
    unsigned made = 0, tried = 0, meshes = 0, byWay[Maker::WAYS] = {};
    // With `explain` and few rejected, all of them
    const std::vector<uint32_t> failed = explain ? numbers(folder + L"failed.txt", job.items.size()) : std::vector<uint32_t>();
    const bool all = !failed.empty() && failed.size() <= 400;
    for (uint32_t i : all ? failed : numbers(folder + L"samples.txt", job.items.size())) {
        if (!all && tried >= 60) break;
        if (queue.p) queue->ClearStoredMessages();
        if (explain) { maker.keepIn = keep; maker.keepAs = std::to_string(i); }
        HRESULT hr = maker.make(job.items[i]);
        maker.keepIn.clear();
        tried++;
        if (explain && FAILED(hr) && job.rules && front(job.items[i]) == SH) {  // other ways to describe it
            meshes++;
            for (maker.way = 1; maker.way < Maker::WAYS; maker.way++) {
                if (maker.way == 6) gpu.spec.open = 1;   // every stage may use the root signature
                if (maker.way == 8) gpu.spec.code = 1;   // the shader without what follows it
                byWay[maker.way] += SUCCEEDED(maker.make(job.items[i]));
                gpu.spec = spec;
            }
            maker.way = 0;
        }
        made += SUCCEEDED(hr);
        const PlanItem& x = job.items[i];
        fprintf(f, "  pipeline %u (shaders %d %d %d %d %d): %s 0x%08lX\n", i, (int)x.s[0], (int)x.s[1], (int)x.s[2], (int)x.s[3], (int)x.s[4],
                SUCCEEDED(hr) ? "created" : maker.step, (unsigned long)hr);
        for (UINT64 k = 0, n = queue.p ? std::min<UINT64>(queue->GetNumStoredMessages(), 8) : 0; k < n; k++) {
            SIZE_T size = 0;
            if (FAILED(queue->GetMessage(k, nullptr, &size)) || !size || size > 1u << 20) continue;
            std::vector<uint64_t> b(size / 8 + 1);
            auto* m = (D3D12_MESSAGE*)b.data();
            if (SUCCEEDED(queue->GetMessage(k, m, &size)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) fprintf(f, "    %d: %.700s\n", (int)m->ID, m->pDescription);
        }
    }
    fprintf(f, "  %u of %u created\n", made, tried);
    if (meshes) {
        int best = 0;
        fprintf(f, "  mesh pipelines described in other ways, created of %u:", meshes);
        for (int k = 1; k < Maker::WAYS; k++) { fprintf(f, " %d:%u", k, byWay[k]); if (k != 7 && byWay[k] > byWay[best]) best = k; }
        fputc('\n', f);
        // The same description with an ordinary vertex shader, to know whether the description itself is right.
        unsigned good = 0, all = 0;
        for (const PlanItem& x : job.items) {
            if (all >= 10) break;
            if (job.shaders[x.s[front(x)]].stage != SV) continue;
            all++;
            good += SUCCEEDED(maker.make(x, true));
        }
        fprintf(f, "  vertex pipelines described in the same way: %u of %u\n", good, all);
        if (best && byWay[best] * 2 >= meshes)
            if (FILE* g = _wfopen((folder + L"mesh.txt").c_str(), L"wb")) { fprintf(g, "%d\n", best); fclose(g); worker::say("MESH %u %u\n", (unsigned)best, byWay[best]); }
    }
    fputc('\n', f);
    worker::closeSafely(f);
    worker::say("WHY %u %u\n", made, tried);
    return 0;
}
// Does the game use our cache entries, and how does it create its pipelines? For games where the recorder cannot be
// used. The driver's cache cannot be asked, but it can be timed: a pipeline that is already there is created many
// times faster. It must run when the game has been played and nothing has been compiled by us since the cache was
// cleaned: then whatever is found was put there by the game.
// A few compute shaders (one stage, no other state) are timed with a root signature nobody has, and then with every
// combination, the ones closest to Unreal first. Three fast ones are confirmed with all the others. `spec` says how
// this process works; only the root signature is searched here. Adds to check.txt. Says "VERDICT percent graphics"
// and leaves spec.txt if there is a match, or says "VERDICT 0 0".
inline int haloFind(Job& job, const wchar_t* path, const Spec& process, unsigned seed);
inline int find(const wchar_t* path, const Spec& process, unsigned seed, bool first) {
    Job job;
    if (!job.open(path)) return 2;
    if (job.rules == halo::OURS) return haloFind(job, path, process, seed);
    Gpu gpu;
    gpu.spec = process;
    gpu.follow(job.rules, job.kuro);
    gpu.own = &job.own;
    gpu.poeForms = &job.forms;
    gpu.game = job.game();
    gpu.notes = folderOf(path);
    if (int e = gpu.open()) return e;
    FILE* f = _wfopen((folderOf(path) + L"check.txt").c_str(), first ? L"wb" : L"ab");
    if (!f) return 6;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, MAX_THREADS));
    auto nothing = [&](const char* why) { fprintf(f, "  %s\n", why); worker::closeSafely(f); worker::say("VERDICT %u %u\n", 0u, 0u); return 0; };
    wchar_t core[MAX_PATH] = L"?";
    if (HMODULE d = GetModuleHandleW(L"D3D12Core.dll")) GetModuleFileNameW(d, core, MAX_PATH);
    fprintf(f, "PROCESS: %s\n  runtime %ls, binding tier %d, Aftermath %d %d\n", process.words().c_str(), core, (int)gpu.tier, gpu.aftermath.dumps, gpu.aftermath.device);

    // Times `list` with the root signature of `maker`'s Gpu, several at once.
    auto measure = [&](Gpu& g, const std::vector<uint32_t>& list) {
        std::vector<double> ms(list.size(), -1);
        std::atomic<size_t> next{0};
        std::vector<std::thread> t;
        for (int k = 0; k < threads; k++) t.emplace_back([&] {
            Maker m(job, g);
            for (size_t i; (i = next++) < list.size();) if (SUCCEEDED(m.make(job.items[list[i]]))) ms[i] = m.ms;
        });
        for (auto& x : t) x.join();
        return ms;
    };

    // The shaders to try: compute ones from the game's list that take between 15 and 60 ms.
    std::mt19937 rng(seed);
    std::vector<uint32_t> some, pairs;
    for (uint32_t i = 0; i < job.known; i++) (job.shaders[job.items[i].s[front(job.items[i])]].stage == SC ? some : pairs).push_back(i);
    std::shuffle(some.begin(), some.end(), rng);
    std::shuffle(pairs.begin(), pairs.end(), rng);
    some.resize(std::min<size_t>(some.size(), 400));
    gpu.bias = 0.01f + (rng() % 1000000) * 1e-6f;
    std::vector<double> ms = measure(gpu, some);
    std::vector<uint32_t> probe;
    std::vector<double> cold;
    for (size_t i = 0; i < some.size() && probe.size() < 48; i++) if (ms[i] >= 15 && ms[i] <= 60) { probe.push_back(some[i]); cold.push_back(ms[i]); }
    gpu.bias = 0;
    if (probe.size() < 16) {
        for (size_t i = 0; i < some.size() && probe.size() < 48; i++) if (ms[i] >= 8 && (ms[i] < 15 || ms[i] > 60)) { probe.push_back(some[i]); cold.push_back(ms[i]); }
        if (probe.size() < 16) return nothing("too few compute shaders to try");
    }

    // Every root signature, the closest to Unreal's first.
    std::vector<Spec> all;
    for (unsigned srv : {64, 128, 32, 256}) for (unsigned smp : {16, 32}) for (unsigned uav : {16, 8, 64})
    for (unsigned fixed : {0, 1, 2}) for (unsigned data : {0, 1, 2}) for (unsigned open : {0, 1}) for (unsigned extra : {0, 0x300, 0x100, 0x200, 0x400, 0x800, 0xC00, 0xF00}) {
        Spec s = process;
        s.srv = srv; s.samplers = smp; s.uav = uav; s.fixed = fixed; s.data = data; s.open = open; s.extra = extra;
        if (s.changes() - process.changes() <= 2) all.push_back(s);
    }
    std::stable_sort(all.begin(), all.end(), [](const Spec& a, const Spec& b) { return a.changes() < b.changes(); });

    // Each thread has its own Gpu settings but shares the device, so that thousands can be tried at once.
    std::atomic<size_t> next{0}, best{SIZE_MAX};
    std::atomic<unsigned> refused{0}, single{0};
    std::mutex m;
    std::vector<std::thread> t;
    for (int k = 0; k < threads; k++) t.emplace_back([&, k] {
        Gpu mine;
        mine.share(gpu);
        Maker maker(job, mine);
        std::mt19937 dice(seed + 77 * k);
        for (size_t i; (i = next++) < all.size() && i < best;) {
            if (i % 50 == 0) worker::say("CHECK %u %u\n", (unsigned)i, (unsigned)all.size());
            mine.spec = all[i];
            mine.forget();
            unsigned hits = 0, tries = 0;
            size_t from = dice() % probe.size();
            auto test = [&] {
                size_t p = (from + tries++) % probe.size();
                if (FAILED(maker.make(job.items[probe[p]]))) { refused++; return false; }
                bool hit = maker.ms < cold[p] * 0.2;
                hits += hit;
                return hit;
            };
            test(); test(); test();
            if (hits) single++;
            if (hits < 2) continue;
            while (tries < 16) test();
            if (hits < 10) continue;
            std::lock_guard<std::mutex> g(m);
            fprintf(f, "  %u of %u found: %s\n", hits, tries, all[i].words().c_str());
            fflush(f);
            if (i < best) best = i;
        }
    });
    for (auto& x : t) x.join();
    fprintf(f, "  %u of %u root signatures tried, %u refused, %u with a lone fast one; %u shaders\n",
            (unsigned)std::min(next.load(), all.size()), (unsigned)all.size(), (unsigned)refused, (unsigned)single, (unsigned)probe.size());
    if (best == SIZE_MAX) return nothing("nothing found");

    // Now pipelines with two stages.
    gpu.spec = all[best];
    pairs.resize(std::min<size_t>(pairs.size(), 100));
    Gpu odd;
    odd.share(gpu);
    odd.spec = gpu.spec;
    std::vector<double> fast = measure(gpu, pairs);
    odd.bias = 0.01f + (rng() % 1000000) * 1e-6f;
    std::vector<double> slow = measure(odd, pairs);
    unsigned good = 0, tried = 0;
    for (size_t i = 0; i < pairs.size(); i++) if (slow[i] > 5 && fast[i] >= 0) { tried++; good += fast[i] < slow[i] * 0.25; }
    fprintf(f, "  with pixel shaders: %u of %u found\n", good, tried);
    if (tried >= 10 && good * 5 < tried) return nothing("not a match: only compute shaders, left by earlier checks");
    worker::closeSafely(f);
    FILE* s = _wfopen((folderOf(path) + L"spec.txt").c_str(), L"wb");
    if (!s) return 6;
    fputs(gpu.spec.text().c_str(), s);
    fclose(s);
    worker::say("VERDICT %u %u\n", 100u, tried ? good * 100 / tried : 0u);
    return 0;
}

// When nothing was found: a list of what is in the driver's cache for this program (see DOCUMENTACION.md), to study
// it. Per entry: key (16 bytes), type, count, time, stored size, a hash of the contents. Writes cache_index.bin.
// With `askedBy`, the list `learn` keeps of what the game asked for, also some whole entries in cache_samples.bin: up to
// 40 MB of the game's (group 1) and 40 MB of what `learn` made (group 2), each as: group (4 bytes), the entry.
// `program`: the exe whose cache to read, if it is not this one.
inline int index(const wchar_t* path, const wchar_t* askedBy = nullptr, const wchar_t* program = nullptr) {
    std::vector<uint8_t> asked;
    std::vector<std::pair<uint64_t, uint64_t>> game;
    uint64_t done = 0, room[3] = {0, 40u << 20, 40u << 20};
    FILE* whole = nullptr;
    if (askedBy && worker::readFile(askedBy, asked) && asked.size() >= 24) {
        memcpy(&done, &asked[0], 8);
        for (size_t i = 8; i + 16 <= asked.size(); i += 16) { uint64_t k[2]; memcpy(k, &asked[i], 16); game.push_back({k[0], k[1]}); }
        std::sort(game.begin(), game.end());
        whole = _wfopen((folderOf(path) + L"cache_samples.bin").c_str(), L"wb");
    }
    wchar_t self[MAX_PATH] = L"", local[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::string name = lower(fs::path(program ? program : self).filename().string());
    FILE* out = _wfopen((folderOf(path) + L"cache_index.bin").c_str(), L"wb");
    if (!out) return 6;
    unsigned files = 0, entries = 0;
    std::error_code ec;
    for (auto& x : fs::directory_iterator(fs::path(local) / "NVIDIA" / "DXCache", ec)) {
        if (x.path().extension() != ".nvph") continue;
        std::ifstream f(x.path(), std::ios::binary);
        char head[1488];
        if (!f.read(head, sizeof head) || memcmp(head, "nvph", 4)) continue;
        head[17 + name.size() < 300 ? 17 + name.size() : 300] = 0;
        if (name != head + 17) continue;
        files++;
        char tag[32] = "FILE";
        strncpy(tag + 4, x.path().stem().string().c_str(), 27);
        fwrite(tag, 1, 32, out);
        uint32_t zero[4] = {};
        fwrite(zero, 4, 4, out);
        std::vector<uint8_t> b;
        for (;;) {
            uint8_t h[32];
            if (!f.read((char*)h, 32) || memcmp(h, "phwr", 4)) break;
            uint64_t n;
            memcpy(&n, h + 8, 8);
            if (n < 64 || n > 64u << 20) break;
            b.resize((size_t)n);
            if (!f.read((char*)b.data(), (std::streamsize)n)) break;
            uint64_t sum = 1469598103934665603ull;
            for (size_t i = 64; i < b.size(); i++) sum = (sum ^ b[i]) * 1099511628211ull;
            fwrite(&b[32], 1, 16, out);
            fwrite(&b[48], 1, 4, out); fwrite(&b[56], 1, 4, out); fwrite(h + 24, 1, 4, out); fwrite(h + 8, 1, 4, out); fwrite(&sum, 8, 1, out);
            fwrite(zero, 4, 2, out);
            entries++;
            uint64_t k[2];
            uint32_t type, when;
            memcpy(k, &b[32], 16); memcpy(&type, &b[48], 4); memcpy(&when, h + 24, 4);
            if (!whole || (type != 0x11 && type != 0x41)) continue;
            // The second entry of type 0x11 has the key plus 19. One shader in 64 or 128, so that there is something of everything.
            bool theirs = false;
            for (uint64_t less : {0, 16, 19}) if (std::binary_search(game.begin(), game.end(), std::make_pair(k[0] - less, k[1]))) { theirs = true; break; }
            const uint32_t group = theirs ? 1 : 2;
            if ((!theirs && when <= done) || k[1] % (theirs ? 64 : 128) || b.size() + 36 > room[group]) continue;
            room[group] -= b.size() + 36;
            fwrite(&group, 4, 1, whole); fwrite(h, 1, 32, whole); fwrite(b.data(), 1, b.size(), whole);
        }
    }
    fclose(out);
    if (whole) fclose(whole);
    worker::say("INDEX %u %u\n", files, entries);
    return 0;
}

// ---- learning from the game's own cache (see `learn` in main.cpp)
using CacheKey = std::pair<uint64_t, uint64_t>;
struct CacheEntry { CacheKey key; uint32_t type, when; uint64_t sum = 0; };  // sum: of the code, if asked for
// Final code (0x41) and the parts that are renewed when a program asks for a shader (0x11), for a program's name.
// `all`: every type, also the improved versions the driver makes by itself (0x12, 0x82, 0x102).
inline std::vector<CacheEntry> cacheEntries(const std::string& program, const std::function<bool(const CacheKey&)>& sums = nullptr, bool all = false) {
    std::vector<CacheEntry> out;
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::error_code ec;
    for (auto& x : fs::directory_iterator(fs::path(local) / "NVIDIA" / "DXCache", ec)) {
        if (x.path().extension() != ".nvph") continue;
        HANDLE file = CreateFileW(x.path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        LARGE_INTEGER size = {};
        GetFileSizeEx(file, &size);
        uint64_t n = (uint64_t)size.QuadPart;
        char head[1488] = {};
        DWORD got = 0;
        bool mine = ReadFile(file, head, sizeof head, &got, nullptr) && got == sizeof head && !memcmp(head, "nvph", 4) && program.size() < 300 &&
                    !memcmp(head + 17, program.c_str(), program.size() + 1);
        HANDLE map = mine ? CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
        const uint8_t* d = map ? (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : nullptr;
        for (uint64_t at = sizeof head; d && n >= 96 && at <= n - 96;) {
            const uint8_t* e = d + at;
            uint64_t length;
            memcpy(&length, e + 8, 8);
            if (memcmp(e, "phwr", 4) || length < 64 || length > n - at - 32) break;
            CacheEntry c;
            memcpy(&c.key.first, e + 64, 8);
            memcpy(&c.key.second, e + 72, 8);
            memcpy(&c.type, e + 80, 4);
            memcpy(&c.when, e + 24, 4);
            if (c.type == 0x11) c.key.first -= 16;
            if (c.type == 0x41 && sums && sums(c.key)) {
                c.sum = 1469598103934665603ull;
                for (const uint8_t *p = e + 96, *q = e + 32 + length; p < q; p++) c.sum = (c.sum ^ *p) * 1099511628211ull;
            }
            if (all || c.type == 0x11 || c.type == 0x41 || c.type == 0x21) out.push_back(c);  // 0x21: ray tracing
            at += 32 + length;
        }
        if (d) UnmapViewOfFile(d);
        if (map) CloseHandle(map);
        CloseHandle(file);
    }
    return out;
}

// Creates the pipelines of the game's own list, or some of the plan if it has none, with the root signatures of `spec`.
// Classes of pipelines, for `learn`: 1024 if it is in the game's own list, 64 * kind, and the flags of its shaders (see Body).
inline unsigned classOf(const Job& job, uint32_t i) {
    const PlanItem& t = job.items[i];
    unsigned flags = 0, kind = job.shaders[t.s[front(t)]].stage == SC ? 0 : t.s[SV] == NOTHING ? 4 : t.s[SG] != NOTHING ? 3 : t.s[SH] != NOTHING ? 5 : t.s[SP] == NOTHING ? 2 : 1;
    for (uint32_t s : t.s) if (s != NOTHING) flags |= job.shaders[s].flags & 63;
    return (i < job.known ? 1024 : 0) + kind * 64 + flags;
}
// `only`: -1 = the usual sample, -2 = just say which classes there are, or one class (+ 100000 = fewer of them),
// -3 = some of every class of the game's list without mesh shaders, -4 = only those of compute,
// -5 and -6 = RE Engine: without and with shaders that are only in the fifth table.
inline int attempt(const wchar_t* path, const Spec& spec, int only = -1) {
    Job job;
    if (!job.open(path)) return 2;
    Gpu gpu;
    gpu.spec = spec;
    gpu.follow(job.rules, job.kuro);
    gpu.own = &job.own;
    gpu.poeForms = &job.forms;
    gpu.game = job.game();
    gpu.notes = folderOf(path);
    if (only == -2) {
        std::map<unsigned, unsigned> all;
        for (uint32_t i = 0; i < job.items.size(); i++) all[classOf(job, i)]++;
        for (auto& c : all) worker::say("CLASS %u %u\n", c.first, c.second);
        return 0;
    }
    if (int e = gpu.open()) return e;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    std::vector<uint32_t> list;
    for (uint32_t i = 0, n = std::min(job.known, 2000u); i < n; i++) list.push_back((uint32_t)((uint64_t)i * job.known / n));  // of every kind
    if (only == -5 || only == -6) {
        std::vector<uint32_t> all;
        for (uint32_t i = 0; i < job.items.size(); i++) {
            bool fifth = false;
            for (uint32_t s : job.items[i].s) fifth |= s != NOTHING && job.shaders[s].flags & 64;
            if (fifth == (only == -6)) all.push_back(i);
        }
        list.clear();
        for (size_t i = 0, n = std::min<size_t>(all.size(), 3000); i < n; i++) list.push_back(all[i * all.size() / n]);
    } else if (only == -3 || only == -4) {
        std::map<unsigned, std::vector<uint32_t>> all;
        for (uint32_t i = 0; i < job.known; i++) { unsigned c = classOf(job, i); if (only == -3 ? c / 64 % 16 != 4 : c / 64 % 16 == 0) all[c].push_back(i); }
        list.clear();
        for (auto& c : all) for (size_t i = 0, n = std::min<size_t>(c.second.size(), 48); i < n; i++) list.push_back(c.second[i * c.second.size() / n]);
    } else if (only >= 0) {
        const size_t few = only >= 100000 ? 500 : 1500;
        only %= 100000;
        std::vector<uint32_t> all;
        for (uint32_t i = 0; i < job.items.size(); i++) if (classOf(job, i) == (unsigned)only) all.push_back(i);
        list.clear();
        for (size_t i = 0, n = std::min(all.size(), few); i < n; i++) list.push_back(all[i * all.size() / n]);
    } else if (list.size() < 500) for (size_t i = 0, n = job.items.size(), most = 3000; i < std::min(n, most); i++) list.push_back((uint32_t)(i * n / std::min(n, most)));
    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, MAX_THREADS));
    graphicsFirst(job, gpu);
    std::atomic<size_t> next{0};
    std::atomic<unsigned> made{0};
    std::vector<std::thread> t;
    for (int k = 0; k < threads; k++) t.emplace_back([&] {
        Maker m(job, gpu);
        for (size_t i; (i = next++) < list.size();) made += SUCCEEDED(m.make(job.items[list[i]]));
    });
    for (auto& x : t) x.join();
    if (spec.first) worker::say("FIRST %u %u\n", gpu.preluded, gpu.wanted);
    if (spec.extra & 0xE0000) worker::say("NVAPI %u %u\n", (unsigned)gpu.nvapi.told[0], (unsigned)gpu.nvapi.told[1]);
    if (spec.aftermath) worker::say("AFTERMATH %u %u\n", (unsigned)gpu.aftermath.dumps, (unsigned)gpu.aftermath.device);
    worker::say("TRIED %u %u\n", (unsigned)made, (unsigned)list.size());
    return 0;
}

// Compares what the recorder saw the game create with the plan. Writes compare.txt.
// Says "COMPARED pipelines missing".
inline int compare(const wchar_t* path, const wchar_t* recording, const Spec& spec) {
    Job job;
    if (!job.open(path)) return 2;
    Gpu gpu;
    gpu.follow(job.rules, job.kuro);
    gpu.own = &job.own;
    gpu.poeForms = &job.forms;
    gpu.spec = spec;  // the game's own way, as when compiling: without it every signature would look different
    if (int e = gpu.open()) return e;
    std::vector<uint8_t> raw;
    if (!worker::readFile(recording, raw) || raw.empty()) return 9;

    // Every shader's own digest, the one thing both sides can see.
    std::vector<std::string> digest(job.shaders.size());
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    for (int t = 0, n = std::max(1, (int)std::thread::hardware_concurrency() / 2); t < n; t++)
        threads.emplace_back([&] {
            Maker m(job, gpu);
            for (size_t i; (i = next++) < digest.size();) {
                Bytes b;
                Body d;
                try { if (m.fetch(job.shaders[i], b, d)) digest[i].assign((const char*)d.code + 4, 16); } catch (std::exception&) {}
            }
        });
    for (auto& t : threads) t.join();

    std::unordered_map<std::string, unsigned> rootNumber;  // root signature bytes -> number
    auto number = [&](const std::string& bytes) { return rootNumber.emplace(bytes, (unsigned)rootNumber.size()).first->second; };
    std::unordered_set<std::string> planned, inList, shipped(digest.begin(), digest.end());
    std::unordered_map<std::string, unsigned> places;  // RE Engine: in which tables a shader was
    if (job.rules == reengine::RULES) for (size_t i = 0; i < digest.size(); i++) places[digest[i]] |= job.shaders[i].skip;
    std::set<std::string> distinct[4];  // pipelines: all, all covered, those of the game's list; shaders
    unsigned byPlace[8] = {};
    for (size_t at = 0; at < job.items.size(); at++) {
        const PlanItem& t = job.items[at];
        unsigned r = number(gpu.rootFor(job.shaders, t).bytes);
        for (uint32_t s : t.s) if (s != NOTHING) { planned.insert(digest[s] + std::to_string(r)); if (at < job.known) inList.insert(digest[s] + std::to_string(r)); }
    }
    size_t oursRoots = rootNumber.size();

    auto hex = [](const char* p, size_t n) {
        auto v = [](char c) { return c >= 'a' ? c - 'a' + 10 : c - '0'; };
        std::string s;
        for (size_t i = 0; i + 1 < n; i += 2) s += (char)(v(p[i]) << 4 | v(p[i + 1]));
        return s;
    };
    FILE* f = _wfopen((folderOf(path) + L"compare.txt").c_str(), L"wb");
    if (!f) return 6;
    std::map<int, unsigned> rootOf;
    unsigned total = 0, failed = 0, slow = 0, missing = 0, unknown = 0, otherRoot = 0, noRoot = 0, slowPlanned = 0, sameRoots = 0, seenRoots = 0;
    unsigned foreign = 0, late = 0;
    double slowMs = 0, missingMs = 0, lateMs = 0;
    std::string list, text((const char*)raw.data(), raw.size());
    std::vector<std::string> odd;  // the game's that are not covered: digests of their shaders, 16 bytes each
    std::set<std::string> seen;
    unsigned listed = 0;
    for (size_t at = 0, end; at < text.size(); at = end + 1) {
        end = text.find('\n', at);
        if (end == std::string::npos) break;  // a line cut short when the game closed
        std::string line = text.substr(at, end - at);
        if (line[0] == 'R') {
            char* p;
            int id = (int)strtol(line.c_str() + 2, &p, 10);
            unsigned r = number(hex(p + 1, line.size() - (p + 1 - line.c_str())));
            rootOf[id] = r;
            seenRoots++;
            sameRoots += r < oursRoots;
            continue;
        }
        long long when, us;
        unsigned long hr;
        int root, used = 0;
        if (sscanf(line.c_str(), "P %lld %lld %lX %d%n", &when, &us, &hr, &root, &used) != 4) continue;
        total++;
        if (hr & 0x80000000ul) { failed++; continue; }
        bool isSlow = us >= 4000, lacks = false, isUnknown = false, ours = true;
        std::string which;
        for (size_t p = line.find(':', used); p != std::string::npos; p = line.find(':', p + 34)) {
            std::string d = hex(line.c_str() + p + 1, 32);
            if (!shipped.count(d)) isUnknown = lacks = true;
            else if (!rootOf.count(root) || !planned.count(d + std::to_string(rootOf[root]))) lacks = true;
            which += d;
            ours &= rootOf.count(root) && inList.count(d + std::to_string(rootOf[root]));
            if (job.rules == reengine::RULES && distinct[3].insert(d).second) byPlace[places.count(d) ? places[d] & 7 : 0]++;
        }
        distinct[0].insert(which);
        if (!lacks) distinct[1].insert(which);
        if (ours) distinct[2].insert(which);
        if (isSlow) { slow++; slowMs += us / 1000.0; }
        if (isSlow && when >= 20000) { late++; lateMs += us / 1000.0; }
        if (!lacks) { slowPlanned += isSlow; continue; }
        if (isUnknown) foreign++;
        else missing++;
        missingMs += us / 1000.0;
        const char* why = !rootOf.count(root) ? "root signature not seen" : isUnknown ? "not the game's (overlay, driver...)"
                          : rootOf[root] >= oursRoots ? "root signature we never build" : "shader not planned with this root signature";
        (!rootOf.count(root) ? noRoot : isUnknown ? unknown : otherRoot)++;
        if (!isUnknown && rootOf.count(root)) odd.push_back(which);
        if (listed < 1000 && seen.insert(line.substr(used)).second) {
            char b[96];
            snprintf(b, sizeof b, "%9.1f s %8.1f ms  ", when / 1000.0, us / 1000.0);
            list += b + std::string(why) + line.substr(used) + "\n";
            listed++;
        }
    }
    fprintf(f, "Recorded: %u pipelines (%u failed), %u root signatures\nRoot signatures we also build: %u\n\n"
               "Took 4 ms or more, so probably compiled during the game: %u (%.0f ms in all)\n  of them, planned by CacheSmith: %u\n  of them, after the first 20 seconds: %u (%.0f ms in all)\n\n"
               "The game's, not covered by the plan: %u\nNot the game's (overlays, driver...): %u\nBoth: %.0f ms in all\n  shader not in the game's library: %u\n  root signature or combination missing: %u\n"
               "  root signature not seen: %u\n\nList of those not covered (time since start, duration, reason, shaders):\n",
            total, failed, seenRoots, sameRoots, slow, slowMs, slowPlanned, late, lateMs, missing, foreign, missingMs, unknown, otherRoot, noRoot);
    fwrite(list.data(), 1, list.size(), f);
    // What the first ones give and take, to see why they were not planned.
    std::unordered_map<std::string, size_t> of;
    for (size_t i = 0; i < digest.size(); i++) of.emplace(digest[i], i);
    std::set<std::string> shown;
    Maker reader(job, gpu);
    for (const std::string& w : odd) {
        if (shown.size() >= 60) break;
        if (!shown.insert(w).second) continue;
        fprintf(f, "\n");
        for (size_t k = 0; k + 16 <= w.size(); k += 16) {
            auto it = of.find(w.substr(k, 16));
            if (it == of.end()) continue;
            const PlanShader& s = job.shaders[it->second];
            Bytes b;
            Body d;
            try { if (!reader.fetch(s, b, d)) continue; } catch (std::exception&) { continue; }
            fprintf(f, "shader %zu, stage %u, cb %u srv %u smp %u uav %u flags %u nv %u\n", it->second, s.stage, s.cbs, s.srvs, s.samplers, s.uavs, s.flags, s.nv);
            if (s.stage != SP) fprintf(f, "  gives: %s\n  also:  %s\n", unreal::signatureText(d.code, d.size, "OSG").c_str(), unreal::signatureText(d.code, d.size, "PSG").c_str());
            fprintf(f, "  takes: %s\n", unreal::signatureText(d.code, d.size, "ISG").c_str());
        }
    }
    fprintf(f, "\nDifferent ones: %zu, covered %zu, in the game's own list %zu\n", distinct[0].size(), distinct[1].size(), distinct[2].size());
    if (job.rules == reengine::RULES) fprintf(f, "Shaders by the table they come from: not found %u; second of five %u, fifth %u, both %u; second of the others %u, also second of five %u, also fifth %u, everywhere %u\n",
                                              byPlace[0], byPlace[1], byPlace[2], byPlace[3], byPlace[4], byPlace[5], byPlace[6], byPlace[7]);
    fclose(f);
    worker::say("COMPARED %u %u\n", total, missing + (job.rules == reengine::RULES ? foreign : 0));  // there a shader that is not found may be one that was not read
    return 0;
}

// Halo Infinite: each root signature of halo_roots.txt and of halo::TRIES, against what the game left in the cache. For each one,
// shaders it takes are timed first with a root signature nobody has (cold) and then with it: much faster means the game compiled
// that pair before. A root signature tried in an earlier check is in the cache because of us, so its hits do not count (halo_used.txt).
inline int haloFind(Job& job, const wchar_t* path, const Spec& process, unsigned seed) {
    Gpu gpu;
    gpu.spec = process;
    gpu.follow(job.rules, job.kuro);
    gpu.game = job.game();
    gpu.notes = folderOf(path);
    if (int e = gpu.open()) return e;
    const std::wstring folder = folderOf(path);
    FILE* f = _wfopen((folder + L"check.txt").c_str(), L"wb");
    if (!f) return 6;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, MAX_THREADS));
    std::vector<std::string> lines;
    for (auto& l : halo::tries(folder)) if (std::find(lines.begin(), lines.end(), l) == lines.end()) lines.push_back(l);
    for (auto t : halo::TRIES) if (std::find(lines.begin(), lines.end(), std::string(t)) == lines.end()) lines.push_back(t);
    std::set<std::string> tried;
    if (FILE* t = _wfopen((folder + L"halo_used.txt").c_str(), L"rb")) {
        char l[64];
        while (fgets(l, sizeof l, t)) { std::string x(l); while (!x.empty() && (x.back() == '\n' || x.back() == '\r')) x.pop_back(); tried.insert(x); }
        fclose(t);
    }
    FILE* keep = _wfopen((folder + L"halo_used.txt").c_str(), L"ab");
    std::mt19937 rng(seed);
    std::vector<uint32_t> computes, pairs;
    for (uint32_t i = 0; i < (uint32_t)job.items.size(); i++) {  // all ours: no list from the game
        const PlanItem& t = job.items[i];
        if (job.shaders[t.s[front(t)]].stage == SC) computes.push_back(i);
        else if (t.s[SV] != NOTHING && t.s[SP] != NOTHING && t.s[SH] == NOTHING && t.s[SG] == NOTHING) pairs.push_back(i);
    }
    std::shuffle(computes.begin(), computes.end(), rng);
    std::shuffle(pairs.begin(), pairs.end(), rng);
    fprintf(f, "Halo Infinite: %zu root signatures to try, %zu compute pipelines and %zu pairs in the plan\n", lines.size(), computes.size(), pairs.size());
    auto measure = [&](const std::string& line, float bias, const std::vector<uint32_t>& list) {
        std::vector<double> ms(list.size(), -1);
        std::atomic<size_t> next{0};
        std::vector<std::thread> t;
        for (int k = 0; k < threads; k++) t.emplace_back([&] {
            Gpu g;
            g.share(gpu);
            g.notes = folder;
            g.haloLine = line;
            g.bias = bias;
            Maker m(job, g);
            for (size_t i; (i = next++) < list.size();) if (SUCCEEDED(m.make(job.items[list[i]]))) ms[i] = m.ms;
            g.forget();
        });
        for (auto& x : t) x.join();
        return ms;
    };
    int best = -1, bestHits = 0;
    for (size_t li = 0; li < lines.size(); li++) {
        worker::say("CHECK %u %u\n", (unsigned)li, (unsigned)lines.size());
        const halo::Shape shape = halo::parse(lines[li]);
        if (!shape.ok) { fprintf(f, "\n%zu: not understood\n  %s\n", li, lines[li].c_str()); continue; }
        std::string bytes;
        {
            Gpu g;
            g.share(gpu);
            g.haloLine = lines[li];
            bytes = g.haloRoot().bytes;
            const bool made = g.haloRoot().made != nullptr;
            g.forget();
            if (!made) { fprintf(f, "\n%zu: refused by DirectX\n  %s\n", li, lines[li].c_str()); continue; }
        }
        char id[32];
        snprintf(id, sizeof id, "%016llx", (unsigned long long)std::hash<std::string>()(bytes));
        const bool before = tried.count(id) > 0;
        unsigned hits[2] = {}, taken[2] = {}, asked[2] = {};
        for (int kind = 0; kind < 2; kind++) {
            const std::vector<uint32_t>& all = kind ? pairs : computes;
            std::vector<uint32_t> some(all.begin(), all.begin() + std::min<size_t>(all.size(), 300));
            const float bias = 0.01f + (rng() % 1000000) * 1e-6f;
            std::vector<double> cold = measure(lines[li], bias, some);
            std::vector<uint32_t> probe;
            std::vector<double> slow;
            for (size_t i = 0; i < some.size() && probe.size() < 40; i++) if (cold[i] >= 3) { probe.push_back(some[i]); slow.push_back(cold[i]); }
            asked[kind] = (unsigned)some.size();
            taken[kind] = (unsigned)std::count_if(cold.begin(), cold.end(), [](double x) { return x >= 0; });
            if (!probe.empty() && !before && keep && !tried.count(id)) { fprintf(keep, "%s\n", id); fflush(keep); tried.insert(id); }  // from here, in the cache because of us
            std::vector<double> warm = measure(lines[li], 0, probe);
            for (size_t i = 0; i < probe.size(); i++) if (warm[i] >= 0 && warm[i] < slow[i] * 0.2) hits[kind]++;
            if (kind == 0) fprintf(f, "\n%zu: compute: %u of %u accepted, %u of %zu found", li, taken[0], asked[0], hits[0], probe.size());
            else fprintf(f, "; pairs: %u of %u accepted, %u of %zu found%s\n  %s\n", taken[1], asked[1], hits[1], probe.size(), before ? " (TRIED BEFORE: found ones may be ours)" : "", lines[li].c_str());
            fflush(f);
        }
        if (!before && hits[0] + hits[1] > (unsigned)bestHits) { bestHits = hits[0] + hits[1]; best = (int)li; }
    }
    if (keep) fclose(keep);
    fprintf(f, "\nBest: %s\n", best < 0 ? "none" : lines[best].c_str());
    worker::closeSafely(f);
    if (best >= 0 && bestHits >= 4) {
        if (FILE* s = _wfopen((folder + L"halo_roots.txt").c_str(), L"wb")) {
            fprintf(s, "%s\n", lines[best].c_str());
            for (size_t i = 0; i < lines.size(); i++) if ((int)i != best) fprintf(s, "%s\n", lines[i].c_str());
            fclose(s);
        }
        if (FILE* s = _wfopen((folder + L"spec.txt").c_str(), L"wb")) { fputs(process.text().c_str(), s); fclose(s); }
        worker::say("VERDICT %u %u\n", 100u, (unsigned)bestHits);
    } else worker::say("VERDICT %u %u\n", 0u, (unsigned)bestHits);
    return 0;
}
}  // namespace worker12
