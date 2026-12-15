// Precompiler process. It runs as a copy of this program named like the game, so the
// NVIDIA driver files the results under the game's name.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdio>
#include <map>
#include "dxbc.h"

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

inline void say(const char* fmt, unsigned a, unsigned b) {
    char line[128];
    int n = snprintf(line, sizeof line, fmt, a, b);
    DWORD w;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, n, &w, nullptr);
}

// pack format: repeated [uint32 size][DXBC bytes]
inline int run(const wchar_t* pack, unsigned first) {
    std::vector<uint8_t> data;
    if (!readFile(pack, data)) return 2;

    Com<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)factory.out()))) return 3;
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
    D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0}, got;
    if (FAILED(D3D11CreateDevice(adapter.p, adapter.p ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                 nullptr, 0, want, 1, D3D11_SDK_VERSION, dev.out(), &got, ctx.out())))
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
    auto wait = [&] {
        ctx->End(fence);
        ctx->Flush();
        BOOL done = FALSE;
        while (ctx->GetData(fence, &done, sizeof done, 0) == S_FALSE) Sleep(1);
    };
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

    unsigned index = 0, errors = 0;
    for (size_t at = 0; at + 4 <= data.size(); index++) {
        uint32_t size = dxbc::u32(&data[at]);
        const uint8_t* b = &data[at + 4];
        at += 4 + (size_t)size;
        if (at > data.size()) break;
        if (index < first) continue;
        say("AT %u %u\n", index, errors);

        dxbc::Stage st = dxbc::stage(b, size);
        bool ok = true;
        HRESULT hr = S_OK;
        const char* step = "create";
        prepare();
        if (st == dxbc::PS) {
            Com<ID3D11PixelShader> ps;
            ok = SUCCEEDED(hr = dev->CreatePixelShader(b, size, nullptr, ps.out()));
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
                    ctx->Draw(3, 0);
                }
            }
        } else if (st == dxbc::VS) {
            Com<ID3D11VertexShader> vs;
            ok = SUCCEEDED(hr = dev->CreateVertexShader(b, size, nullptr, vs.out()));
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
                if (ok) ctx->Draw(3, 0);
            }
        } else if (st == dxbc::CS) {
            Com<ID3D11ComputeShader> cs;
            ok = SUCCEEDED(hr = dev->CreateComputeShader(b, size, nullptr, cs.out()));
            if (ok) { ctx->CSSetShader(cs, nullptr, 0); ctx->Dispatch(1, 1, 1); }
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
            wait();
            if (FAILED(dev->GetDeviceRemovedReason())) return 7;
        }
    }
    ctx->ClearState();
    wait();
    for (auto& h : helpers) if (h.second) h.second->Release();
    say("DONE %u %u\n", index, errors);
    return 0;
}
}  // namespace worker
