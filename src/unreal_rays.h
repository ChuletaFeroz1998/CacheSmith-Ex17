// Ray tracing in Unreal 4.26 to 5.4 (not 5.5 and later: their root signatures have parts the game itself decides). The game does not compile its ray tracing pipeline in one piece: it first makes a
// "collection" of its own for every shader and then joins them, which is quick. The collections are what takes time, and
// everything in them is known: the names come from the shader's hash, the sizes are fixed, and the root signature
// depends on how many resources the shader uses.
// rays.bin, written with the plan: [u32 count] count x [u32 shader][u32 1 = the engine's][8 bytes of its hash]
#pragma once
#include "red_rays.h"

namespace unrealrays {
using unreal::raysKnown;
using namespace worker12;
enum { GEN = 6, MISS = 7, HIT = 8, CALL = 9 };
struct Ray { uint32_t shader, engine; uint64_t hash; };
static_assert(sizeof(Ray) == 16, "as in rays.bin");

// What each shader says before its code: the resource table (a number and some lists) and the names of its functions:
// the main one, any hit and intersection. Kuro adds 8 bytes, as Unreal 5 does: the last 4 with the size of the payload.
inline bool namesIn(const uint8_t* b, size_t code, std::string (&out)[3], uint32_t& payload) {
    payload = 0;
    size_t at = 4;
    for (int lists = 0; lists <= 12 && at + 4 <= code; lists++) {
        size_t p = at;
        bool ok = true;
        for (int i = 0; i < 3 && ok; i++) {
            out[i].clear();
            ok = p + 4 <= code;
            if (!ok) break;
            uint32_t n = dxbc::u32(b + p);
            p += 4;
            ok = n < 512 && n <= code - p && n != 1;
            if (!ok || !n) continue;
            ok = !b[p + n - 1];
            for (uint32_t k = 0; ok && k + 1 < n; k++) ok = b[p + k] > 32 && b[p + k] < 127;
            if (ok) out[i].assign((const char*)b + p, n - 1);
            p += n;
        }
        if (ok && !out[0].empty() && (p == code || (code - p == 8 && dxbc::u32(b + p + 4) <= 256))) {
            payload = p == code ? 64 : std::max<uint32_t>(dxbc::u32(b + p + 4), 32);
            return true;
        }
        uint32_t n = dxbc::u32(b + at);
        if (n > (code - at - 4) / 4) return false;
        at += 4 + 4 * (size_t)n;
    }
    return false;
}

// What `learnRays` finds out (see main.cpp). In text: "way;payloads of the engine's;payload of the materials'".
struct Match {
    enum { CLOSED = 1, THREAD = 2, DEEP = 4, MAPS = 8,  // pipelines that cannot grow; NVIDIA's extensions set for the thread; two levels; opacity micromaps
           PLAIN = 16, TABLES = 32, FOUR = 64, SLOT = 128 };  // 5.x: no diagnostic buffer; resources only through tables; four numbers for the triangle, not six; NVIDIA's table
    enum { SIX = 256, OLD = 512, BEFORE = 1024, FIRST = 2048, MORE = 4096, SWEEP = 1 << 20 };  // games with fixed buffers: six numbers, not eight; the triangle as before 5.5. MORE * n: n fixed buffers after the last one seen
    // BEFORE, FIRST: NVIDIA's table goes before the diagnostic buffer, or before the fixed ones too. SWEEP: see `attempt`
    unsigned way = 0, material = 0;  // 0: the one the shader says
    std::vector<unsigned> engine;    // the same
    std::string text() const {
        std::string s = std::to_string(way) + ";";
        for (size_t i = 0; i < engine.size(); i++) s += (i ? "," : "") + std::to_string(engine[i]);
        return s + ";" + std::to_string(material);
    }
    bool parse(const char* t) {
        Match r;
        char* e;
        r.way = (unsigned)strtoul(t, &e, 10);
        if (e == t || *e != ';') return false;
        for (t = e + 1; *t && *t != ';';) {
            unsigned long v = strtoul(t, &e, 10);
            if (e == t || v > 4096) return false;
            r.engine.push_back((unsigned)v);
            t = *e == ',' ? e + 1 : e;
            if (*e != ',' && *e != ';') return false;
        }
        if (*t != ';') return false;
        r.material = (unsigned)strtoul(t + 1, &e, 10);
        if (e == t + 1 || r.material > 4096) return false;
        *this = r;
        return true;
    }
};

// The buffers in space 4 that a shader uses: from Unreal 5.5 on (Silver Palace, a 5.4, has it too) the ones that all the
// ray tracing shaders share, such as Scene and View, are always in the same place of the global root signature.
inline void fixedIn(const Body& d, std::map<unsigned, std::string>& found) {
    uint32_t len = 0;
    const uint8_t* r = dxbc::chunk(d.code, d.size, "RDAT", &len);
    if (!r || len < 8) return;
    const uint32_t parts = dxbc::u32(r + 4);
    const uint8_t *names = nullptr, *list = nullptr;
    uint32_t namesSize = 0, listSize = 0;
    for (uint32_t i = 0; i < parts && i < 32 && 12 + 4 * i <= len; i++) {
        const uint32_t at = dxbc::u32(r + 8 + 4 * i);
        if (at > len - 8) return;
        const uint32_t type = dxbc::u32(r + at), size = dxbc::u32(r + at + 4);
        if (size > len - 8 - at) return;
        if (type == 1) { names = r + at + 8; namesSize = size; }
        if (type == 3) { list = r + at + 8; listSize = size; }
    }
    if (!names || !list || listSize < 8) return;
    const uint32_t n = dxbc::u32(list), step = dxbc::u32(list + 4);
    if (step < 32 || n > (listSize - 8) / step) return;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* x = list + 8 + i * step;
        const uint32_t slot = dxbc::u32(x + 16), name = dxbc::u32(x + 24);
        if (dxbc::u32(x) != 2 || dxbc::u32(x + 12) != 4 || slot >= 16 || name >= namesSize) continue;
        found.emplace(slot, std::string((const char*)names + name, strnlen((const char*)names + name, namesSize - name)));
    }
}

// The biggest payload that the functions of a shader say they take: Black Myth: Wukong (5.0) has some over the usual 64.
inline uint32_t payloadIn(const Body& d) {
    uint32_t len = 0, most = 0;
    const uint8_t* r = dxbc::chunk(d.code, d.size, "RDAT", &len);
    if (!r || len < 8) return 0;
    for (uint32_t i = 0, parts = dxbc::u32(r + 4); i < parts && i < 32 && 12 + 4 * i <= len; i++) {
        const uint32_t at = dxbc::u32(r + 8 + 4 * i);
        if (at > len - 8) break;
        const uint32_t type = dxbc::u32(r + at), size = dxbc::u32(r + at + 4);
        if (size > len - 8 - at) break;
        if (type != 4 || size < 8) continue;
        const uint32_t n = dxbc::u32(r + at + 8), step = dxbc::u32(r + at + 12);
        if (step < 24 || n > (size - 8) / step) break;
        for (uint32_t k = 0; k < n; k++) most = std::max(most, dxbc::u32(r + at + 16 + k * step + 20));
    }
    return most <= 4096 ? (most + 3) & ~3u : 0;
}
// Everything a shader of these uses, to explain why one is rejected.
inline std::string usedBy(const Body& d) {
    uint32_t len = 0;
    const uint8_t* r = dxbc::chunk(d.code, d.size, "RDAT", &len);
    std::string out;
    if (!r || len < 8) return out;
    for (uint32_t i = 0, parts = dxbc::u32(r + 4); i < parts && i < 32 && 12 + 4 * i <= len; i++) {
        const uint32_t at = dxbc::u32(r + 8 + 4 * i);
        if (at > len - 8) break;
        const uint32_t type = dxbc::u32(r + at), size = dxbc::u32(r + at + 4);
        if (size > len - 8 - at) break;
        if (type != 3 || size < 8) continue;
        const uint32_t n = dxbc::u32(r + at + 8), step = dxbc::u32(r + at + 12);
        if (step < 32 || n > (size - 8) / step) break;
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t* x = r + at + 16 + k * step;
            char t[64];
            snprintf(t, sizeof t, " %c%u-%d,space%u", "tubs"[dxbc::u32(x) & 3], dxbc::u32(x + 16), (int)dxbc::u32(x + 20), dxbc::u32(x + 12));
            out += t;
        }
    }
    return out;
}

// Whether some of the engine's use NVIDIA's extensions in a place of their own (u0, space 1001): then the global root
// signature has a table for them.
inline bool nvidiaIn(Job& job, Gpu& gpu, const std::vector<Ray>& list) {
    if (!job.rules) return false;
    Maker reader(job, gpu);
    for (auto& x : list) {
        if (x.shader >= job.shaders.size() || !x.engine || job.shaders[x.shader].stage != GEN) continue;
        Bytes b;
        Body code;
        try { if (reader.fetch(job.shaders[x.shader], b, code) && code.code && usedBy(code).find(" u0-0,space1001") != std::string::npos) return true; } catch (std::exception&) {}
    }
    return false;
}

struct Rays {
    unsigned fixed = 0;  // how many of those buffers
    unsigned way = 0;
    Gpu& gpu;
    Com<ID3D12Device5> dev;
    bool additions = false;
    unsigned bindless = 0;  // 5.x: 0x400 and 0x800, if its ray tracing shaders reach resources and samplers without tables
    ID3D12RootSignature *global = nullptr, *empty = nullptr;
    std::map<std::array<unsigned, 5>, ID3D12RootSignature*> locals;
    std::mutex m;
    Rays(Gpu& g) : gpu(g) {}

    ID3D12RootSignature* make(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d) {
        Com<ID3DBlob> blob, error;
        ID3D12RootSignature* r = nullptr;
        if (SUCCEEDED(gpu.serialize(&d, blob.out(), error.out()))) gpu.dev->CreateRootSignature(1, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&r);
        return r;
    }
    // Local ones start with the triangle's data: index buffer, vertex buffer and four numbers, in space 2.
    ID3D12RootSignature* root(bool local, unsigned srvs, unsigned samplers, unsigned uavs, unsigned cbs, bool numbers = false) {
        const bool t3 = gpu.tier >= D3D12_RESOURCE_BINDING_TIER_3;
        const int loose = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
        std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
        std::vector<D3D12_ROOT_PARAMETER1> params;
        ranges.reserve(6);  // the parameters point into it
        UINT space = local ? 0 : 1;
        const bool newer = fixed && !(way & Match::OLD);
        if (local && newer) {  // as in 5.5 without tables: only numbers, two of them being where the triangle's buffers are
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants = {0, 2, way & Match::FOUR ? 4u : way & Match::SIX ? 6u : 8u};
            params.push_back(p);
        } else if (local) {
            for (UINT i = 0; i < 2; i++) {
                D3D12_ROOT_PARAMETER1 p = {};
                p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                p.Descriptor = {i, 2, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
                params.push_back(p);
            }
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants = {0, 2, (gpu.rules == 1 || gpu.rules == 4 || way & Match::SIX) && !(way & Match::FOUR) ? 6u : 4u};  // from 5.1 on, also the first triangle and the first instance
            params.push_back(p);
        }
        auto table = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT n, int flags, UINT from = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) {
            if (!n) return;
            ranges.push_back({type, n, 0, space, (D3D12_DESCRIPTOR_RANGE_FLAGS)flags, from});
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {1, &ranges.back()};
            params.push_back(p);
        };
        const int still = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE | loose, free = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE | (t3 ? loose : 0);
        auto buffer = [&](UINT i) {
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p.Descriptor = {i, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC};
            params.push_back(p);
        };
        const bool more = gpu.kuro && !local;  // Wuthering Waves: its own resources, in space 77, and at the end NVIDIA's extensions
        if (more) {
            space = 77;
            table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, free);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, still);
            buffer(2);
            buffer(1);
            space = 1;
        }
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvs, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE | loose);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, samplers, loose);
        table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, uavs, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE | (t3 ? loose : 0));
        for (UINT i = 0; i < cbs && i < 16; i++) buffer(i);
        auto nvidia = [&](unsigned where) {
            if (!gpu.rules || local || !(way & Match::SLOT) || (way & (Match::BEFORE | Match::FIRST)) != where) return;
            space = 1001;
            table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0);
            space = 1;
        };
        nvidia(Match::FIRST);
        if (fixed && !local) {
            space = 4;
            for (UINT i = 0; i < fixed + way / Match::MORE % 8 && i < 16; i++) buffer(i);
            space = 1;
        }
        if (numbers) {  // the "root constants" of the shader
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants = {0, 3, 4};
            params.push_back(p);
        }
        nvidia(Match::BEFORE);
        if (gpu.rules && !local && !(way & Match::PLAIN)) {  // Unreal's diagnostic buffer
            D3D12_ROOT_PARAMETER1 p = {};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            p.Descriptor = {0, 999, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
            params.push_back(p);
        }
        nvidia(0);
        if (more) {
            space = 1001;
            table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0);
        }
        D3D12_STATIC_SAMPLER_DESC samplers6[6] = {};
        static const D3D12_FILTER filters[3] = {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_LINEAR};
        for (UINT i = 0; i < 6; i++) {
            D3D12_STATIC_SAMPLER_DESC& s = samplers6[i];
            s.Filter = filters[i / 2];
            s.AddressU = s.AddressV = s.AddressW = i % 2 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            s.MaxAnisotropy = 1;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            s.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            s.MaxLOD = 3.402823466e+38f;
            s.ShaderRegister = i;
            s.RegisterSpace = 1000;
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1 = {(UINT)params.size(), params.empty() ? nullptr : params.data(), local ? 0u : 6u, local ? nullptr : samplers6,
                      local ? D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE : (D3D12_ROOT_SIGNATURE_FLAGS)(way & Match::TABLES ? 0 : bindless)};
        return make(d);
    }
    bool open() {
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o = {};
        gpu.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o);
        if (o.RaytracingTier < D3D12_RAYTRACING_TIER_1_0 || FAILED(gpu.dev->QueryInterface(__uuidof(ID3D12Device5), (void**)dev.out()))) return false;
        additions = o.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
        global = root(false, 64, unreal::manySamplers(gpu.rules) ? 32 : 16, 16, 16);
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE;
        empty = make(d);
        return global && empty;
    }
    ID3D12RootSignature* localFor(const PlanShader& s) {
        std::lock_guard<std::mutex> guard(m);
        auto it = locals.emplace(std::array<unsigned, 5>{s.srvs, s.samplers, s.uavs, s.cbs, gpu.rules && s.flags & 16 ? 1u : 0u}, nullptr);
        if (it.second) it.first->second = root(true, s.srvs, s.samplers, s.uavs, s.cbs, gpu.rules && s.flags & 16);
        return it.first->second;
    }

    HRESULT create(const PlanShader& s, uint64_t hash, const Body& code, const std::string (&names)[3], UINT payload, ID3D12StateObject** out) {
        ID3D12RootSignature* local = s.stage == GEN ? empty : localFor(s);
        if (!local) return E_FAIL;
        auto name = [&](const wchar_t* kind) { wchar_t t[48]; swprintf(t, 48, L"%ls_%016llx", kind, (unsigned long long)hash); return std::wstring(t); };
        std::wstring from[3], to[3], group = name(s.stage == GEN ? L"RayGen" : s.stage == MISS ? L"Miss" : s.stage == HIT ? L"HitGroup" : L"Callable");
        UINT n = 0;
        D3D12_HIT_GROUP_DESC hit = {};
        static const wchar_t* const kinds[3] = {L"CHS", L"AHS", L"IS"};
        for (int i = 0; i < (s.stage == HIT ? 3 : 1); i++) {
            if (names[i].empty()) continue;
            from[n] = std::wstring(names[i].begin(), names[i].end());
            to[n] = s.stage == HIT ? name(kinds[i]) : group;
            (i == 0 ? hit.ClosestHitShaderImport : i == 1 ? hit.AnyHitShaderImport : hit.IntersectionShaderImport) = to[n].c_str();
            n++;
        }
        hit.HitGroupExport = group.c_str();
        hit.Type = names[2].empty() ? D3D12_HIT_GROUP_TYPE_TRIANGLES : D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE;
        D3D12_EXPORT_DESC exports[3] = {};
        LPCWSTR all[3] = {};
        for (UINT i = 0; i < n; i++) { all[i] = to[i].c_str(); exports[i] = {all[i], from[i].c_str(), D3D12_EXPORT_FLAG_NONE}; }
        D3D12_DXIL_LIBRARY_DESC library = {{code.code, code.size}, n, exports};
        D3D12_RAYTRACING_SHADER_CONFIG sizes = {payload, 8};
        D3D12_RAYTRACING_PIPELINE_CONFIG depth = {way & Match::DEEP ? 2u : 1u};
        D3D12_STATE_OBJECT_CONFIG config = {additions && !(way & Match::CLOSED) ? D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS : D3D12_STATE_OBJECT_FLAG_NONE};
        D3D12_GLOBAL_ROOT_SIGNATURE g = {global};
        D3D12_LOCAL_ROOT_SIGNATURE l = {local};
        D3D12_STATE_SUBOBJECT parts[12];  // in the game's order
        D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION sized = {&parts[1], n, all}, rooted[3];
        UINT k = 0;
        auto put = [&](D3D12_STATE_SUBOBJECT_TYPE type, const void* d) { parts[k++] = {type, d}; };
        put(D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library);
        put(D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sizes);
        put(D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &sized);
        if (s.stage == HIT) put(D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hit);
        put(D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &depth);
        put(D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &config);
        put(D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &g);
        const UINT where = k;
        put(D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &l);
        for (UINT i = 0; i < n; i++) {
            rooted[i] = {&parts[where], 1, &all[i]};
            put(D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &rooted[i]);
        }
        D3D12_STATE_OBJECT_DESC d = {D3D12_STATE_OBJECT_TYPE_COLLECTION, k, parts};
        return dev->CreateStateObject(&d, __uuidof(ID3D12StateObject), (void**)out);
    }
};

inline unsigned freely(const Job& job, const std::vector<Ray>& list) {
    unsigned r = 0;
    if (job.rules) for (auto& x : list) if (x.shader < job.shaders.size()) r |= (job.shaders[x.shader].flags & 2 ? 0x400 : 0) | (job.shaders[x.shader].flags & 4 ? 0x800 : 0);
    return r;
}
// Looks for the fixed buffers in the engine's shaders and in some of the materials'.
inline std::map<unsigned, std::string> fixedOf(Job& job, Gpu& gpu, const std::vector<Ray>& list) {
    std::map<unsigned, std::string> found;
    if (!job.rules) return found;
    Maker reader(job, gpu);
    unsigned turn = 0;
    for (auto& x : list) {
        if (x.shader >= job.shaders.size() || (!x.engine && turn++ % 16)) continue;
        Bytes b;
        Body code;
        try { if (reader.fetch(job.shaders[x.shader], b, code) && code.code) fixedIn(code, found); } catch (std::exception&) {}
    }
    return found;
}
// Creates some of them to see whether they are the game's: `payloads`, one after another, of every shader of the engine's
// or, with `materials`, of that many of the others. Says "TRIED created total".
inline int attempt(const wchar_t* path, const Spec& spec, const Match& match, unsigned materials, bool (*pretend)(Gpu&, Rays&) = nullptr) {
    Job job;
    std::vector<uint8_t> raw;
    if (!job.open(path) || !raysKnown(job.rules) || !worker::readFile((folderOf(path) + L"rays.bin").c_str(), raw) || raw.size() < 4) return 2;
    std::vector<Ray> all(dxbc::u32(raw.data())), list;
    if (raw.size() != 4 + sizeof(Ray) * all.size()) return 2;
    if (!all.empty()) memcpy(all.data(), &raw[4], raw.size() - 4);
    for (auto& r : all) if (r.shader < job.shaders.size() && !r.engine == (materials != 0)) list.push_back(r);
    if (materials && list.size() > materials) {
        std::vector<Ray> some;
        for (size_t i = 0; i < materials; i++) some.push_back(list[i * list.size() / materials]);
        list.swap(some);
    }
    Gpu gpu;
    gpu.follow(job.rules, job.kuro);
    gpu.spec = spec;
    gpu.game = job.game();
    if (int e = pretend ? 0 : gpu.open()) return e;
    // With SWEEP, each shader is created with every form that the root signatures may have, to test at once all that does not
    // depend on the process.
    const auto fixed = fixedOf(job, gpu, all);
    std::vector<unsigned> forms;
    if (match.way & Match::SWEEP) {
        for (unsigned table : {0, (int)Match::SLOT, Match::SLOT | Match::BEFORE, Match::SLOT | Match::FIRST})
            for (unsigned plain : {0, (int)Match::PLAIN}) {
                if (fixed.empty() && table & Match::FIRST) continue;  // the same as before the diagnostic buffer
                if (plain && table & Match::BEFORE) continue;         // there is none
                for (unsigned numbers : fixed.empty() ? std::vector<unsigned>{0, job.rules == 3 ? (unsigned)Match::SIX : (unsigned)Match::FOUR} : std::vector<unsigned>{0, Match::SIX, Match::OLD}) forms.push_back((match.way & ~Match::SWEEP) | table | plain | numbers);
            }
    } else forms = {match.way};
    std::vector<std::unique_ptr<Rays>> each;
    for (unsigned form : forms) {
        each.emplace_back(new Rays(gpu));
        each.back()->way = form;
        each.back()->bindless = freely(job, all);
        each.back()->fixed = fixed.empty() ? 0 : fixed.rbegin()->first + 1;
        if (!(pretend ? pretend(gpu, *each.back()) : each.back()->open())) return 9;
    }
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    std::atomic<size_t> next{0};
    std::atomic<unsigned> made{0}, total{0};
    const std::vector<unsigned> payloads = materials ? std::vector<unsigned>{match.material} : match.engine;
    auto work = [&] {
        Maker reader(job, gpu);
        if (match.way & Match::THREAD) gpu.nvapi.local(gpu.dev, 0, 1001);
        for (size_t i; (i = next++) < list.size();) {
            const PlanShader& s = job.shaders[list[i].shader];
            Bytes b;
            Body code;
            std::string names[3];
            uint32_t own = 0;
            try { if (!reader.fetch(s, b, code) || !namesIn(b.data(), code.code - b.data(), names, own)) continue; } catch (std::exception&) { continue; }
            if (job.rules) own = std::max(own, payloadIn(code));
            for (unsigned payload : payloads) for (auto& rays : each) {
                ID3D12StateObject* object = nullptr;
                total++;
                made += SUCCEEDED(rays->create(s, list[i].hash, code, names, payload ? payload : own, &object)) && object;  // they stay until the process ends
            }
        }
    };
    std::vector<std::thread> t;
    for (int k = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 24)); k--;) t.emplace_back(work);
    for (auto& x : t) x.join();
    uint64_t size = redrays::cacheBytes();
    for (int i = 0, still = 0; i < 120 && still < 6; i++) {
        Sleep(500);
        uint64_t now = redrays::cacheBytes();
        still = now == size ? still + 1 : 0;
        size = now;
    }
    if (spec.aftermath) worker::say("AFTERMATH %u %u\n", (unsigned)gpu.aftermath.dumps, (unsigned)gpu.aftermath.device);
    if (spec.extra & 0xE0000) worker::say("NVAPI %u %u\n", (unsigned)gpu.nvapi.told[0], (unsigned)gpu.nvapi.told[1]);
    worker::say("TRIED %u %u\n", made.load(), total.load());
    return 0;
}

// Compiles them, from number `first` on. Says "RAYS done total" and adds to rays.txt.
// `pretend`: only for tests, in place of the graphics card.
inline int run(const wchar_t* path, unsigned first, const Spec* spec = nullptr, bool (*pretend)(Gpu&, Rays&) = nullptr, const Match* match = nullptr) {
    Job job;
    std::vector<uint8_t> raw;
    if (!job.open(path) || !raysKnown(job.rules) || !worker::readFile((folderOf(path) + L"rays.bin").c_str(), raw) || raw.size() < 4) return 2;
    uint32_t total = dxbc::u32(raw.data());
    if (raw.size() != 4 + sizeof(Ray) * (size_t)total) return 2;
    std::vector<Ray> list(total);
    if (total) memcpy(list.data(), &raw[4], raw.size() - 4);
    for (auto& r : list) if (r.shader >= job.shaders.size()) return 2;
    FILE* f = _wfopen((folderOf(path) + L"rays.txt").c_str(), first ? L"ab" : L"wb");
    if (!f) return 6;
    struct Close { FILE* f; ~Close() { worker::closeSafely(f); } } close{f};
    Gpu gpu;
    gpu.follow(job.rules, job.kuro);
    if (spec) gpu.spec = *spec;
    gpu.game = job.game();
    if (int e = pretend ? 0 : gpu.open()) { fprintf(f, "DirectX 12 did not start (%d)\n", e); return e; }
    Rays rays(gpu);
    if (match) rays.way = match->way;
    else if (nvidiaIn(job, gpu, list)) rays.way = Match::SLOT | Match::BEFORE;  // as in Silver Palace, until `learnRays` finds out
    rays.bindless = freely(job, list);
    const auto fixed = fixedOf(job, gpu, list);
    rays.fixed = fixed.empty() ? 0 : fixed.rbegin()->first + 1;
    if (!first) for (auto& x : fixed) fprintf(f, "Fixed buffer %u: %s\n", x.first, x.second.c_str());
    if (!(pretend ? pretend(gpu, rays) : rays.open())) {
        fprintf(f, "This graphics card has no ray tracing\n");
        worker::say("RAYS %u %u\n", 0u, 0u);
        return 0;
    }
    if (first) fprintf(f, "\nIt stopped; going on from %u\n", first);
    fprintf(f, "Ray tracing shaders: %u. Pipelines can grow: %s\n", total, rays.additions ? "yes" : "no");
    fflush(f);
    std::atomic<unsigned> next{first}, done{first}, bad{0}, unread{0}, small{0}, made{0};
    std::mutex m;
    std::map<std::string, unsigned> why;
    std::vector<std::pair<unsigned, uint32_t>> slow;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 24));
    auto work = [&] {
        Maker reader(job, gpu);
        if (rays.way & Match::THREAD) gpu.nvapi.local(gpu.dev, 0, 1001);
        std::vector<ID3D12StateObject*> kept(64, nullptr);  // the driver finishes them in the background while they exist
        size_t turn = 0;
        for (unsigned i; (i = next++) < total; done++) {
            const PlanShader& s = job.shaders[list[i].shader];
            Bytes b;
            Body code;
            std::string names[3];
            bool ok = false;
            uint32_t own = 0;
            try { ok = reader.fetch(s, b, code) && namesIn(b.data(), code.code - b.data(), names, own); } catch (std::exception&) {}
            if (!ok) { unread++; continue; }
            if (job.rules) own = std::max(own, payloadIn(code));
            std::vector<UINT> payloads = {(UINT)own, 12u};
            if (job.rules) payloads.pop_back();  // 5.x: the shader says its own
            if (match && list[i].engine && !match->engine.empty()) {
                payloads.clear();
                for (unsigned p : match->engine) payloads.push_back(p ? p : own);
                own = payloads[0];
            } else if (match && !list[i].engine && match->material) payloads = {own = match->material};
            const bool learned = match && (list[i].engine ? !match->engine.empty() : match->material != 0);
            for (UINT payload : payloads) {
                if (!learned && payload == 12 && own != 12 && (!list[i].engine || own != 64)) break;  // only a few of the engine's are used with the small one
                LARGE_INTEGER a, z;
                QueryPerformanceCounter(&a);
                ID3D12StateObject* object = nullptr;
                HRESULT hr = rays.create(s, list[i].hash, code, names, payload, &object);
                QueryPerformanceCounter(&z);
                unsigned ms = (unsigned)((z.QuadPart - a.QuadPart) * 1000 / hz.QuadPart);
                if (SUCCEEDED(hr) && object) {
                    made++;
                    small += payload == 12 && own != 12;
                    if (kept[turn % 64]) kept[turn % 64]->Release();
                    kept[turn++ % 64] = object;
                } else if (payload == own) {
                    bad++;
                    char t[80];
                    snprintf(t, sizeof t, "stage %u, payload %u, error 0x%08lX", s.stage, payload, (unsigned long)hr);
                    std::lock_guard<std::mutex> guard(m);
                    if (bad <= 40) fprintf(f, "Rejected %016llx %s:%s\n", (unsigned long long)list[i].hash, names[0].c_str(), usedBy(code).c_str());
                    if (!why[t]++) fprintf(f, "First rejected with %s: shader %016llx %s %s %s\n", t, (unsigned long long)list[i].hash, names[0].c_str(), names[1].c_str(), names[2].c_str());
                }
                if (ms >= 100) { std::lock_guard<std::mutex> guard(m); slow.push_back({ms, i}); }
            }
        }
        // Those left in `kept` stay until the process ends.
    };
    std::atomic<bool> stop{false};
    std::thread talk([&] { while (!stop) { worker::say("RAYS %u %u\n", std::min<unsigned>(done, total ? total - 1 : 0), total); Sleep(150); } });
    std::vector<std::thread> t;
    for (int k = 0; k < threads; k++) t.emplace_back(work);
    for (auto& x : t) x.join();
    uint64_t size = redrays::cacheBytes();  // until the driver stops writing for 6 seconds, or for a minute and a half
    for (int i = 0, still = 0; i < 180 && still < 12; i++) {
        Sleep(500);
        uint64_t now = redrays::cacheBytes();
        still = now == size ? still + 1 : 0;
        size = now;
    }
    stop = true;
    talk.join();
    fprintf(f, "\nCreated %u (%u of them with the small payload), rejected %u, not read %u\n", made.load(), small.load(), bad.load(), unread.load());
    for (auto& w : why) fprintf(f, "  %6u  %s\n", w.second, w.first.c_str());
    std::sort(slow.rbegin(), slow.rend());
    fprintf(f, "Took 100 ms or more: %zu\n", slow.size());
    for (size_t i = 0; i < slow.size() && i < 20; i++) fprintf(f, "  %u ms  %016llx\n", slow[i].first, (unsigned long long)list[slow[i].second].hash);
    worker::say("RAYS %u %u\n", total, total);
    worker::say("RAYSBAD %u %u\n", bad + unread, total);
    return 0;
}
}  // namespace unrealrays
