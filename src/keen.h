// Enshrouded (Keen Games' own engine, Vulkan). `enshrouded.kfc` is an index; `enshrouded.kfc_resources`, the resources in
// Zstandard blocks; the .dat files, the contents they point to. Nothing is encrypted. The resource `keen::GpcResource`
// describes every pipeline in full, and `keen::VfxResource` the compute shaders of the effects, which share one layout.
// Positions and names of the fields come from the type descriptions inside enshrouded.exe.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include "zstd.h"

namespace keen {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
struct Code { unsigned file = 0; uint64_t at = 0; uint32_t size = 0; };
struct Sampler { uint8_t v[8]; };
struct Binding { uint8_t type; uint16_t stages; bool partial; uint32_t count; };
struct Set { std::vector<Binding> bindings; std::vector<Sampler> samplers; };
struct Layout { std::vector<unsigned> sets; bool bindless = false, rays = false; uint32_t pushType = 0; uint16_t pushStages = 0; uint32_t pushSize = 0; };
struct Stage { unsigned bit; std::string entry; Code code; };  // bit: the engine's own number
struct Target { uint8_t format, mask, v[6]; };
struct Pipe {
    std::string name;
    unsigned layout = 0;
    bool compute = true, effect = false;
    std::vector<Stage> stages;
    // Graphics
    std::vector<Target> targets;
    std::vector<std::pair<uint8_t, uint8_t>> vertex;  // id, format
    uint8_t depth = 0, samples = 1, primitive = 0, patch = 0, cull = 0, fill = 0, winding = 0, perSample = 0, alphaToCoverage = 0, compare = 0, depthWrite = 0;
    float bias = 0, slope = 0;
    uint64_t weight() const { uint64_t n = 0; for (auto& s : stages) n += s.code.size; return n; }
};
struct Plan { std::vector<Set> sets; std::vector<Layout> layouts; std::vector<Pipe> pipes; unsigned general = 0, effects = 0; };

inline bool readAll(const fs::path& p, Bytes& d) {
    std::error_code ec;
    uint64_t n = fs::file_size(p, ec);
#ifdef _WIN32
    FILE* f = ec || n > 2000000000ull ? nullptr : _wfopen(p.c_str(), L"rb");
#else
    FILE* f = ec || n > 2000000000ull ? nullptr : fopen(p.c_str(), "rb");
#endif
    if (!f) return false;
    d.resize((size_t)n);
    bool ok = !n || fread(d.data(), 1, d.size(), f) == d.size();
    fclose(f);
    return ok;
}

struct Span {
    const uint8_t* d = nullptr;
    size_t n = 0;
    const uint8_t* at(size_t o, size_t len) const { if (o > n || len > n - o) throw std::runtime_error("the game's files are not as expected"); return d + o; }
    template <class T> T get(size_t o) const { T v; memcpy(&v, at(o, sizeof v), sizeof v); return v; }
    uint32_t u32(size_t o) const { return get<uint32_t>(o); }
    uint8_t u8(size_t o) const { return *at(o, 1); }
    // Lists and texts: where they start, counted from here, and how many there are.
    size_t list(size_t o, uint32_t& count, size_t each) const { count = u32(o + 4); size_t p = o + u32(o); if (count) at(p, (size_t)count * each); return count ? p : 0; }
    std::string text(size_t o) const { uint32_t c; size_t p = list(o, c, 1); return c ? std::string((const char*)d + p, c) : std::string(); }
};
inline uint32_t typeHash(const char* s) { uint32_t h = 0x811c9dc5u; while (*s) h = (h ^ (uint8_t)*s++) * 0x1000193u; return h; }

// What the push constants of a shader take, or 0.
inline uint32_t pushSize(const uint32_t* w, size_t n) {
    struct Type { int kind; uint32_t a, b; std::vector<uint32_t> members; };
    std::map<uint32_t, Type> types;
    std::map<uint32_t, uint32_t> constants, strides;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> offsets;
    uint32_t pointer = 0;
    for (size_t i = 5; i < n;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > n - i) return 0;
        const uint32_t* a = w + i + 1;
        if (op == 54) break;  // the first function: no more types
        if ((op == 21 || op == 22) && len > 2) types[a[0]] = {0, a[1] / 8, 0, {}};
        else if ((op == 23 || op == 24) && len > 3) types[a[0]] = {1, a[1], a[2], {}};
        else if (op == 28 && len > 3) types[a[0]] = {2, a[1], a[2], {}};
        else if (op == 30) types[a[0]] = {3, 0, 0, std::vector<uint32_t>(a + 1, a + len - 1)};
        else if (op == 32 && len > 3) types[a[0]] = {4, a[2], 0, {}};
        else if (op == 43 && len > 3) constants[a[1]] = a[2];
        else if (op == 59 && len > 3 && a[2] == 9) pointer = a[0];
        else if (op == 71 && len > 3 && a[1] == 6) strides[a[0]] = a[2];
        else if (op == 72 && len > 4 && a[2] == 35) offsets[{a[0], a[1]}] = a[3];
        i += len;
    }
    struct Measure {
        std::map<uint32_t, Type>& types; std::map<uint32_t, uint32_t>&constants, &strides; std::map<std::pair<uint32_t, uint32_t>, uint32_t>& offsets;
        uint32_t operator()(uint32_t t, int deep) {
            if (deep > 16 || !types.count(t)) return 0;
            Type& q = types[t];
            if (q.kind == 0) return q.a;
            if (q.kind == 1) return (*this)(q.a, deep + 1) * q.b;
            if (q.kind == 2) return (strides.count(t) ? strides[t] : (*this)(q.a, deep + 1)) * constants[q.b];
            if (q.kind == 4) return (*this)(q.a, deep + 1);
            uint32_t most = 0;
            for (uint32_t k = 0; k < q.members.size(); k++) most = std::max(most, offsets[{t, k}] + (*this)(q.members[k], deep + 1));
            return most;
        }
    } measure{types, constants, strides, offsets};
    return pointer ? measure(pointer, 0) : 0;
}

struct Game {
    fs::path dir;
    Bytes index, resources;
    Plan plan;

    fs::path file(unsigned k) const { char n[40]; snprintf(n, sizeof n, "enshrouded_%03u.dat", k); return dir / n; }
    static bool here(const fs::path& dir) { std::error_code ec; return fs::exists(dir / "enshrouded.kfc", ec) && fs::exists(dir / "enshrouded.kfc_resources", ec); }

    // `variant`: which of a shader's versions the game takes: the flags the GPU has (2 = seen on an RTX 5060 Ti).
    void open(const fs::path& where, unsigned variant = 2) {
        dir = where;
        {
            Bytes packed;
            if (!readAll(dir / "enshrouded.kfc", index) || !readAll(dir / "enshrouded.kfc_resources", packed)) throw std::runtime_error("could not read enshrouded.kfc");
            for (size_t p = 0; p + 4 <= packed.size();) {
                if (memcmp(&packed[p], "\x28\xB5\x2F\xFD", 4)) { p++; continue; }  // blocks start at round positions
                p += zstd::frame(&packed[p], packed.size() - p, resources);
            }
        }
        const Span d{index.data(), index.size()}, r{resources.data(), resources.size()};
        if (d.n < 144 || memcmp(d.d, "KFC", 3)) throw std::runtime_error("enshrouded.kfc is not as expected");
        auto part = [&](size_t k, size_t each, uint32_t& count) { return d.list(16 + k * 8, count, each); };
        // Contents: 16-byte id -> position and file
        uint32_t n, m;
        size_t ids = part(7, 16, n), places = part(8, 16, m);
        if (n != m) throw std::runtime_error("enshrouded.kfc is not as expected");
        std::map<std::pair<uint64_t, uint64_t>, std::pair<uint64_t, unsigned>> contents;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = d.get<uint64_t>(places + i * 16);
            contents[{d.get<uint64_t>(ids + i * 16), d.get<uint64_t>(ids + i * 16 + 8)}] = {v & 0xffffffffffffull, (unsigned)(v >> 48)};
        }
        auto content = [&](size_t o) {
            Code c;
            c.size = r.u32(o);
            if (!c.size) return c;
            auto it = contents.find({r.get<uint64_t>(o), r.get<uint64_t>(o + 8)});
            if (it == contents.end()) throw std::runtime_error("a shader is not in enshrouded.kfc");
            c.at = it->second.first;
            c.file = it->second.second;
            return c;
        };
        size_t names = part(10, 32, n), spots = part(11, 8, m);
        if (n != m) throw std::runtime_error("enshrouded.kfc is not as expected");
        const uint32_t GPC = typeHash("keen::GpcResource"), VFX = typeHash("keen::VfxResource");
        std::vector<size_t> effects;
        int effectLayout = -1;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t type = d.u32(names + i * 32 + 16);
            size_t o = d.u32(spots + i * 8);
            if (type == VFX) effects.push_back(o);
            if (type == GPC) group(r, o, content, variant, effectLayout);
        }
        plan.general = (unsigned)plan.pipes.size();
        if (!plan.general) throw std::runtime_error("no pipelines found in enshrouded.kfc");
        if (effectLayout >= 0) {
            std::set<std::pair<unsigned, uint64_t>> seen;
            for (size_t o : effects) {
                uint32_t count;
                size_t p = r.list(o + 0x14, count, 0x68);
                for (uint32_t k = 0; k < count; k++) {
                    Code c = content(p + k * 0x68 + 0x38);  // without debug information
                    if (!c.size || !seen.insert({c.file, c.at}).second) continue;
                    Pipe q;
                    q.name = "effect " + r.text(p + k * 0x68);
                    q.layout = (unsigned)effectLayout;
                    q.effect = true;
                    q.stages.push_back({2, "cs_main", c});
                    plan.pipes.push_back(std::move(q));
                }
            }
        }
        plan.effects = (unsigned)plan.pipes.size() - plan.general;
        pushSizes();
    }

    bool read(const Code& c, std::vector<uint32_t>& code) const {
        if (c.size < 20 || c.size % 4 || c.size > 1u << 28) return false;
        code.resize(c.size / 4);
#ifdef _WIN32
        FILE* f = _wfopen(file(c.file).c_str(), L"rb");
        bool ok = f && !_fseeki64(f, (long long)c.at, SEEK_SET);
#else
        FILE* f = fopen(file(c.file).c_str(), "rb");
        bool ok = f && !fseeko(f, (off_t)c.at, SEEK_SET);
#endif
        ok = ok && fread(code.data(), 1, c.size, f) == c.size && code[0] == 0x07230203u;
        if (f) fclose(f);
        return ok;
    }

private:
    template <class F> void group(const Span& r, size_t o, F content, unsigned variant, int& effectLayout) {
        const unsigned sets = (unsigned)plan.sets.size(), layouts = (unsigned)plan.layouts.size();
        const std::string name = r.text(o);
        uint32_t n;
        size_t p = r.list(o + 0x28, n, 0x1C);
        for (uint32_t i = 0; i < n; i++) {
            Set s;
            uint32_t c;
            size_t b = r.list(p + i * 0x1C + 0xC, c, 0x18);
            for (uint32_t k = 0; k < c; k++) { size_t e = b + k * 0x18; s.bindings.push_back({r.u8(e + 8), r.get<uint16_t>(e + 10), r.u8(e + 12) != 0, r.u32(e + 16)}); }
            b = r.list(p + i * 0x1C + 0x14, c, 8);
            for (uint32_t k = 0; k < c; k++) s.samplers.push_back(r.get<Sampler>(b + k * 8));
            plan.sets.push_back(std::move(s));
        }
        p = r.list(o + 0x30, n, 0x20);
        const uint32_t own = n;
        for (uint32_t i = 0; i < n; i++) {
            size_t e = p + i * 0x20;
            Layout l;
            l.bindless = r.u8(e + 8);
            l.rays = r.u8(e + 9);
            uint32_t c;
            size_t b = r.list(e + 0xC, c, 4);
            for (uint32_t k = 0; k < c; k++) { uint32_t v = r.u32(b + k * 4); if (sets + v >= plan.sets.size()) throw std::runtime_error("a pipeline layout is not as expected"); l.sets.push_back(sets + v); }
            l.pushType = r.u32(e + 0x18);
            l.pushStages = r.get<uint16_t>(e + 0x1C);
            if (r.text(e) == "VfxUpdatePipelineLayout") effectLayout = (int)plan.layouts.size();
            plan.layouts.push_back(std::move(l));
        }
        const Code whole = content(o + 0x68);
        auto shader = [&](Pipe& q, size_t e, unsigned bit) {
            uint32_t c;
            size_t b = r.list(e, c, 0x28);
            int best = -1, bits = -1;
            for (uint32_t k = 0; k < c; k++) {  // the version for exactly these flags or, if there is none, the closest
                unsigned mask = r.u8(b + k * 0x28);
                int have = __builtin_popcount(mask);
                if ((mask & ~variant) == 0 && have > bits) { best = (int)k; bits = have; }
            }
            if (best < 0) return;
            Code v = whole;
            uint32_t start = r.u32(b + best * 0x28 + 0x18), size = r.u32(b + best * 0x28 + 0x1C);
            if (start > whole.size || size > whole.size - start) throw std::runtime_error("a shader is not where it should be");
            v.at += start;
            v.size = size;
            q.stages.push_back({bit, r.text(e + 8), v});
        };
        auto layoutOf = [&](size_t e) { unsigned k = r.get<uint16_t>(e); if (k >= own) throw std::runtime_error("a pipeline is not as expected"); return layouts + k; };
        p = r.list(o + 0x40, n, 0x38);
        for (uint32_t i = 0; i < n; i++) {
            size_t e = p + i * 0x38;
            Pipe q;
            q.name = name + " " + r.text(e);
            q.layout = layoutOf(e + 0xC);
            shader(q, e + 0x20, 2);
            if (!q.stages.empty()) plan.pipes.push_back(std::move(q));
        }
        uint32_t formats;
        size_t vertex = r.list(o + 0x20, formats, 0x10);
        p = r.list(o + 0x38, n, 0x88);
        for (uint32_t i = 0; i < n; i++) {
            size_t e = p + i * 0x88;
            Pipe q;
            q.compute = false;
            q.name = name + " " + r.text(e);
            q.layout = layoutOf(e + 0x10);
            if (uint32_t v = r.u32(e + 0xC)) {
                unsigned k = r.get<uint16_t>(e + 0xC + v);
                if (k >= formats) throw std::runtime_error("a pipeline is not as expected");
                uint32_t c;
                size_t b = r.list(vertex + k * 0x10 + 8, c, 2);
                for (uint32_t j = 0; j < c; j++) q.vertex.push_back({r.u8(b + j * 2), r.u8(b + j * 2 + 1)});
            }
            uint32_t c;
            size_t b = r.list(e + 0x14, c, 8);
            for (uint32_t j = 0; j < c; j++) q.targets.push_back(r.get<Target>(b + j * 8));
            uint8_t* to[] = {&q.depth, &q.samples, &q.primitive, &q.patch, &q.cull, &q.fill, &q.winding, &q.perSample, &q.alphaToCoverage, &q.compare, &q.depthWrite};
            for (size_t j = 0; j < sizeof to / sizeof *to; j++) *to[j] = r.u8(e + 0x1C + j);
            q.bias = r.get<float>(e + 0x28);
            q.slope = r.get<float>(e + 0x2C);
            static const struct { unsigned at, bit; } parts[] = {{0x30, 0}, {0x40, 6}, {0x50, 3}, {0x60, 4}, {0x70, 1}};
            for (auto& s : parts) shader(q, e + s.at, s.bit);
            if (!q.stages.empty()) plan.pipes.push_back(std::move(q));
        }
    }
    // The size of the push constants is not written down, only their type. The shaders that use them tell it.
    void pushSizes() {
        std::map<uint32_t, uint32_t> sizes;
        std::vector<uint32_t> code;
        for (const Pipe& q : plan.pipes) {
            Layout& l = plan.layouts[q.layout];
            if (!l.pushStages || (q.effect && sizes.count(l.pushType))) continue;
            for (const Stage& s : q.stages) if (read(s.code, code)) { uint32_t n = pushSize(code.data(), code.size()); uint32_t& v = sizes[l.pushType]; v = std::max(v, (n + 3) & ~3u); }
        }
        for (Layout& l : plan.layouts) if (l.pushStages) l.pushSize = std::max(4u, sizes.count(l.pushType) ? sizes[l.pushType] : 0u);  // 4: what the only one nobody reads has
    }
};
}  // namespace keen
