// DirectX 9 games, through DXVK. NVIDIA's DirectX 9 driver keeps no compiled shader on disk, so nothing can be done ahead for
// it; its Vulkan driver does. DXVK (https://github.com/doitsujin/dxvk, zlib licence) is a d3d9.dll that turns DirectX 9 into
// Vulkan: with it next to the game's exe, and the game's shaders created on it here under the same exe name, the game finds
// them compiled. For now, games of Unreal Engine 3: their compiled shaders (vs_3_0 and ps_3_0) are in their packages.
#pragma once
#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <vector>
#include "inflate.h"
namespace dx9 {
namespace fs = std::filesystem;
typedef std::vector<uint8_t> Bytes;
inline uint32_t u32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline Bytes read(const fs::path& p) {
    Bytes b;
    if (FILE* f = _wfopen(p.c_str(), L"rb")) {
        _fseeki64(f, 0, SEEK_END);
        long long n = _ftelli64(f);
        _fseeki64(f, 0, SEEK_SET);
        if (n > 0 && n < (sizeof(void*) == 8 ? 4ll << 30 : 700ll << 20)) { b.resize((size_t)n); if (fread(b.data(), 1, b.size(), f) != b.size()) b.clear(); }
        fclose(f);
    }
    return b;
}

// ---- reading the game ----
// LZO1X, the compression of Unreal Engine 3 packages. False if the data is not that, or does not fill `out` exactly.
inline bool lzo(const uint8_t* in, size_t n, uint8_t* out, size_t size) {
    const uint8_t *p = in, *end = in + n;
    uint8_t *q = out, *stop = out + size;
    auto more = [&](size_t base) { size_t v = 0; while (p < end && !*p) { v += 255; p++; if (v > size + 1000) return v; } return p < end ? v + base + *p++ : size + 1000; };
    auto literal = [&](size_t k) { if (k > (size_t)(end - p) || k > (size_t)(stop - q)) return false; memcpy(q, p, k); p += k; q += k; return true; };
    auto match = [&](size_t distance, size_t k) { if (distance > (size_t)(q - out) || !distance || k > (size_t)(stop - q)) return false; for (; k; k--, q++) *q = q[-(ptrdiff_t)distance]; return true; };
    int state = 0;  // literals just copied: 0 to 3, or 4 for a long run
    if (p >= end) return false;
    if (*p > 17) { size_t k = *p++ - 17u; if (!literal(k)) return false; state = k < 4 ? (int)k : 4; }
    while (p < end) {
        unsigned t = *p++;
        size_t distance, k;
        unsigned tail;
        if (t >= 64) { if (p >= end) return false; k = (t >> 5) + 1; distance = ((t >> 2) & 7) + ((size_t)*p++ << 3) + 1; tail = t & 3; }
        else if (t >= 32) { k = t & 31; k = k ? k + 2 : more(33); if (end - p < 2) return false; unsigned d = p[0] | p[1] << 8; p += 2; distance = (d >> 2) + 1; tail = d & 3; }
        else if (t >= 16) {
            k = t & 7; k = k ? k + 2 : more(9);
            if (end - p < 2) return false;
            unsigned d = p[0] | p[1] << 8; p += 2;
            distance = ((size_t)(t & 8) << 11) + (d >> 2);
            tail = d & 3;
            if (!distance) return q == stop && p == end;
            distance += 0x4000;
        } else if (!state) { size_t l = t ? t + 3 : more(18); if (!literal(l)) return false; state = 4; continue; }
        else { if (p >= end) return false; distance = (t >> 2) + ((size_t)*p++ << 2) + (state == 4 ? 2049 : 1); k = state == 4 ? 3 : 2; tail = t & 3; }
        if (!match(distance, k) || !literal(tail)) return false;
        state = (int)tail;
    }
    return false;
}
// The length in bytes of the vs_3_0 or ps_3_0 program that starts at p, or 0
inline size_t program(const uint8_t* p, size_t n) {
    if (n < 24 || (u32(p + 4) & 0xFFFF) != 0xFFFE || memcmp(p + 8, "CTAB", 4)) return 0;
    for (size_t at = 4; at + 4 <= n && at < 200000;) {
        uint32_t t = u32(p + at), op = t & 0xFFFF;
        if (t == 0xFFFF) return at + 4;
        if (op != 0xFFFE && op > 0x60) return 0;
        at += 4 + 4 * (size_t)(op == 0xFFFE ? t >> 16 & 0x7FFF : t >> 24 & 15);
    }
    return 0;
}
struct Library {
    FILE* f = nullptr;
    std::set<std::pair<uint64_t, uint64_t>> seen;
    size_t pixel = 0, vertex = 0, bytes = 0;
    void scan(const uint8_t* p, size_t n, int model = 3) {
        for (size_t i = 1; i + 8 < n; i++) {
            const uint8_t* q = (const uint8_t*)memchr(p + i, model, n - 8 - i);
            if (!q) return;
            i = q - p;
            if (q[-1] || q[2] != 0xFF || (q[1] != 0xFF && q[1] != 0xFE)) continue;
            size_t l = program(q - 1, std::min<size_t>(n - i + 1, 200000));
            if (!l) continue;
            uint64_t a = 14695981039346656037ull, b = 7 + l;
            for (size_t k = 0; k + 4 <= l; k += 4) { uint32_t v = u32(q - 1 + k); a = (a ^ v) * 1099511628211ull; b = (b + v) * 0x9E3779B97F4A7C15ull; b ^= b >> 29; }
            if (seen.insert({a, b}).second) { uint32_t z = (uint32_t)l; fwrite(&z, 4, 1, f); fwrite(q - 1, 1, l, f); bytes += l; q[1] == 0xFF ? pixel++ : vertex++; }
            i += l - 2;
        }
    }
    // A package of Unreal Engine 3: compressed chunks, each one in blocks of 128 KB
    bool package(const Bytes& b) {
        static const uint8_t tag[4] = {0xC1, 0x83, 0x2A, 0x9E};
        const size_t keep = 256 << 10, part = 64u << 20;
        bool good = true;
        for (size_t i = 0; i + 24 < b.size(); i++) {
            const uint8_t* q = (const uint8_t*)memchr(&b[i], tag[0], b.size() - 24 - i);
            if (!q) break;
            i = q - b.data();
            if (memcmp(q, tag, 4) || u32(q + 4) != 0x20000) continue;
            uint64_t packed = u32(q + 8), size = u32(q + 12), count = (size + 0x1FFFF) / 0x20000, table = 16 + 8 * count, a = 0, z = 0;
            if (!size || table + packed > b.size() - i) continue;
            for (uint64_t k = 0; k < count; k++) { a += u32(q + 16 + 8 * k); z += u32(q + 20 + 8 * k); }
            if (a != packed || z != size) continue;
            Bytes out;
            const uint8_t* p = q + table;
            for (uint64_t k = 0; k < count; k++) {
                size_t c = u32(q + 16 + 8 * k), u = u32(q + 20 + 8 * k), at = out.size();
                if (u > 0x20000) { good = false; break; }
                out.resize(at + u);
                if (!lzo(p, c, &out[at], u) && !zlib::unpack(p, c, &out[at], u)) { good = false; memset(&out[at], 0, u); }
                p += c;
                if (out.size() >= part && k + 1 < count) { scan(out.data(), out.size()); out.erase(out.begin(), out.end() - keep); }
            }
            scan(out.data(), out.size());
            i += (size_t)(table + packed) - 1;
        }
        scan(b.data(), b.size());
        return good;
    }
};

// ---- compiling: one process, some of the shaders ----
typedef std::vector<uint32_t> Code;
inline uint32_t reg(uint32_t type, uint32_t n, uint32_t rest) { return 0x80000000u | (type & 7) << 28 | (type >> 3) << 11 | n | rest; }
inline Code vertex() {  // vs_3_0: everything a pixel shader may read, made from the position
    Code c = {0xFFFE0300, 0x0200001F, 0x80000000, reg(1, 0, 0xF0000)};
    auto out = [&](uint32_t usage, uint32_t index, uint32_t n) { c.insert(c.end(), {0x0200001F, 0x80000000 | usage | index << 16, reg(6, n, 0xF0000)}); };
    out(0, 0, 0);
    for (uint32_t i = 0; i < 8; i++) out(5, i, 1 + i);
    out(10, 0, 9);
    out(10, 1, 10);
    for (uint32_t i = 0; i < 11; i++) c.insert(c.end(), {0x02000001, reg(6, i, 0xF0000), reg(1, 0, 0xE40000)});
    c.push_back(0xFFFF);
    return c;
}
// The same two for shaders of model 2, which do not go together with those of model 3
inline Code vertex2() {
    Code c = {0xFFFE0200, 0x0200001F, 0x80000000, reg(1, 0, 0xF0000), 0x02000001, reg(4, 0, 0xF0000), reg(1, 0, 0xE40000)};
    for (uint32_t i = 0; i < 8; i++) c.insert(c.end(), {0x02000001, reg(6, i, 0xF0000), reg(1, 0, 0xE40000)});
    for (uint32_t i = 0; i < 2; i++) c.insert(c.end(), {0x02000001, reg(5, i, 0xF0000), reg(1, 0, 0xE40000)});
    c.push_back(0xFFFF);
    return c;
}
inline Code pixel2() { Code c = {0xFFFF0200, 0x05000051, reg(2, 0, 0xF0000), 0x3F800000, 0, 0, 0x3F800000, 0x02000001, reg(8, 0, 0xF0000), reg(2, 0, 0xE40000), 0xFFFF}; return c; }
inline Code pixel() { return {0xFFFF0300, 0x05000051, reg(2, 0, 0xF0000), 0x3F800000, 0, 0, 0x3F800000, 0x02000001, reg(8, 0, 0xF0000), reg(2, 0, 0xE40000), 0xFFFF}; }
// `file`: repeated [size][program]. Says "AT done refused" after each batch and "DONE made refused" at the end.
inline int child(size_t from, size_t count, const wchar_t* file) {
    auto say = [](const char* word, int a, int b) { printf("%s %d %d\n", word, a, b); fflush(stdout); };
    std::vector<Code> s;
    if (FILE* f = _wfopen(file, L"rb")) {
        uint32_t l = 0;
        size_t before = from;
        if (FILE* x = _wfopen((std::wstring(file) + L".idx").c_str(), L"rb")) {  // where each one is, if somebody noted it
            uint64_t at = 0;
            if (!_fseeki64(x, 8ll * from, SEEK_SET) && fread(&at, 8, 1, x) == 1 && !_fseeki64(f, (long long)at, SEEK_SET)) before = 0;
            fclose(x);
        }
        for (size_t i = 0; i < before + count && fread(&l, 4, 1, f) == 1; i++) {
            if (i < before) { _fseeki64(f, l, SEEK_CUR); continue; }
            Code c(l / 4);
            if (fread(c.data(), 1, l, f) != l) break;
            s.push_back(std::move(c));
        }
        fclose(f);
    }
    HMODULE m = LoadLibraryW(L"d3d9.dll");
    if (!m || s.empty()) return 2;
    wchar_t where[MAX_PATH] = L"", self[MAX_PATH] = L"";
    GetModuleFileNameW(m, where, MAX_PATH);
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (_wcsicmp(fs::path(where).parent_path().c_str(), fs::path(self).parent_path().c_str())) return 6;  // the one of Windows
    HWND w = CreateWindowW(L"STATIC", L"test", WS_OVERLAPPEDWINDOW, 0, 0, 200, 200, nullptr, nullptr, nullptr, nullptr);
    D3DPRESENT_PARAMETERS pp = {};
    pp.BackBufferWidth = pp.BackBufferHeight = 64;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = w;
    pp.Windowed = TRUE;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* d = nullptr;
    auto create = (IDirect3D9*(WINAPI*)(UINT))(void*)GetProcAddress(m, "Direct3DCreate9");
    IDirect3D9* a = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!a || FAILED(a->CreateDevice(0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d))) return 3;
    Code vc = vertex(), pc = pixel(), vc2 = vertex2(), pc2 = pixel2();
    IDirect3DVertexShader9 *vs = nullptr, *vs2 = nullptr;
    IDirect3DPixelShader9 *ps = nullptr, *ps2 = nullptr;
    if (FAILED(d->CreateVertexShader((const DWORD*)vc.data(), &vs)) || FAILED(d->CreatePixelShader((const DWORD*)pc.data(), &ps)) ||
        FAILED(d->CreateVertexShader((const DWORD*)vc2.data(), &vs2)) || FAILED(d->CreatePixelShader((const DWORD*)pc2.data(), &ps2))) return 4;
    const D3DVERTEXELEMENT9 layout[] = {{0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITION, 0}, D3DDECL_END()};
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DTexture9* flat = nullptr;
    IDirect3DCubeTexture9* cube = nullptr;
    IDirect3DQuery9* q = nullptr;
    d->CreateVertexDeclaration(layout, &decl);
    d->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &flat, nullptr);
    d->CreateCubeTexture(4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr);
    d->CreateQuery(D3DQUERYTYPE_EVENT, &q);
    if (!decl || !flat || !cube || !q) return 5;
    d->SetVertexDeclaration(decl);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    const float tri[12] = {-1, -1, 0.5f, 1, 3, -1, 0.5f, 1, -1, 3, 0.5f, 1};
    int made = 0, failed = 0;
    const size_t batch = 256;
    for (size_t b = 0; b < s.size(); b += batch) {
        // DXVK compiles in its own threads from the moment a shader is made: make many first, and then draw with each
        std::vector<IUnknown*> o;
        for (size_t i = b; i < std::min(s.size(), b + batch); i++) {
            IUnknown* x = nullptr;
            if (s[i][0] >> 16 == 0xFFFF) d->CreatePixelShader((const DWORD*)s[i].data(), (IDirect3DPixelShader9**)&x);
            else d->CreateVertexShader((const DWORD*)s[i].data(), (IDirect3DVertexShader9**)&x);
            o.push_back(x);
        }
        d->BeginScene();
        for (size_t k = 0; k < o.size(); k++) {
            const Code& c = s[b + k];
            if (!o[k]) { failed++; continue; }
            bool isPixel = c[0] >> 16 == 0xFFFF;
            for (DWORD i = 0; i < 16; i++) d->SetTexture(i, nullptr);
            for (size_t p = 1; isPixel && p < c.size();) {  // the textures it declares
                uint32_t t = c[p], op = t & 0xFFFF;
                if (t == 0xFFFF) break;
                size_t n = op == 0xFFFE ? t >> 16 & 0x7FFF : t >> 24 & 15;
                if (op == 0x1F && p + 2 < c.size() && ((c[p + 2] >> 28 & 7) | (c[p + 2] >> 8 & 0x18)) == 10)
                    d->SetTexture(c[p + 2] & 15, (c[p + 1] >> 27 & 15) == 3 ? (IDirect3DBaseTexture9*)cube : flat);
                p += 1 + n;
            }
            const bool old = (c[0] >> 8 & 0xFF) < 3;
            d->SetVertexShader(isPixel ? (old ? vs2 : vs) : (IDirect3DVertexShader9*)o[k]);
            d->SetPixelShader(isPixel ? (IDirect3DPixelShader9*)o[k] : old ? ps2 : ps);
            if (SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, 16))) made++; else failed++;
        }
        d->EndScene();
        q->Issue(D3DISSUE_END);
        while (q->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) Sleep(1);
        d->SetVertexShader(nullptr);
        d->SetPixelShader(nullptr);
        for (auto x : o) if (x) x->Release();
        say("AT", made + failed, failed);
    }
    for (IUnknown* x : {(IUnknown*)q, (IUnknown*)cube, (IUnknown*)flat, (IUnknown*)decl, (IUnknown*)ps, (IUnknown*)vs, (IUnknown*)ps2, (IUnknown*)vs2, (IUnknown*)d, (IUnknown*)a}) x->Release();
    say("DONE", made, failed);
    return 0;
}

// ---- the driver's Vulkan cache ----
struct Cache { std::set<std::pair<uint64_t, uint64_t>> keys; uint64_t bytes = 0; int files = 0; };
inline Cache cache(const std::vector<fs::path>& folders) {  // *.toc: 32 bytes, and 24 for each entry: key of 16, place and size
    Cache c;
    for (auto& folder : folders) {
        std::error_code e;
        for (fs::recursive_directory_iterator i(folder, fs::directory_options::skip_permission_denied, e), end; !e && i != end; i.increment(e)) {
            std::error_code x;
            if (!i->is_regular_file(x)) continue;
            c.bytes += i->file_size(x);
            c.files++;
            if (i->path().extension() != L".toc") continue;
            Bytes b = read(i->path());
            for (size_t k = 32; k + 24 <= b.size(); k += 24) { std::pair<uint64_t, uint64_t> y; memcpy(&y.first, &b[k], 8); memcpy(&y.second, &b[k + 8], 8); if (y.first || y.second) c.keys.insert(y); }
        }
    }
    return c;
}

// What an exe is: `bits` 0 (not one), 32 or 64, and which versions of DirectX it names.
struct Program { int bits = 0; bool nine = false, newer = false; };
inline Program look(const fs::path& exe) {
    Program r;
    Bytes b = read(exe);
    if (b.size() < 0x200 || b[0] != 'M' || b[1] != 'Z' || u32(&b[60]) > b.size() - 64 || memcmp(&b[u32(&b[60])], "PE", 4)) return r;
    uint32_t machine = u32(&b[u32(&b[60]) + 4]) & 0xFFFF;
    r.bits = machine == 0x14C ? 32 : machine == 0x8664 ? 64 : 0;
    for (size_t i = 0; i + 10 < b.size(); i++) {
        const uint8_t* q = (const uint8_t*)memchr(&b[i], '3', b.size() - 10 - i);
        if (!q) break;
        i = q - b.data();
        if (!i || (q[1] | 32) != 'd' || (q[-1] | 32) != 'd') continue;
        r.nine |= !_strnicmp((const char*)q + 2, "9.dll", 5);
        r.newer |= !_strnicmp((const char*)q + 2, "11.dll", 6) || !_strnicmp((const char*)q + 2, "10.dll", 6);
    }
    return r;
}
// Unreal Engine 3 games cooked for DirectX 9 bring their shaders of model 3 in files named like this, in a CookedPC... folder
inline bool isLibrary(std::wstring n) {
    for (auto& c : n) c = (wchar_t)towlower(c);
    return n.find(L"shadercache") != std::wstring::npos && n.find(L"d3d-sm3") != std::wstring::npos;
}
// Or, for Rockstar's engine (RAGE), its .fxc files: there the programs are not compressed.
inline std::vector<fs::path> packages(const fs::path& game, bool rage = false) {
    std::vector<fs::path> r;
    std::vector<const wchar_t*> kinds = {L".upk", L".bin", L".xxx", L".u", L".pcc", L".umap", L".udk", L".sfm"};
    if (rage) kinds = {L".fxc"};
    std::error_code e;
    for (fs::recursive_directory_iterator i(game, fs::directory_options::skip_permission_denied, e), end; !e && i != end; i.increment(e)) {
        std::error_code x;
        if (!i->is_regular_file(x)) continue;
        std::wstring k = i->path().extension().wstring();
        for (auto s : kinds) if (!_wcsicmp(k.c_str(), s)) r.push_back(i->path());
    }
    std::sort(r.begin(), r.end());
    return r;
}
}  // namespace dx9
