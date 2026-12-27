#include "preload.h"
// Precompiler process. It runs as a copy of this program named like the game, so the
// NVIDIA driver files the results under the game's name.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <io.h>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "dxbc.h"
#include "inflate.h"

// D3D11CreateDevice from a picked DLL (ReShade as d3d11.dll), else Windows' own.
inline HRESULT preloadD3D11(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* levels, UINT n, UINT sdk,
                            ID3D11Device** dev, D3D_FEATURE_LEVEL* got, ID3D11DeviceContext** ctx) {
    auto f = (PFN_D3D11_CREATE_DEVICE)(void*)preload::find("D3D11CreateDevice", L"d3d11.dll");
    const HRESULT r = f ? f(a, t, sw, flags, levels, n, sdk, dev, got, ctx) : E_FAIL;
    if (!preload::modules().empty()) { char line[64]; snprintf(line, sizeof line, "D3D11CreateDevice: 0x%08lx", (unsigned long)r); preload::note(line); }
    return r;
}

namespace worker {

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** out() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};

typedef HRESULT(WINAPI* CompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                   LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

inline bool readFile(const wchar_t* path, std::vector<uint8_t>& out) {
    FILE* f = _wfopen(path, L"rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = n == 0 || fread(out.data(), 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

// Closes a file once its contents are really on the disk, so that a crash of Windows cannot empty it.
inline void closeSafely(FILE* f) {
    fflush(f);
    _commit(_fileno(f));
    fclose(f);
}

inline void say(const char* fmt, unsigned a, unsigned b) {
    char line[128];
    int n = snprintf(line, sizeof line, fmt, a, b);
    DWORD w;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, n, &w, nullptr);
}

// pack format: repeated [uint32 size][DXBC bytes]
// `dry`: the driver prepares every draw and dispatch as usual, but their size is read by the GPU from a buffer of
// zeros, so no shader runs. Unreal's compute shaders can loop for ever when nothing is bound to them. The shaders are
// also created in groups, which lets the driver compile several at once.
// A file seen as memory, so that a big one does not have to fit in it.
struct Mapped {
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
    const uint8_t* p = nullptr;
    size_t n = 0;
    bool open(const wchar_t* path) {
        file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        LARGE_INTEGER size;
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || !size.QuadPart) return false;
        n = (size_t)size.QuadPart;
        map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        p = map ? (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : nullptr;
        return p != nullptr;
    }
    const uint8_t* data() const { return p; }
    size_t size() const { return n; }
    const uint8_t& operator[](size_t i) const { return p[i]; }
};

// One shader of a pack: [u32 size][DXBC], or, with the highest bit of the size set, [u32 size][u32 size unpacked][deflate], which
// is unpacked into `room`. False if it is cut short; an unreadable one comes out empty.
inline bool entry(const Mapped& data, size_t& at, const uint8_t*& b, uint32_t& size, std::vector<uint8_t>& room) {
    if (at + 4 > data.size()) return false;
    const uint32_t v = dxbc::u32(&data[at]), n = v & 0x7fffffff;
    if (n > data.size() - at - 4) return false;
    b = &data[at] + 4;
    size = n;
    at += 4 + (size_t)n;
    if (!(v >> 31)) return true;
    const uint32_t plain = n > 4 ? dxbc::u32(b) : 0;
    room.assign(plain <= 64u << 20 ? plain : 0, 0);
    size = !room.empty() && zlib::raw(b + 4, n - 4, room.data(), plain) ? plain : 0;
    b = room.data();
    if (size > 32 && memcmp(b, "DXBC", 4)) {  // Unreal's: its own table comes first, and more after the code
        static const char word[] = "DXBC";
        const size_t skip = std::search(b, b + size, word, word + 4) - b;
        const uint32_t code = skip + 32 < size ? dxbc::u32(b + skip + 24) : 0;
        size = code <= size - skip ? code : 0;
        b += size ? skip : 0;
    }
    return true;
}

// `levels`: 0, level 11.0 only; 1, as Unity does, with 11.1 if there is one; 2, the highest the card has, from a list of
// all of them (The Sims 4; with an NVIDIA card of today that is 12.1). The driver files what it compiles under the level too.
inline int run(const wchar_t* pack, unsigned first, bool dry = false, int levels = 0) {
    Mapped data;
    if (!data.open(pack)) return 2;

    Com<IDXGIFactory1> factory;
    if (FAILED(preload::factory1(__uuidof(IDXGIFactory1), (void**)factory.out()))) return 3;
    Com<IDXGIAdapter1> adapter;
    bool nvidia = false;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.out()) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (d.VendorId == 0x10DE) { nvidia = true; break; }
    }
    if (!nvidia) adapter.out();

    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1}, got;
    const UINT from = levels == 2 ? 0 : levels == 1 ? 2 : 3, count = levels == 2 ? 9 : levels == 1 ? 2 : 1;
    D3D_FEATURE_LEVEL exact = (D3D_FEATURE_LEVEL)levels;  // above 0x1000: that very level, as a recording says the game had
    if (FAILED(preloadD3D11(adapter.p, adapter.p ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                 nullptr, 0, levels >= 0x1000 ? &exact : want + from, levels >= 0x1000 ? 1 : count, D3D11_SDK_VERSION, dev.out(), &got, ctx.out())))
        return 4;
    say("GPU %u %u\n", nvidia, 0);

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    CompileFn compile = dc ? (CompileFn)(void*)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) return 5;

    auto build = [&](const std::string& src, const char* profile, Com<ID3DBlob>& code) {
        Com<ID3DBlob> err;
        return SUCCEEDED(compile(src.data(), src.size(), nullptr, nullptr, nullptr, "main", profile, 0, 0,
                                 code.out(), err.out()));
    };

    Com<ID3D11PixelShader> dummyPS;
    {
        Com<ID3DBlob> code;
        if (!build("float4 main() : SV_Target { return 0; }", "ps_5_0", code)) return 5;
        dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, dummyPS.out());
    }
    std::map<std::string, ID3D11VertexShader*> helpers;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 16;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    Com<ID3D11Texture2D> tex;
    Com<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.out())) ||
        FAILED(dev->CreateRenderTargetView(tex, nullptr, rtv.out())))
        return 6;
    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    Com<ID3D11RasterizerState> raster;
    dev->CreateRasterizerState(&rd, raster.out());

    std::vector<uint8_t> zeros(64 * 16 * 8, 0);
    D3D11_BUFFER_DESC bd = {(UINT)zeros.size(), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA sd = {zeros.data(), 0, 0};
    Com<ID3D11Buffer> vbuf;
    dev->CreateBuffer(&bd, &sd, vbuf.out());

    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    Com<ID3D11Query> fence;
    dev->CreateQuery(&qd, fence.out());
    auto wait = [&] {  // false if the GPU does not finish
        ctx->End(fence);
        ctx->Flush();
        BOOL done = FALSE;
        for (DWORD start = GetTickCount(); ctx->GetData(fence, &done, sizeof done, 0) == S_FALSE; Sleep(1))
            if (GetTickCount() - start > 60000) return false;
        return true;
    };

    static const uint32_t none[4] = {};
    D3D11_BUFFER_DESC nd = {sizeof none, D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
    D3D11_SUBRESOURCE_DATA ns = {none, 0, 0};
    Com<ID3D11Buffer> nothing;
    if (dry && FAILED(dev->CreateBuffer(&nd, &ns, nothing.out()))) return 6;
    auto draw = [&] { if (dry) ctx->DrawInstancedIndirect(nothing, 0); else ctx->Draw(3, 0); };
    auto prepare = [&] {
        ctx->ClearState();
        ctx->OMSetRenderTargets(1, &rtv.p, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(raster);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    };

    // A shader that gets rejected is written down (and saved) next to the pack so it can be studied.
    std::wstring folder(pack);
    folder.erase(folder.find_last_of(L'\\') + 1);
    auto record = [&](unsigned at, int stage, const char* step, HRESULT hr, const uint8_t* b, uint32_t size) {
        static const char* names[] = {"pixel", "vertex", "geometry", "hull", "domain", "compute"};
        if (FILE* f = _wfopen((folder + L"skipped.txt").c_str(), L"ab")) {
            fprintf(f, "shader %u (%s, %u bytes): %s failed, code 0x%08lX\n", at,
                    stage >= 0 && stage < 6 ? names[stage] : "unknown", size, step, (unsigned long)hr);
            fclose(f);
        }
        CreateDirectoryW((folder + L"skipped").c_str(), nullptr);
        if (FILE* f = _wfopen((folder + L"skipped\\" + std::to_wstring(at) + L".dxbc").c_str(), L"wb")) {
            fwrite(b, 1, size, f);
            fclose(f);
        }
    };

    // Shaders created ahead of their turn. After a crash the next 256 go one by one, to find the culprit.
    struct Made { HRESULT hr; ID3D11DeviceChild* s; };
    std::map<unsigned, Made> ready;
    auto create = [&](const uint8_t* b, uint32_t size) {
        Made m = {E_FAIL, nullptr};
        switch (dxbc::stage(b, size)) {
        case dxbc::PS: m.hr = dev->CreatePixelShader(b, size, nullptr, (ID3D11PixelShader**)&m.s); break;
        case dxbc::VS: m.hr = dev->CreateVertexShader(b, size, nullptr, (ID3D11VertexShader**)&m.s); break;
        case dxbc::CS: m.hr = dev->CreateComputeShader(b, size, nullptr, (ID3D11ComputeShader**)&m.s); break;
        default: break;
        }
        return m;
    };
    auto take = [&](unsigned at, ID3D11DeviceChild** out, HRESULT& hr) {
        auto it = ready.find(at);
        if (it == ready.end()) return false;
        hr = it->second.hr;
        *out = it->second.s;
        ready.erase(it);
        return true;
    };
    LARGE_INTEGER hz, t0, t1;
    QueryPerformanceFrequency(&hz);
    double spent[3] = {};  // ms creating, using and waiting
    auto lap = [&](int k) { QueryPerformanceCounter(&t1); spent[k] += (t1.QuadPart - t0.QuadPart) * 1000.0 / hz.QuadPart; t0 = t1; };
    QueryPerformanceCounter(&t0);

    unsigned index = 0, errors = 0;
    std::vector<uint8_t> room, ahead;
    for (size_t at = 0; at + 4 <= data.size(); index++) {
        const size_t here = at;
        uint32_t size = 0;
        const uint8_t* b = nullptr;
        if (index < first) { at += 4 + (size_t)(dxbc::u32(&data[at]) & 0x7fffffff); continue; }
        if (!entry(data, at, b, size, room)) break;
        say("AT %u %u\n", index, errors);
        if (dry && ready.empty() && (!first || index >= first + 256)) {
            lap(1);
            size_t p = here;
            for (unsigned i = index; i < index + 128; i++) {
                const uint8_t* c = nullptr;
                uint32_t n = 0;
                if (!entry(data, p, c, n, ahead)) break;
                dxbc::Stage s = dxbc::stage(c, n);
                if (s == dxbc::PS || s == dxbc::VS || s == dxbc::CS) ready[i] = create(c, n);
            }
            lap(0);
        }

        dxbc::Stage st = dxbc::stage(b, size);
        bool ok = true;
        HRESULT hr = S_OK;
        const char* step = "create";
        prepare();
        if (st == dxbc::PS) {
            Com<ID3D11PixelShader> ps;
            if (!take(index, (ID3D11DeviceChild**)ps.out(), hr)) hr = dev->CreatePixelShader(b, size, nullptr, ps.out());
            ok = SUCCEEDED(hr);
            if (ok) {
                std::string src = dxbc::vertexShaderFor(dxbc::inputs(b, size));
                auto it = helpers.find(src);
                if (it == helpers.end()) {
                    Com<ID3DBlob> code;
                    ID3D11VertexShader* vs = nullptr;
                    bool built = build(src, "vs_5_0", code);
                    if (!built) {  // some compilers reject SV_InstanceID here: rename it and retry
                        std::string alt = src;
                        for (size_t p; (p = alt.find("SV_InstanceID")) != std::string::npos;)
                            alt.replace(p, 13, "INSTANCE");
                        built = alt != src && build(alt, "vs_5_0", code);
                    }
                    if (built)
                        dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs);
                    it = helpers.emplace(src, vs).first;
                }
                ok = it->second != nullptr;
                if (!ok) step = "helper vertex shader", hr = E_FAIL;
                if (ok) {
                    ctx->VSSetShader(it->second, nullptr, 0);
                    ctx->PSSetShader(ps, nullptr, 0);
                    draw();
                }
            }
        } else if (st == dxbc::VS) {
            Com<ID3D11VertexShader> vs;
            if (!take(index, (ID3D11DeviceChild**)vs.out(), hr)) hr = dev->CreateVertexShader(b, size, nullptr, vs.out());
            ok = SUCCEEDED(hr);
            if (ok) {
                std::vector<dxbc::Element> in = dxbc::inputs(b, size);
                std::vector<D3D11_INPUT_ELEMENT_DESC> desc;
                UINT offset = 0;
                for (const dxbc::Element& e : in) {
                    if (e.sysValue) continue;
                    DXGI_FORMAT f = e.compType == 1 ? DXGI_FORMAT_R32G32B32A32_UINT
                                    : e.compType == 2 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                      : DXGI_FORMAT_R32G32B32A32_FLOAT;
                    desc.push_back({e.name.c_str(), e.index, f, 0, offset, D3D11_INPUT_PER_VERTEX_DATA, 0});
                    offset += 16;
                }
                Com<ID3D11InputLayout> layout;
                if (!desc.empty()) {
                    step = "input layout";
                    ok = SUCCEEDED(hr = dev->CreateInputLayout(desc.data(), (UINT)desc.size(), b, size, layout.out()));
                    UINT stride = offset, zero = 0;
                    ctx->IASetVertexBuffers(0, 1, &vbuf.p, &stride, &zero);
                    ctx->IASetInputLayout(layout);
                }
                ctx->VSSetShader(vs, nullptr, 0);
                ctx->PSSetShader(dummyPS, nullptr, 0);
                if (ok) draw();
            }
        } else if (st == dxbc::CS) {
            Com<ID3D11ComputeShader> cs;
            if (!take(index, (ID3D11DeviceChild**)cs.out(), hr)) hr = dev->CreateComputeShader(b, size, nullptr, cs.out());
            ok = SUCCEEDED(hr);
            if (ok) { ctx->CSSetShader(cs, nullptr, 0); if (dry) ctx->DispatchIndirect(nothing, 0); else ctx->Dispatch(1, 1, 1); }
        } else if (st == dxbc::GS) {
            Com<ID3D11GeometryShader> s;
            ok = SUCCEEDED(hr = dev->CreateGeometryShader(b, size, nullptr, s.out()));
        } else if (st == dxbc::HS) {
            Com<ID3D11HullShader> s;
            ok = SUCCEEDED(hr = dev->CreateHullShader(b, size, nullptr, s.out()));
        } else if (st == dxbc::DS) {
            Com<ID3D11DomainShader> s;
            ok = SUCCEEDED(hr = dev->CreateDomainShader(b, size, nullptr, s.out()));
        }
        if (!ok) {
            errors++;
            record(index, st, step, hr, b, size);
        }
        if (index % 256 == 255) {
            lap(1);
            if (!wait() || FAILED(dev->GetDeviceRemovedReason())) return 7;
            lap(2);
            if (dry) if (FILE* f = _wfopen((folder + L"times.txt").c_str(), first || index > 255 ? L"ab" : L"wb")) {
                fprintf(f, "%6u: creating %.1f s, using %.1f s, waiting %.1f s\n", index + 1, spent[0] / 1000, spent[1] / 1000, spent[2] / 1000);
                fclose(f);
            }
        }
    }
    ctx->ClearState();
    wait();
    for (auto& h : helpers) if (h.second) h.second->Release();
    say("DONE %u %u\n", index, errors);
    return 0;
}

// ---- DirectX 11 with a recording (`replay`): what the game drew with, made again so that the driver compiles each shader
// as the game will ask for it. The recording comes from the recorder's d3d11.dll (src/recorder/recorder11.cpp). The shaders
// are looked for, by their digest, in the packs given ([u32 size][DXBC]...): the game's own (`<exe>.shaders.bin`) and
// what this app extracted. Writes replay.txt next to the first pack.
inline std::string digestOf(const uint8_t* b, uint32_t size) {
    char t[48];
    int n = 0;
    for (int i = 4; i < 20; i++) n += snprintf(t + n, sizeof t - n, "%02x", b[i]);
    snprintf(t + n, sizeof t - n, ":%u", size);
    return t;
}
inline std::vector<uint8_t> unhex(const std::string& h) {
    std::vector<uint8_t> v;
    for (size_t i = 0; i + 1 < h.size(); i += 2) v.push_back((uint8_t)strtoul(h.substr(i, 2).c_str(), nullptr, 16));
    return v;
}
inline int replay(const std::vector<std::wstring>& packs, const wchar_t* recording, int levels) {
    std::vector<uint8_t> rec;
    if (!readFile(recording, rec)) return 2;
    std::map<std::string, std::vector<uint8_t>> code;  // digest -> DXBC
    for (const std::wstring& p : packs) {
        std::vector<uint8_t> d;
        if (!readFile(p.c_str(), d)) continue;
        for (size_t at = 0; at + 4 <= d.size();) {
            uint32_t n = dxbc::u32(&d[at]);
            if (n < 32 || at + 4 + (size_t)n > d.size()) break;
            code.emplace(digestOf(&d[at + 4], n), std::vector<uint8_t>(d.begin() + at + 4, d.begin() + at + 4 + n));
            at += 4 + (size_t)n;
        }
    }
    struct Layout { std::string vs; std::vector<std::string> names; std::vector<D3D11_INPUT_ELEMENT_DESC> e; };
    std::map<unsigned, Layout> layouts;
    std::map<unsigned, std::vector<uint8_t>> blendDesc, depthDesc, rasterDesc;
    std::vector<std::vector<std::string>> draws;
    unsigned level = 0;
    std::istringstream all(std::string(rec.begin(), rec.end()));
    for (std::string line; std::getline(all, line);) {
        std::istringstream in(line);
        std::vector<std::string> w;
        for (std::string x; in >> x;) w.push_back(x);
        if (w.size() < 2) continue;
        if (w[0] == "F") level = (unsigned)strtoul(w[1].c_str(), nullptr, 16);
        else if (w[0] == "L" && w.size() >= 3) {
            Layout& l = layouts[(unsigned)atoi(w[1].c_str())];
            l.vs = w[2];
            for (size_t i = 3; i < w.size(); i++) {
                std::vector<std::string> f;
                std::istringstream e(w[i]);
                for (std::string x; std::getline(e, x, ',');) f.push_back(x);
                if (f.size() != 7) continue;
                l.names.push_back(f[0]);
                l.e.push_back({nullptr, (UINT)atoi(f[1].c_str()), (DXGI_FORMAT)atoi(f[2].c_str()), (UINT)atoi(f[3].c_str()), (UINT)atoi(f[4].c_str()),
                               (D3D11_INPUT_CLASSIFICATION)atoi(f[5].c_str()), (UINT)atoi(f[6].c_str())});
            }
        } else if (w[0] == "B" && w.size() >= 3) blendDesc[(unsigned)atoi(w[1].c_str())] = unhex(w[2]);
        else if (w[0] == "Z" && w.size() >= 3) depthDesc[(unsigned)atoi(w[1].c_str())] = unhex(w[2]);
        else if (w[0] == "S" && w.size() >= 3) rasterDesc[(unsigned)atoi(w[1].c_str())] = unhex(w[2]);
        else if (w[0] == "D") draws.push_back(w);
    }
    for (auto& l : layouts) for (size_t i = 0; i < l.second.e.size(); i++) l.second.e[i].SemanticName = l.second.names[i].c_str();
    // Each vertex layout with the vertex shader it was made for, drawn alone: the driver builds that shader for those formats
    // even when the recording has no draws (the game was closed while loading).
    for (auto& l : layouts) draws.push_back({"D", "0", "layout", "V:" + l.second.vs, "L:" + std::to_string(l.first), "T:4", "R:", "Z:0", "M:1"});

    // The device, at the level the game had if the recording says it.
    Com<IDXGIFactory1> factory;
    if (FAILED(preload::factory1(__uuidof(IDXGIFactory1), (void**)factory.out()))) return 3;
    Com<IDXGIAdapter1> adapter;
    bool nvidia = false;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.out()) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (d.VendorId == 0x10DE) { nvidia = true; break; }
    }
    if (!nvidia) adapter.out();
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1}, got, one = (D3D_FEATURE_LEVEL)level;
    const UINT from = levels == 2 ? 0 : levels == 1 ? 2 : 3, count = levels == 2 ? 9 : levels == 1 ? 2 : 1;
    auto make = [&](const D3D_FEATURE_LEVEL* l, UINT n) {
        return SUCCEEDED(preloadD3D11(adapter.p, adapter.p ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, l, n, D3D11_SDK_VERSION,
                                           dev.out(), &got, ctx.out()));
    };
    if (!(level && make(&one, 1)) && !make(want + from, count)) return 4;
    say("GPU %u %u\n", nvidia, (unsigned)got);

    std::vector<uint8_t> zeros(1 << 16, 0);
    D3D11_BUFFER_DESC bd = {(UINT)zeros.size(), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA sd = {zeros.data(), 0, 0};
    Com<ID3D11Buffer> vbuf;
    if (FAILED(dev->CreateBuffer(&bd, &sd, vbuf.out()))) return 6;
    static const uint32_t none[5] = {};
    D3D11_BUFFER_DESC nd = {sizeof none, D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
    D3D11_SUBRESOURCE_DATA ns = {none, 0, 0};
    Com<ID3D11Buffer> nothing;
    if (FAILED(dev->CreateBuffer(&nd, &ns, nothing.out()))) return 6;
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    Com<ID3D11Query> fence;
    dev->CreateQuery(&qd, fence.out());
    auto wait = [&] {
        ctx->End(fence);
        ctx->Flush();
        BOOL done = FALSE;
        for (DWORD start = GetTickCount(); ctx->GetData(fence, &done, sizeof done, 0) == S_FALSE; Sleep(1))
            if (GetTickCount() - start > 60000) return false;
        return true;
    };

    // Everything is made once and kept: shaders, layouts, states and the images drawn into.
    std::map<std::string, ID3D11DeviceChild*> shaders;
    std::map<unsigned, ID3D11InputLayout*> made;
    std::map<unsigned, ID3D11BlendState*> blends;
    std::map<unsigned, ID3D11DepthStencilState*> depths;
    std::map<unsigned, ID3D11RasterizerState*> rasters;
    std::map<std::pair<unsigned, unsigned>, ID3D11View*> views;  // (format, samples) -> render target or depth view
    auto shader = [&](char stage, const std::string& d) -> ID3D11DeviceChild* {
        auto it = shaders.find(d);
        if (it != shaders.end()) return it->second;
        ID3D11DeviceChild* s = nullptr;
        auto c = code.find(d);
        if (c != code.end()) {
            const void* b = c->second.data();
            SIZE_T n = c->second.size();
            switch (stage) {
            case 'V': dev->CreateVertexShader(b, n, nullptr, (ID3D11VertexShader**)&s); break;
            case 'P': dev->CreatePixelShader(b, n, nullptr, (ID3D11PixelShader**)&s); break;
            case 'G': dev->CreateGeometryShader(b, n, nullptr, (ID3D11GeometryShader**)&s); break;
            case 'H': dev->CreateHullShader(b, n, nullptr, (ID3D11HullShader**)&s); break;
            case 'D': dev->CreateDomainShader(b, n, nullptr, (ID3D11DomainShader**)&s); break;
            }
        }
        return shaders[d] = s;
    };
    auto view = [&](unsigned format, unsigned samples, bool depth) -> ID3D11View* {
        auto key = std::make_pair(format | (depth ? 0x80000000u : 0), samples);
        auto it = views.find(key);
        if (it != views.end()) return it->second;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = 16;
        td.MipLevels = td.ArraySize = 1;
        td.Format = (DXGI_FORMAT)format;
        td.SampleDesc.Count = samples ? samples : 1;
        td.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET;
        Com<ID3D11Texture2D> tex;
        ID3D11View* v = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, tex.out()))) {
            if (depth) dev->CreateDepthStencilView(tex, nullptr, (ID3D11DepthStencilView**)&v);
            else dev->CreateRenderTargetView(tex, nullptr, (ID3D11RenderTargetView**)&v);
        }
        return views[key] = v;
    };

    std::wstring report(packs.empty() ? std::wstring() : packs[0]);
    report.erase(report.find_last_of(L'\\') + 1);
    std::set<std::string> missing;
    unsigned done = 0, errors = 0, noShader = 0, noState = 0;
    for (size_t i = 0; i < draws.size(); i++) {
        if (i % 16 == 0) say("AT %u %u\n", (unsigned)i, errors);
        const std::vector<std::string>& w = draws[i];
        ctx->ClearState();
        bool ok = true, indexed = w.size() > 2 && w[2] == "indexed";
        unsigned samples = 1, depthFormat = 0, topology = 4;
        std::vector<unsigned> targets;
        ID3D11InputLayout* layout = nullptr;
        unsigned layoutId = 0;
        for (size_t k = 3; k < w.size() && ok; k++) {
            const std::string& t = w[k];
            if (t.size() < 2 || t[1] != ':') continue;
            const std::string v = t.substr(2);
            switch (t[0]) {
            case 'V': case 'P': case 'G': case 'H': case 'D': {
                ID3D11DeviceChild* s = shader(t[0], v);
                if (!s) { ok = false; noShader++; missing.insert(t); break; }
                if (t[0] == 'V') ctx->VSSetShader((ID3D11VertexShader*)s, nullptr, 0);
                if (t[0] == 'P') ctx->PSSetShader((ID3D11PixelShader*)s, nullptr, 0);
                if (t[0] == 'G') ctx->GSSetShader((ID3D11GeometryShader*)s, nullptr, 0);
                if (t[0] == 'H') ctx->HSSetShader((ID3D11HullShader*)s, nullptr, 0);
                if (t[0] == 'D') ctx->DSSetShader((ID3D11DomainShader*)s, nullptr, 0);
                break;
            }
            case 'L': {
                layoutId = (unsigned)atoi(v.c_str());
                auto it = made.find(layoutId);
                if (it == made.end()) {
                    ID3D11InputLayout* l = nullptr;
                    auto d = layouts.find(layoutId);
                    if (d != layouts.end()) {
                        auto c = code.find(d->second.vs);
                        if (c != code.end()) dev->CreateInputLayout(d->second.e.data(), (UINT)d->second.e.size(), c->second.data(), c->second.size(), &l);
                    }
                    it = made.emplace(layoutId, l).first;
                }
                layout = it->second;
                if (!layout) { ok = false; noState++; }
                break;
            }
            case 'T': topology = (unsigned)atoi(v.c_str()); break;
            case 'R': { std::istringstream f(v); for (std::string x; std::getline(f, x, ',');) targets.push_back((unsigned)atoi(x.c_str())); break; }
            case 'Z': depthFormat = (unsigned)atoi(v.c_str()); break;
            case 'M': samples = (unsigned)atoi(v.c_str()); break;
            case 'B': case 'Y': case 'S': {
                unsigned id = (unsigned)atoi(v.c_str());
                if (t[0] == 'B') {
                    auto it = blends.find(id);
                    if (it == blends.end()) { ID3D11BlendState* x = nullptr; auto d = blendDesc.find(id); if (d != blendDesc.end() && d->second.size() >= sizeof(D3D11_BLEND_DESC)) dev->CreateBlendState((const D3D11_BLEND_DESC*)d->second.data(), &x); it = blends.emplace(id, x).first; }
                    static const FLOAT f[4] = {};
                    if (it->second) ctx->OMSetBlendState(it->second, f, 0xffffffff); else noState++;
                } else if (t[0] == 'Y') {
                    auto it = depths.find(id);
                    if (it == depths.end()) { ID3D11DepthStencilState* x = nullptr; auto d = depthDesc.find(id); if (d != depthDesc.end() && d->second.size() >= sizeof(D3D11_DEPTH_STENCIL_DESC)) dev->CreateDepthStencilState((const D3D11_DEPTH_STENCIL_DESC*)d->second.data(), &x); it = depths.emplace(id, x).first; }
                    if (it->second) ctx->OMSetDepthStencilState(it->second, 0); else noState++;
                } else {
                    auto it = rasters.find(id);
                    if (it == rasters.end()) { ID3D11RasterizerState* x = nullptr; auto d = rasterDesc.find(id); if (d != rasterDesc.end() && d->second.size() >= sizeof(D3D11_RASTERIZER_DESC)) dev->CreateRasterizerState((const D3D11_RASTERIZER_DESC*)d->second.data(), &x); it = rasters.emplace(id, x).first; }
                    if (it->second) ctx->RSSetState(it->second); else noState++;
                }
                break;
            }
            }
        }
        if (!ok) continue;
        // Where it draws: the same formats and samples as the game.
        ID3D11RenderTargetView* rtv[8] = {};
        UINT n = 0;
        for (unsigned f : targets) {
            if (n == 8) break;
            rtv[n++] = f ? (ID3D11RenderTargetView*)view(f, samples, false) : nullptr;
        }
        ID3D11DepthStencilView* dsv = depthFormat ? (ID3D11DepthStencilView*)view(depthFormat, samples, true) : nullptr;
        ctx->OMSetRenderTargets(n, rtv, dsv);
        D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology((D3D11_PRIMITIVE_TOPOLOGY)topology);
        if (layout) {
            ctx->IASetInputLayout(layout);
            ID3D11Buffer* b[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
            UINT stride[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT], offset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
            for (UINT k = 0; k < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; k++) { b[k] = vbuf.p; stride[k] = 64; }
            ctx->IASetVertexBuffers(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT, b, stride, offset);
        }
        if (indexed) {
            ctx->IASetIndexBuffer(vbuf.p, DXGI_FORMAT_R16_UINT, 0);
            ctx->DrawIndexedInstancedIndirect(nothing, 0);
        } else ctx->DrawInstancedIndirect(nothing, 0);
        done++;
        if (done % 128 == 0 && (!wait() || FAILED(dev->GetDeviceRemovedReason()))) return 7;
    }
    ctx->ClearState();
    if (!wait()) return 7;
    if (FILE* f = _wfopen((report + L"replay.txt").c_str(), L"wb")) {
        fprintf(f, "Combinations recorded (with one for each vertex layout): %zu\nMade again: %u\nLeft out, a shader not found: %u (%zu shaders)\nA layout or state that could not be made: %u\n"
                   "Shaders known: %zu\nFeature level: %X (recorded %X)\n",
                draws.size(), done, noShader, missing.size(), noState, code.size(), (unsigned)got, level);
        for (const std::string& m : missing) fprintf(f, "  missing %s\n", m.c_str());
        fclose(f);
    }
    for (auto& s : shaders) if (s.second) s.second->Release();
    for (auto& l : made) if (l.second) l.second->Release();
    for (auto& b : blends) if (b.second) b.second->Release();
    for (auto& d : depths) if (d.second) d.second->Release();
    for (auto& r : rasters) if (r.second) r.second->Release();
    for (auto& v : views) if (v.second) v.second->Release();
    say("DONE %u %u\n", (unsigned)draws.size(), errors);
    return 0;
}
}  // namespace worker
