// Ray tracing in Battlefield V, as the game makes it (from a recording of 26 December 2026): a collection for each hit group (a closest hit
// shader, and some with an any hit one) and for each shader of the system, named with the identifiers of its files; then it joins them.
// The names count: they are part of what the driver goes by. See frost_plan.h for where all of it comes from.
#pragma once
#include "unreal_rays.h"

namespace frostrays {
using namespace worker12;
using frostbite::Ray;
inline std::wstring text(const std::array<uint8_t, 16>& g) {
    wchar_t t[40];
    swprintf(t, 40, L"%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", dxbc::u32(&g[0]), dxbc::u32(&g[4]) & 0xffff, dxbc::u32(&g[4]) >> 16, g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return t;
}
struct Names { std::wstring group, first, any; };  // as the game writes them: the last two identifiers are always the same
inline Names names(const Ray& y, bool hit) {
    Names n;
    n.group = text(y.name) + (y.any != NOTHING ? text(y.anyName) : L"") + (y.system ? L"B0848C12-607B-D8B4-4070-F46BBD5AB06C00000000-0000-0000-0000-000000000000" : L"464A97A8-C940-F6C7-F4B8-81D5141E84BA2034BB8E-86DA-86BA-5E6F-463FBC735A83");
    n.first = hit ? L"ClosestHitShader_" + n.group : n.group;
    n.any = L"AnyHitShader_" + n.group;
    return n;
}
struct Maker {
    Com<ID3D12Device5> dev;
    ID3D12RootSignature* roots[4] = {};  // as in RAY_ROOTS
    bool open(Gpu& gpu) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o = {};
        gpu.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o);
        if (o.RaytracingTier < D3D12_RAYTRACING_TIER_1_0 || FAILED(gpu.dev->QueryInterface(__uuidof(ID3D12Device5), (void**)dev.out()))) return false;
        for (int i = 0; i < 4; i++) {
            std::string b;
            for (const char* p = frostbite::RAY_ROOTS[i]; *p; p += 2) { const char two[3] = {p[0], p[1], 0}; b += (char)strtoul(two, nullptr, 16); }
            if (FAILED(gpu.dev->CreateRootSignature(0, b.data(), b.size(), __uuidof(ID3D12RootSignature), (void**)&roots[i]))) return false;
        }
        return true;
    }
    HRESULT make(const Ray& y, const Body& code, const Body& any, ID3D12StateObject** out) {
        frostbite::Function f, g;
        if (!frostbite::function(code.code, code.size, f) || (y.any != NOTHING && !frostbite::function(any.code, any.size, g))) return E_INVALIDARG;
        const bool hit = f.kind == 10;
        const Names n = names(y, hit);
        const std::wstring one(f.name.begin(), f.name.end()), two(g.name.begin(), g.name.end());
        D3D12_RAYTRACING_PIPELINE_CONFIG depth = {1};
        D3D12_RAYTRACING_SHADER_CONFIG sizes = {20, 8};
        D3D12_GLOBAL_ROOT_SIGNATURE global = {roots[y.system ? 0 : 2]};
        D3D12_LOCAL_ROOT_SIGNATURE local = {roots[y.system ? 1 : 3]};
        D3D12_EXPORT_DESC first = {n.first.c_str(), one.c_str(), D3D12_EXPORT_FLAG_NONE}, second = {n.any.c_str(), two.c_str(), D3D12_EXPORT_FLAG_NONE};
        D3D12_DXIL_LIBRARY_DESC library = {{code.code, code.size}, 1, &first}, other = {{any.code, any.size}, 1, &second};
        D3D12_HIT_GROUP_DESC group = {n.group.c_str(), D3D12_HIT_GROUP_TYPE_TRIANGLES, y.any != NOTHING ? n.any.c_str() : nullptr, n.first.c_str(), nullptr};
        D3D12_STATE_SUBOBJECT parts[7];  // in the game's order
        UINT k = 0;
        parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &depth};
        parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sizes};
        parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global};
        parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &local};
        parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library};
        if (hit) parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &group};
        if (y.any != NOTHING) parts[k++] = {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &other};
        D3D12_STATE_OBJECT_DESC d = {D3D12_STATE_OBJECT_TYPE_COLLECTION, k, parts};
        return dev->CreateStateObject(&d, __uuidof(ID3D12StateObject), (void**)out);
    }
};

// Compiles them, from number `first` on. Says "RAYS done total" and adds to rays.txt. `pretend`: only for tests.
inline int run(const wchar_t* path, unsigned first, bool (*pretend)(Gpu&, Maker&) = nullptr) {
    Job job;
    std::vector<uint8_t> raw;
    if (!job.open(path) || job.rules != frostbite::OURS || !worker::readFile((folderOf(path) + L"rays.bin").c_str(), raw) || raw.size() < 4) return 2;
    const uint32_t total = dxbc::u32(raw.data());
    if (raw.size() != 4 + sizeof(Ray) * (size_t)total) return 2;
    std::vector<Ray> list(total);
    if (total) memcpy(list.data(), &raw[4], raw.size() - 4);
    for (auto& y : list) if (y.shader >= job.shaders.size() || (y.any != NOTHING && y.any >= job.shaders.size())) return 2;
    FILE* f = _wfopen((folderOf(path) + L"rays.txt").c_str(), first ? L"ab" : L"wb");
    if (!f) return 6;
    struct Close { FILE* f; ~Close() { worker::closeSafely(f); } } close{f};
    Gpu gpu;
    gpu.follow(job.rules, false);
    gpu.game = job.game();
    if (int e = pretend ? 0 : gpu.open()) { fprintf(f, "DirectX 12 did not start (%d)\n", e); return e; }
    Maker maker;
    if (!(pretend ? pretend(gpu, maker) : maker.open(gpu))) {
        fprintf(f, "This graphics card has no ray tracing\n");
        worker::say("RAYS %u %u\n", 0u, 0u);
        return 0;
    }
    if (first) fprintf(f, "\nIt stopped; going on from %u\n", first);
    fprintf(f, "Ray tracing collections: %u\n", total);
    fflush(f);
    std::atomic<unsigned> next{first}, done{first}, bad{0}, unread{0}, made{0};
    std::mutex m;
    std::map<std::string, unsigned> why;
    std::vector<unsigned> times;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    auto work = [&] {
        worker12::Maker reader(job, gpu);
        std::vector<ID3D12StateObject*> kept(64, nullptr);
        size_t turn = 0;
        for (unsigned i; (i = next++) < total; done++) {
            const Ray& y = list[i];
            Bytes b, c;
            Body code, any;
            bool ok = false;
            try { ok = reader.fetch(job.shaders[y.shader], b, code) && code.code && (y.any == NOTHING || (reader.fetch(job.shaders[y.any], c, any) && any.code)); } catch (std::exception&) {}
            if (!ok) { unread++; continue; }
            LARGE_INTEGER a, z;
            QueryPerformanceCounter(&a);
            ID3D12StateObject* object = nullptr;
            const HRESULT hr = maker.make(y, code, any, &object);
            QueryPerformanceCounter(&z);
            std::lock_guard<std::mutex> guard(m);
            times.push_back((unsigned)((z.QuadPart - a.QuadPart) * 1000 / hz.QuadPart));
            if (SUCCEEDED(hr) && object) {
                made++;
                if (kept[turn % 64]) kept[turn % 64]->Release();
                kept[turn++ % 64] = object;
            } else {
                bad++;
                char t[80];
                snprintf(t, sizeof t, "stage %u, error 0x%08lX", job.shaders[y.shader].stage, (unsigned long)hr);
                if (!why[t]++) fprintf(f, "First rejected with %s: %ls\n", t, names(y, false).group.c_str());
            }
        }
    };
    std::atomic<bool> stop{false};
    std::thread talk([&] { while (!stop) { worker::say("RAYS %u %u\n", std::min<unsigned>(done, total ? total - 1 : 0), total); Sleep(150); } });
    std::vector<std::thread> t;
    for (int k = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 24)); k--;) t.emplace_back(work);
    for (auto& x : t) x.join();
    uint64_t size = redrays::cacheBytes();  // until the driver stops writing for 6 seconds, or for a minute and a half
    for (int i = 0, still = 0; i < (pretend ? 1 : 180) && still < 12; i++) {
        Sleep(500);
        const uint64_t now = redrays::cacheBytes();
        still = now == size ? still + 1 : 0;
        size = now;
    }
    stop = true;
    talk.join();
    std::sort(times.begin(), times.end());
    fprintf(f, "\nCreated %u, rejected %u, not read %u\n", made.load(), bad.load(), unread.load());
    for (auto& w : why) fprintf(f, "  %6u  %s\n", w.second, w.first.c_str());
    if (!times.empty()) fprintf(f, "Milliseconds each: half of them up to %u, 9 of 10 up to %u, the slowest %u\n", times[times.size() / 2], times[times.size() * 9 / 10], times.back());
    worker::say("RAYS %u %u\n", total, total);
    worker::say("RAYSBAD %u %u\n", bad + unread, total);
    return 0;
}
}  // namespace frostrays
