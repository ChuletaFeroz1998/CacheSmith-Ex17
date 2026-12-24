// Ray tracing pipelines of REDengine 4 (Cyberpunk 2077). When it starts, and whatever its settings say, the game creates
// a collection with the shaders for what a ray hits, and then the pipelines that use it; the same is done here, in the
// same way. Each library in staticshader_final.cache has a header with all that is not in the shaders:
//   "CPOS", u8 (0), u8 1 = collection, u8 exports, u8 hit groups, u64 which exports are hit groups,
//   u32 where the names are, u32 where the library is, u8 recursion, u8 payload, u8 attributes
// Names are UTF-16: one per export, or three for a hit group (closest hit, any hit, the group's own).
#pragma once
#include "worker12.h"

namespace redrays {
using namespace worker12;

struct Group { uint32_t hits; bool reorders; std::vector<uint32_t> pipelines; };
// The techniques, by the id the game gives to their names. `reorders`: only for GPUs that can reorder threads.
inline const std::vector<Group>& groups() {
    static const std::vector<Group> g = {
        {0x6cdee74a, false, {0xa453f1b6, 0x19003369}},
        {0xd3179b64, false, {0xd89cbc1e, 0x07ebbe91}},
        {0xfcba30ad, false, {0x0f6401de, 0xcd489af1, 0x3830deb8, 0x55093bc5, 0x06382f82, 0x79180347, 0x2d555b3b, 0x5fc4b3b9, 0x870399f6, 0x41c8fdf1, 0x835b9ee0, 0x664059aa, 0xa451fd3c, 0xfbf71c20, 0x137c680b, 0x6407d196, 0xdfc3f2b4, 0xfc2eda82}},
        {0xfcba30ad, true, {0xd029715c, 0x8c96651f, 0x075786da, 0x66f1778d, 0xa7cf851f, 0x8e051458, 0x93bda89e, 0x0f6101d9, 0x084186a3, 0x6b28ff7f, 0xbef3160c, 0xa535d9f5, 0x1933841a, 0x477a210c, 0x2564784d, 0xbc8b4edf, 0x7ec480b0, 0xfb38cb06, 0x2590ba0d, 0x184225ea, 0xaf633f9f, 0x8c9e4470, 0x213f1ec6, 0x4fae1323, 0xe8433911, 0x0fbfa46e, 0x339e54a8}},
        {0xc77064e4, false, {0x5b94cce7, 0xc201ccd3, 0xc77de721, 0x6125b06a, 0x0b78351c, 0x41327538, 0x69242036, 0x81b01654, 0x94ea5410, 0x971e8627, 0x4741fc24, 0x6620c0e6, 0x407cfbae, 0x09439d34, 0x4a84abbc, 0xfda1acb1, 0x564851b0, 0xbfb9beb8, 0xf0fc5b4b, 0xd716cb8d, 0xc2ca1865, 0x40aaaf1e, 0xee982a2f, 0xb138afa7, 0xd3b55ee6}},
    };
    return g;
}

struct Library {
    bool collection = false;
    const uint8_t* code = nullptr;
    size_t size = 0;
    UINT recursion = 1, payload = 0, attributes = 8;
    struct Hit { const wchar_t *closest, *any, *name; };
    std::vector<Hit> hits;
    std::vector<std::wstring> keep;
};
// `p`: the whole thing, header included. False if it is not as expected.
inline bool parse(const uint8_t* p, size_t size, Library& out) {
    if (size < 64 || memcmp(p, "CPOS", 4) || p[4]) return false;
    uint32_t names = dxbc::u32(p + 16), code = dxbc::u32(p + 20);
    uint64_t which;
    memcpy(&which, p + 8, 8);
    if (names < 27 || code < names || code > size - 32 || memcmp(p + code, "DXBC", 4) || p[6] > 64) return false;
    out.collection = p[5] != 0;
    out.recursion = p[24]; out.payload = p[25]; out.attributes = p[26];
    out.code = p + code;
    out.size = size - code;
    size_t at = names;
    auto next = [&](std::wstring& s) {
        s.clear();
        for (; at + 2 <= code; at += 2) {
            wchar_t c = (wchar_t)(p[at] | p[at + 1] << 8);
            if (!c) { at += 2; return true; }
            s += c;
        }
        return false;
    };
    out.keep.reserve(p[6] * 3);  // the hit groups point into it
    for (unsigned i = 0; i < p[6]; i++) {
        bool hit = which >> i & 1;
        size_t first = out.keep.size();
        for (int k = 0; k < (hit ? 3 : 1); k++) {
            std::wstring s;
            if (!next(s)) return false;
            out.keep.push_back(s);
        }
        auto name = [&](size_t k) { return out.keep[first + k].empty() ? nullptr : out.keep[first + k].c_str(); };
        if (hit) out.hits.push_back({name(0), name(1), name(2)});
        if (!name(hit ? 2 : 0)) return false;
    }
    return true;
}

// Technique id -> its library, inside the file. In the table: [u32 id][u64 vertex][u64 pixel][u64 compute][u64 library];
// before each library: [u64 id][u32 size].
inline std::map<uint32_t, std::pair<size_t, size_t>> find(const Bytes& d) {
    std::map<uint64_t, std::pair<size_t, size_t>> libraries;
    size_t table = d.size();
    for (size_t i = 12; i + 64 <= d.size(); i++) {
        const uint8_t* at = (const uint8_t*)memchr(&d[i], 'C', d.size() - 63 - i);
        if (!at) break;
        i = at - d.data();
        uint32_t n = dxbc::u32(at - 4);
        if (memcmp(at, "CPOS", 4) || n < 64 || n > d.size() - i) continue;
        uint64_t id;
        memcpy(&id, at - 12, 8);
        libraries[id] = {i, n};
        table = std::min(table, i);
        i += n - 1;
    }
    std::set<uint32_t> wanted;
    for (auto& g : groups()) { wanted.insert(g.hits); wanted.insert(g.pipelines.begin(), g.pipelines.end()); }
    std::map<uint32_t, std::pair<size_t, size_t>> out;
    for (size_t i = 28; i + 8 <= table; i++) {
        uint64_t id;
        memcpy(&id, &d[i], 8);
        auto l = libraries.find(id);
        if (l == libraries.end()) continue;
        uint32_t name = dxbc::u32(&d[i - 28]);
        if (wanted.count(name)) out.emplace(name, l->second);
    }
    return out;
}

struct Maker {
    Com<ID3D12Device5> dev;
    ID3D12RootSignature *global = nullptr, *local = nullptr;
    bool tier11 = false;
    int(__cdecl* slot)(IUnknown*, uint32_t, uint32_t) = nullptr;

    HRESULT make(const Library& l, ID3D12StateObject* collection, ID3D12StateObject** out) {
        D3D12_RAYTRACING_PIPELINE_CONFIG config = {l.recursion};
        D3D12_RAYTRACING_PIPELINE_CONFIG1 config1 = {l.recursion, D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES};
        D3D12_RAYTRACING_SHADER_CONFIG shader = {l.payload, l.attributes};
        D3D12_GLOBAL_ROOT_SIGNATURE g = {global};
        D3D12_LOCAL_ROOT_SIGNATURE r = {local};
        D3D12_DXIL_LIBRARY_DESC library = {{l.code, l.size}, 0, nullptr};
        std::vector<D3D12_HIT_GROUP_DESC> hits;
        for (auto& h : l.hits) hits.push_back({h.name, D3D12_HIT_GROUP_TYPE_TRIANGLES, h.any, h.closest, nullptr});
        D3D12_EXISTING_COLLECTION_DESC existing = {collection, 0, nullptr};
        std::vector<D3D12_STATE_SUBOBJECT> parts;  // in the game's order
        if (tier11) parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1, &config1});
        else parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &config});
        parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shader});
        parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &g});
        parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &r});
        parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library});
        for (auto& h : hits) parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h});
        if (collection) parts.push_back({D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &existing});
        D3D12_STATE_OBJECT_DESC d = {l.collection ? D3D12_STATE_OBJECT_TYPE_COLLECTION : D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, (UINT)parts.size(), parts.data()};
        if (slot) slot(dev, 14, 0);  // where the shaders keep NVIDIA's extensions; only for this thread
        HRESULT hr = dev->CreateStateObject(&d, __uuidof(ID3D12StateObject), (void**)out);
        if (slot) slot(dev, 0xffffffffu, 0);
        return hr;
    }
};

// Bytes in use in the driver's cache for this program: its files say so after their first 8 bytes.
inline uint64_t cacheBytes() {
    wchar_t self[MAX_PATH] = L"", local[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::string name = lower(fs::path(self).filename().string());
    uint64_t sum = 0;
    std::error_code ec;
    for (auto& x : fs::directory_iterator(fs::path(local) / "NVIDIA" / "DXCache", ec)) {
        HANDLE f = x.path().extension() == ".nvph" ? CreateFileW(x.path().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr) : INVALID_HANDLE_VALUE;
        if (f == INVALID_HANDLE_VALUE) continue;
        char head[320] = {};
        DWORD got = 0;
        uint64_t used;
        if (ReadFile(f, head, sizeof head, &got, nullptr) && got == sizeof head && !memcmp(head, "nvph", 4) && name.size() < 300 && !memcmp(head + 17, name.c_str(), name.size() + 1)) {
            memcpy(&used, head + 8, 8);
            sum += used;
        }
        CloseHandle(f);
    }
    return sum;
}

// Compiles them all. Says "RAYS done total" and leaves rays.txt. Nothing to do is not an error.
inline int run(const wchar_t* path) {
    Job job;
    if (!job.open(path) || job.rules != redengine::RULES || job.paks.size() < 2) return 2;
    Bytes d;
    if (!worker::readFile(job.paks[1].wstring().c_str(), d)) return 2;
    FILE* f = _wfopen((folderOf(path) + L"rays.txt").c_str(), L"wb");
    if (!f) return 6;
    struct Close { FILE* f; ~Close() { worker::closeSafely(f); } } close{f};
    auto where = find(d);
    Gpu gpu;
    gpu.follow(job.rules);
    if (int e = gpu.open()) { fprintf(f, "DirectX 12 did not start (%d)\n", e); return e; }
    Maker maker;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o = {};
    gpu.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o);
    if (o.RaytracingTier < D3D12_RAYTRACING_TIER_1_0 || FAILED(gpu.dev->QueryInterface(__uuidof(ID3D12Device5), (void**)maker.dev.out()))) {
        fprintf(f, "This graphics card has no ray tracing\n");
        worker::say("RAYS %u %u\n", 0u, 0u);
        return 0;
    }
    maker.tier11 = o.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;

    // The same calls to NVIDIA's library as the game (identifiers and layout from NVIDIA's public nvapi headers, MIT).
    HMODULE dll = GetModuleHandleW(L"nvapi64.dll");
    auto query = dll ? (void*(__cdecl*)(uint32_t))(void*)GetProcAddress(dll, "nvapi_QueryInterface") : nullptr;
    auto caps = query ? (int(__cdecl*)(IUnknown*, int, void*, size_t))query(0x85a6c2a0) : nullptr;
    auto options = query ? (int(__cdecl*)(IUnknown*, const void*))query(0x5c607a27) : nullptr;
    maker.slot = query ? (int(__cdecl*)(IUnknown*, uint32_t, uint32_t))query(0x43d867c0) : nullptr;
    uint32_t reorder = 0, micromaps = 0;
    if (caps && caps(gpu.dev, 0, &reorder, sizeof reorder)) reorder = 0;
    if (caps && caps(gpu.dev, 1, &micromaps, sizeof micromaps)) micromaps = 0;
    uint32_t wanted[2] = {8 | 1 << 16, 1};  // version; 1 = opacity micromaps
    int set = micromaps & 1 && options ? options(maker.dev, wanted) : -1;
    fprintf(f, "Ray tracing tier %d, thread reordering %u, opacity micromaps %u (set: %d)\n\n", (int)o.RaytracingTier, reorder & 1, micromaps & 1, set);

    maker.global = gpu.redRoot(true).made;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[1].Descriptor.ShaderRegister = 1;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants.Num32BitValues = 4;
    p[0].Descriptor.RegisterSpace = p[1].Descriptor.RegisterSpace = p[2].Constants.RegisterSpace = 200;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC v = {};
    v.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    v.Desc_1_0 = {3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE};
    Com<ID3DBlob> blob, error;
    Com<ID3D12RootSignature> local;
    if (!maker.global || FAILED(gpu.serialize(&v, blob.out(), error.out())) ||
        FAILED(gpu.dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)local.out()))) {
        fprintf(f, "The root signatures could not be created\n");
        return 4;
    }
    maker.local = local;

    // First the collections, then the pipelines that need them.
    struct Work { uint32_t name; int group; };
    std::vector<Work> first, second;
    std::map<uint32_t, int> made;
    std::vector<Com<ID3D12StateObject>> collections(groups().size());
    std::vector<int> from(groups().size());
    for (size_t i = 0; i < groups().size(); i++) {
        const Group& g = groups()[i];
        from[i] = made.emplace(g.hits, (int)i).first->second;
        if (from[i] == (int)i) first.push_back({g.hits, (int)i});
        if (g.reorders && !(reorder & 1)) continue;
        for (uint32_t t : g.pipelines) second.push_back({t, from[i]});
    }
    std::vector<Com<ID3D12StateObject>> objects(second.size());
    const unsigned total = (unsigned)(first.size() + second.size());
    std::atomic<unsigned> done{0}, bad{0};
    std::mutex m;
    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 12));  // each one takes a lot of memory
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    auto go = [&](const std::vector<Work>& list, bool hits) {
        std::atomic<size_t> next{0};
        std::vector<std::thread> t;
        for (int k = 0; k < threads; k++) t.emplace_back([&] {
            for (size_t i; (i = next++) < list.size(); done++) {
                const Work& w = list[i];
                auto at = where.find(w.name);
                Library l;
                HRESULT hr = E_FAIL;
                LARGE_INTEGER a, b, hz;
                QueryPerformanceCounter(&a);
                bool ok = at != where.end() && parse(&d[at->second.first], at->second.second, l) && l.collection == hits;
                if (ok && (hits || collections[w.group].p)) hr = maker.make(l, hits ? nullptr : collections[w.group].p, hits ? collections[w.group].out() : objects[i].out());
                QueryPerformanceCounter(&b);
                QueryPerformanceFrequency(&hz);
                if (FAILED(hr)) bad++;
                std::lock_guard<std::mutex> guard(m);
                fprintf(f, "%s %08x: %s 0x%08lX, %lld ms\n", hits ? "hits    " : "pipeline", w.name, !ok ? "not as expected" : FAILED(hr) ? "rejected" : "created",
                        (unsigned long)hr, (b.QuadPart - a.QuadPart) * 1000 / hz.QuadPart);
                fflush(f);
            }
        });
        for (auto& x : t) x.join();
    };
    std::atomic<bool> stop{false};
    std::thread talk([&] { while (!stop) { worker::say("RAYS %u %u\n", done, total); Sleep(150); } });
    go(first, true);
    go(second, false);
    // The driver goes on improving them in the background while they exist: until it stops writing, 12 seconds, or for a minute and a half.
    uint64_t size = cacheBytes();
    for (int i = 0, still = 0; i < 180 && still < 24; i++) {
        Sleep(500);
        uint64_t now = cacheBytes();
        still = now == size ? still + 1 : 0;
        size = now;
    }
    stop = true;
    talk.join();
    wchar_t self[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    unsigned kept = 0;
    for (auto& e : cacheEntries(lower(fs::path(self).filename().string()))) kept += e.type == 0x21;
    if (FILE* c = _wfopen((folderOf(path) + L"rays_cache.txt").c_str(), L"wb")) { fprintf(c, "%u\n", kept); fclose(c); }
    fprintf(f, "\n%u of %u created, %u shaders in the cache\n", total - bad, total, kept);
    worker::say("RAYS %u %u\n", total, total);
    worker::say("RAYSBAD %u %u\n", bad, total);
    return 0;
}
}  // namespace redrays
