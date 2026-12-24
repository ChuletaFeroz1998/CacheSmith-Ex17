// The DirectX 12 plan of a Unity game: which shaders go together and what each one uses, so that worker12.h creates the
// same pipelines as Unity. Checked against a recording of PEAK (Unity 6000.3): its 215 different pipelines have the
// root signature made here from the shaders alone, and its 203 pairs are among those planned.
#pragma once
#include "dxbc.h"
#include "unity_files.h"
#include "unreal_plan.h"
#include <array>
#include <map>

namespace unityplan {
namespace fs = std::filesystem;
static const unsigned RULES = 200;  // PlanHeader::rules
using unreal::PlanShader; using unreal::PlanItem; using unreal::PlanHeader; using unreal::NOTHING;
using unreal::SV; using unreal::SH; using unreal::SD; using unreal::SP; using unreal::SG; using unreal::SC;

struct Link { std::string name; uint32_t index, reg; uint8_t mask; uint32_t type; };
using Links = std::vector<Link>;

inline const uint8_t* code(const uint8_t* b, size_t size, uint32_t& len) {
    const uint8_t* c = dxbc::chunk(b, size, "SHEX", &len);
    return c ? c : dxbc::chunk(b, size, "SHDR", &len);
}
// What a shader of models 4 and 5 takes in or gives out. `in`: ISGN, else OSGN, each with its newer forms.
inline Links links(const uint8_t* b, size_t size, bool in) {
    Links out;
    uint32_t len = 0, stride = 24, lead = 0;
    const uint8_t* c = dxbc::chunk(b, size, in ? "ISGN" : "OSGN", &len);
    if (!c && !in) { c = dxbc::chunk(b, size, "OSG5", &len); stride = 28; lead = 4; }
    if (!c) { c = dxbc::chunk(b, size, in ? "ISG1" : "OSG1", &len); stride = 32; lead = 4; }
    if (!c || len < 8) return out;
    uint32_t n = dxbc::u32(c);
    if (n > 128 || 8ull + (uint64_t)n * stride > len) return out;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = c + 8 + i * stride + lead;
        uint32_t at = dxbc::u32(e);
        if (at >= len) continue;
        Link l;
        l.name.assign((const char*)c + at, strnlen((const char*)c + at, len - at));
        for (char& x : l.name) x = (char)toupper((unsigned char)x);
        l.index = dxbc::u32(e + 4); l.type = dxbc::u32(e + 12); l.reg = dxbc::u32(e + 16); l.mask = e[20];
        out.push_back(l);
    }
    return out;
}
// Can the stage that gives `from` be followed by the one that takes `to`? Windows wants all that is declared, used or not:
// this is what tells the 2852 pipelines of PEAK it rejected from the other 10523.
inline bool fits(const Links& from, const Links& to) {
    for (const Link& t : to) {
        if (t.name == "SV_ISFRONTFACE" || t.name == "SV_PRIMITIVEID" || t.name == "SV_SAMPLEINDEX") continue;  // made on the way
        bool found = false;
        for (const Link& f : from) {
            if (f.name != t.name || f.index != t.index) continue;
            if (f.reg != t.reg || f.type != t.type || (t.mask & ~f.mask)) return false;
            found = true;
            break;
        }
        if (!found) return false;
    }
    return true;
}
// How many registers of each kind it declares: constant buffers, textures, UAVs, samplers. `gaps`: not all in a row.
inline std::array<uint8_t, 4> uses(const uint8_t* b, size_t size, bool& gaps) {
    uint32_t top[4] = {}, count[4] = {}, len = 0;
    const uint8_t* c = code(b, size, len);
    size_t n = c ? len / 4 : 0;
    auto w = [&](size_t i) { return dxbc::u32(c + 4 * i); };
    for (size_t i = 2; i < n;) {
        uint32_t op = w(i) & 0x7ff, length = w(i) >> 24 & 0x7f;
        if (op == 53) { uint32_t k = i + 1 < n ? w(i + 1) : 0; if (k < 2) break; i += k; continue; }  // a table of constants
        int kind = op == 0x59 ? 0 : op == 0x58 || op == 0xa1 || op == 0xa2 ? 1 : op == 0x9c || op == 0x9d || op == 0x9e ? 2 : op == 0x5a ? 3 : -1;
        if (kind >= 0 && i + 2 < n) { top[kind] = std::max(top[kind], w(i + 2) + 1); count[kind]++; }
        i += std::max(length, 1u);
    }
    std::array<uint8_t, 4> r;
    for (int k = 0; k < 4; k++) { r[k] = (uint8_t)std::min(top[k], 255u); gaps |= top[k] != count[k]; }
    return r;
}

struct Result { unsigned shaders = 0, items = 0; std::string error; };

// `pack`: every shader after its length, as unity::extract leaves them. `groups`: the shaders of each Shader object.
inline Result plan(const fs::path& pack, const std::vector<std::vector<uint32_t>>& groups, const fs::path& work, const std::atomic<bool>& cancel) {
    Result result;
    std::ifstream f(pack, std::ios::binary);
    std::vector<PlanShader> shaders;
    std::vector<std::array<uint8_t, 4>> shape;
    std::vector<uint32_t> in, out;  // numbers of `kinds`
    std::vector<Links> kinds;
    std::map<std::string, uint32_t> known;
    auto kind = [&](const Links& l) {
        std::string key;
        for (const Link& x : l) key += x.name + ":" + std::to_string(x.index) + ":" + std::to_string(x.reg) + ":" + std::to_string(x.mask) + ":" + std::to_string(x.type) + ";";
        auto it = known.emplace(key, (uint32_t)kinds.size());
        if (it.second) kinds.push_back(l);
        return it.first->second;
    };
    static const uint8_t stages[6] = {SP, SV, SG, SH, SD, SC};  // from dxbc::Stage
    unsigned gaps = 0, counts[6] = {};
    uint64_t at = 0;
    std::vector<uint8_t> b;
    for (uint32_t size; !cancel && f.read((char*)&size, 4); at += 4ull + size) {
        b.resize(size);
        if (!f.read((char*)b.data(), size)) break;
        int s = dxbc::stage(b.data(), size);
        PlanShader p = {};
        p.at = at + 4;
        p.size = p.plain = size;
        p.stage = s >= 0 && s < 6 ? stages[s] : 255;
        bool gap = false;
        auto u = uses(b.data(), size, gap);
        gaps += gap;
        p.cbs = u[0]; p.srvs = u[1]; p.uavs = u[2]; p.samplers = u[3];
        if (p.stage < 6) counts[p.stage]++;
        shaders.push_back(p);
        shape.push_back(u);
        in.push_back(kind(links(b.data(), size, true)));
        out.push_back(kind(links(b.data(), size, false)));
    }
    std::map<std::pair<uint32_t, uint32_t>, bool> fit;
    auto follows = [&](uint32_t a, uint32_t c) {
        auto it = fit.emplace(std::make_pair(out[a], in[c]), false);
        if (it.second) it.first->second = fits(kinds[out[a]], kinds[in[c]]);
        return it.first->second;
    };
    // A shader is compiled again only for another root signature, which depends on what all the stages use.
    std::vector<PlanItem> items;
    std::set<std::pair<uint32_t, std::string>> done;
    auto add = [&](const PlanItem& t) {
        std::string root;
        for (uint32_t s : t.s) { if (s != NOTHING) root.append((const char*)shape[s].data(), 4); root += s != NOTHING ? '1' : '0'; }
        bool fresh = false;
        for (uint32_t s : t.s) if (s != NOTHING) fresh |= done.emplace(s, root).second;
        if (fresh) items.push_back(t);
    };
    unsigned lonely = 0;
    for (auto& g : groups) {
        if (cancel) break;
        std::vector<uint32_t> of[6];
        for (uint32_t s : g) if (s < shaders.size() && shaders[s].stage < 6) of[shaders[s].stage].push_back(s);
        for (uint32_t s : of[SC]) { PlanItem t; for (uint32_t& x : t.s) x = NOTHING; t.s[0] = s; add(t); }
        // Alike shaders of one stage, so as not to look at every pair of thousands.
        auto classes = [&](const std::vector<uint32_t>& v) {
            std::map<std::tuple<std::array<uint8_t, 4>, uint32_t, uint32_t>, std::vector<uint32_t>> m;
            for (uint32_t s : v) m[std::make_tuple(shape[s], in[s], out[s])].push_back(s);
            std::vector<std::vector<uint32_t>> r;
            for (auto& x : m) r.push_back(std::move(x.second));
            return r;
        };
        auto vs = classes(of[SV]), hs = classes(of[SH]), ds = classes(of[SD]), gs = classes(of[SG]), ps = classes(of[SP]);
        std::vector<bool> paired(ps.size());
        // Every shader of every class of a chain that fits, with the fewest pipelines.
        auto chain = [&](const std::vector<uint32_t>* v, const std::vector<uint32_t>* h, const std::vector<uint32_t>* d, const std::vector<uint32_t>* e, const std::vector<uint32_t>* p) {
            size_t most = 0;
            for (auto* x : {v, h, d, e, p}) if (x) most = std::max(most, x->size());
            for (size_t i = 0; i < most; i++) {
                PlanItem t;
                auto pick = [&](const std::vector<uint32_t>* x) { return x ? (*x)[i % x->size()] : NOTHING; };
                t.s[SV] = pick(v); t.s[SH] = pick(h); t.s[SD] = pick(d); t.s[SG] = pick(e); t.s[SP] = pick(p);
                add(t);
            }
        };
        for (auto& v : vs) {
            auto last = [&](const std::vector<uint32_t>* h, const std::vector<uint32_t>* d, const std::vector<uint32_t>* e) {
                uint32_t from = e ? (*e)[0] : d ? (*d)[0] : v[0];
                bool any = false;
                for (size_t i = 0; i < ps.size(); i++) if (follows(from, ps[i][0])) { chain(&v, h, d, e, &ps[i]); paired[i] = any = true; }
                if (!any && ps.empty()) chain(&v, h, d, e, nullptr);
            };
            last(nullptr, nullptr, nullptr);
            for (auto& e : gs) if (follows(v[0], e[0])) last(nullptr, nullptr, &e);
            for (auto& h : hs) if (follows(v[0], h[0]))
                for (auto& d : ds) if (follows(h[0], d[0])) {
                    last(&h, &d, nullptr);
                    for (auto& e : gs) if (follows(d[0], e[0])) last(&h, &d, &e);
                }
        }
        for (size_t i = 0; i < ps.size(); i++) if (!paired[i]) lonely += (unsigned)ps[i].size();
    }
    auto openFile = [&](const char* name) {
#ifdef _WIN32
        return _wfopen((work / name).c_str(), L"wb");
#else
        return fopen((work / name).c_str(), "wb");
#endif
    };
    if (FILE* r = openFile("plan.txt")) {
        static const char* names[6] = {"vertex", "hull", "domain", "pixel", "geometry", "compute"};
        std::vector<bool> used(shaders.size());
        unsigned unused[6] = {};
        for (auto& t : items) for (uint32_t s : t.s) if (s != NOTHING) used[s] = true;
        for (size_t i = 0; i < shaders.size(); i++) if (shaders[i].stage < 6 && !used[i]) unused[shaders[i].stage]++;
        fprintf(r, "Unity, DirectX 12\n\nstage      shaders   left out of the plan\n");
        for (int i = 0; i < 6; i++) if (counts[i]) fprintf(r, "%-9s %8u %8u\n", names[i], counts[i], unused[i]);
        fprintf(r, "\nShader objects: %zu\nRegisters not in a row: %u shaders\nPixel shaders without a vertex shader that fits, counted in every object: %u\nPlan: %zu pipelines\n", groups.size(), gaps, lonely, items.size());
        fclose(r);
    }
    FILE* bin = openFile("plan.bin");
    if (!bin) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {unreal::PLAN_MAGIC, 1, (uint32_t)shaders.size(), 0, (uint32_t)items.size(), 0, RULES, {}};
    auto name = pack.u8string();
    uint32_t n = (uint32_t)name.size();
    bool ok = fwrite(&head, sizeof head, 1, bin) == 1 && fwrite(&n, 4, 1, bin) == 1 && fwrite(name.data(), 1, n, bin) == n;
    ok &= shaders.empty() || fwrite(shaders.data(), sizeof(PlanShader), shaders.size(), bin) == shaders.size();
    ok &= items.empty() || fwrite(items.data(), sizeof(PlanItem), items.size(), bin) == items.size();
    ok = !fclose(bin) && ok;
    if (!ok) result.error = "Disk full: cannot save the plan";
    else if (items.empty() && !cancel) result.error = "No pipelines could be planned";
    result.shaders = (unsigned)shaders.size();
    result.items = (unsigned)items.size();
    return result;
}
}  // namespace unityplan
