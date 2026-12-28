// The plan of Helldivers 2 (Arrowhead's version of Autodesk Stingray), DirectX 12. data\bundles.00.nxa and the rest are read by
// DirectStorage: "DSAR", u16 3, 1, u32 pieces, u32 size of the header, u64 total; and for each piece 32 bytes: u64 where it goes, u64 where
// it is, u32 size unpacked, u32 size, u8 method (0 stored, 3 LZ4). data\bundles.nxa, unpacked, is the list of files: "DSAA", u32 at 12 how
// many bundles.NN, at 16 how many files, and from 24, 24 bytes each: u64 size, u32 name, u32 fragments, u64 where they are listed; a
// fragment is u64 where it goes, 56 bits where it is in the unpacked bundles.NN and 8 bits its number.
// Each package is two files, <name> and <name>.gpu_resources, and the shaders are whole in the second: 72 bytes, 32 for each type and 80
// for each resource (u64 name, type, where, stream, where in gpu_resources..., u32 sizes at 56, 60 and 64).
// Which vertex shader goes with which pixel shader is not needed: the driver keeps each by itself with its root signature, and there
// are only two of them (recording of 26 December 2026): compute, with four tables, and graphics, with four for each stage.
// It has GameGuard: its files are only read, and nothing is ever put in it.
#pragma once
#include "messiah_plan.h"
#include "tank_plan.h"

namespace stingray {
namespace fs = std::filesystem;
using namespace unityplan;
typedef std::vector<uint8_t> Bytes;
static const unsigned OURS = 401;  // PlanHeader::rules
static const char* const ROOTS[2] = {  // compute, graphics
    "44584243e20119229e607dfda1dd468e398e4ee001000000f4000000010000002400000052545330c800000002000000040000001800000000000000c8000000000000000000000000000000480000000000000000000000680000000000000000000000880000000000000000000000a800000001000000500000000200000020000000000000000000000001000000000000000100000070000000000000002000000000000000000000000100000000000000010000009000000001000000200000000000000000000000010000000000000001000000b0000000030000002000000000000000000000000100000000000000",
    "445842434c67485d6a6989c27160ec80758f172501000000b4030000010000002400000052545330880300000200000014000000180000000000000088030000010000000000000001000000080100000000000001000000280100000000000001000000480100000000000001000000680100000000000005000000880100000000000005000000a80100000000000005000000c80100000000000005000000e80100000000000002000000080200000000000002000000280200000000000002000000480200000000000002000000680200000000000003000000880200000000000003000000a80200000000000003000000c80200000000000003000000e80200000000000004000000080300000000000004000000280300000000000004000000480300000000000004000000680300000100000010010000020000002000000000000000000000000100000000000000010000003001000000000000200000000000000000000000010000000000000001000000500100000100000020000000000000000000000001000000000000000100000070010000030000002000000000000000000000000100000000000000010000009001000002000000200000000000000000000000010000000000000001000000b001000000000000200000000000000000000000010000000000000001000000d001000001000000200000000000000000000000010000000000000001000000f00100000300000020000000000000000000000001000000000000000100000010020000020000002000000000000000000000000100000000000000010000003002000000000000200000000000000000000000010000000000000001000000500200000100000020000000000000000000000001000000000000000100000070020000030000002000000000000000000000000100000000000000010000009002000002000000200000000000000000000000010000000000000001000000b002000000000000200000000000000000000000010000000000000001000000d002000001000000200000000000000000000000010000000000000001000000f00200000300000020000000000000000000000001000000000000000100000010030000020000002000000000000000000000000100000000000000010000003003000000000000200000000000000000000000010000000000000001000000500300000100000020000000000000000000000001000000000000000100000070030000030000002000000000000000000000000100000000000000"};

inline uint64_t u64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
struct Archive {
    tank::Data f;
    struct Piece { uint64_t to, at; uint32_t plain, size; uint8_t kind; };
    std::vector<Piece> p;
    uint64_t total = 0;
    bool open(const fs::path& x) {
        Bytes b;
        if (!f.open(x) || !f.read(0, 32, b) || memcmp(b.data(), "DSAR", 4)) return false;
        const uint32_t n = dxbc::u32(&b[8]);
        total = u64(&b[16]);
        if (!n || n > 1u << 24 || !f.read(32, n * 32, b)) return false;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* q = &b[32 * (size_t)i];
            p.push_back({u64(q), u64(q + 8), dxbc::u32(q + 16), dxbc::u32(q + 20), q[24]});
        }
        // One of them (26 December 2026) has a stored piece of hundreds of MB, or is not in order: neither is wrong
        std::stable_sort(p.begin(), p.end(), [](const Piece& a, const Piece& b) { return a.to < b.to; });
        return true;
    }
};
struct Reader {  // of one thread
    const std::vector<std::unique_ptr<Archive>>& all;
    std::map<std::pair<int, size_t>, Bytes> held;
    Bytes raw;
    explicit Reader(const std::vector<std::unique_ptr<Archive>>& a) : all(a) {}
    bool get(int k, uint64_t at, uint64_t n, uint8_t* out) {
        const Archive& d = *all[k];
        size_t i = std::upper_bound(d.p.begin(), d.p.end(), at, [](uint64_t v, const Archive::Piece& x) { return v < x.to; }) - d.p.begin();
        if (!i) return !n;
        for (i--; n; i++) {
            if (i >= d.p.size()) return false;
            const Archive::Piece& p = d.p[i];
            if (at < p.to || at - p.to >= p.plain) return false;
            const uint64_t skip = at - p.to, take = std::min<uint64_t>(n, p.plain - skip);
            if (p.kind == 0) {  // stored: only what is asked for
                if (p.size != p.plain || !d.f.read(p.at + skip, (uint32_t)take, raw)) return false;
                memcpy(out, raw.data(), (size_t)take);
                out += take; at += take; n -= take;
                continue;
            }
            auto it = held.find({k, i});
            if (it == held.end()) {
                if (held.size() >= 48) held.clear();
                if (p.kind != 3 || p.plain > 1u << 30 || !d.f.read(p.at, p.size, raw)) return false;
                Bytes b(p.plain);
                if (!blob::lz4(raw.data(), raw.size(), b.data(), b.size())) return false;
                it = held.emplace(std::make_pair(k, i), std::move(b)).first;
            }
            memcpy(out, &it->second[(size_t)skip], (size_t)take);
            out += take; at += take; n -= take;
        }
        return true;
    }
};

// What a shader takes in or gives out, with the precision of each value next to its type: some shaders use the short kind
// (min16float), and Windows wants the same on both sides (49 pairs of Helldivers 2 were turned down for this).
inline Links joints(const uint8_t* p, uint32_t size, bool in) {
    Links out = unityplan::links(p, size, in);
    uint32_t len = 0;
    if (dxbc::chunk(p, size, in ? "ISGN" : "OSGN", &len) || (!in && dxbc::chunk(p, size, "OSG5", &len))) return out;
    const uint8_t* c = dxbc::chunk(p, size, in ? "ISG1" : "OSG1", &len);
    if (!c || len < 8 || dxbc::u32(c) != out.size()) return out;
    for (size_t i = 0; i < out.size(); i++) out[i].type |= dxbc::u32(c + 8 + 32 * i + 28) << 8;
    return out;
}
// From hull to domain it is stricter than between the others: each value has to be declared with the same components on both
// sides, not only with enough of them (110 domain shaders of Helldivers 2 turned down). 2: the same list, 1: the domain leaves some out.
inline int sameParts(const Links& hull, const Links& domain) {
    for (const Link& d : domain)
        if (std::none_of(hull.begin(), hull.end(), [&](const Link& h) { return h.name == d.name && h.index == d.index && h.reg == d.reg && h.mask == d.mask && h.type == d.type; })) return 0;
    return hull.size() == domain.size() ? 2 : 1;
}

// What a hull and a domain shader have to agree on besides what goes from one to the other: the constants of the patch, with their
// places, its shape (lines, triangles or quads) and how many points it has. Empty in the other stages.
inline std::string patch(const uint8_t* p, uint32_t size) {
    uint32_t len = 0;
    const uint8_t* c = dxbc::chunk(p, size, "SHEX", &len);
    std::string out;
    if (!c || len < 8) return out;
    const uint32_t kind = dxbc::u32(c) >> 16;
    if (kind != 3 && kind != 4) return out;
    uint32_t domain = 0, points = 0;
    for (size_t i = 8; i + 4 <= len;) {
        const uint32_t t = dxbc::u32(c + i), op = t & 0x7ff;
        const size_t n = op == 0x35 ? i + 8 <= len ? dxbc::u32(c + i + 4) : 0 : t >> 24 & 0x7f;
        if (!n || n * 4 > len - i) break;
        if (op == 0x95) domain = t >> 11 & 3;
        if (op == (kind == 3 ? 0x94u : 0x93u)) points = t >> 11 & 63;
        i += n * 4;
    }
    out = std::to_string(domain) + "/" + std::to_string(points) + "/";
    c = dxbc::chunk(p, size, "PCSG", &len);
    for (uint32_t i = 0; c && len >= 8 && i < dxbc::u32(c) && 8 + 24ull * (i + 1) <= len; i++) {
        const uint8_t* e = c + 8 + 24 * i;
        const uint32_t at = dxbc::u32(e);
        if (at < len) out.append((const char*)c + at, strnlen((const char*)c + at, len - at));
        out += ":" + std::to_string(dxbc::u32(e + 4)) + ":" + std::to_string(dxbc::u32(e + 8)) + ":" + std::to_string(dxbc::u32(e + 12)) + ":" + std::to_string(dxbc::u32(e + 16)) + ":" + std::to_string(e[20]) + ";";
    }
    return out;
}

inline unreal::Plan finish(const fs::path& work, const fs::path& pack, const fs::path& exe, unsigned ours, const std::string& intro, std::vector<PlanShader>& shaders,
                           std::vector<Links>& takes, std::vector<Links>& gives, std::vector<std::string>& patches, std::vector<uint32_t> (&of)[6],
                           const std::set<std::array<uint8_t, 16>>& seen);
inline unreal::Plan plan(const fs::path& game, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    const fs::path data = game / "data";
    std::vector<std::unique_ptr<Archive>> list(1);
    list[0].reset(new Archive);
    Bytes x;
    if (list[0]->open(data / "bundles.nxa") && list[0]->total >= 24 && list[0]->total < 1u << 30) { x.resize((size_t)list[0]->total); Reader r(list); if (!r.get(0, 0, x.size(), x.data())) x.clear(); }
    if (x.size() < 24 || memcmp(x.data(), "DSAA", 4) || dxbc::u32(&x[12]) > 256 || 24 + 24ull * dxbc::u32(&x[16]) > x.size()) { result.error = "Its list of files is not there, or in an unknown format"; return result; }
    std::vector<std::unique_ptr<Archive>> parts;
    unsigned closed = 0;
    std::string shut;
    for (uint32_t i = 0; i < dxbc::u32(&x[12]); i++) {
        char name[24];
        snprintf(name, sizeof name, "bundles.%02u.nxa", i);
        parts.emplace_back(new Archive);
        if (!parts.back()->open(data / name)) { closed++; shut += std::string(" ") + name; parts.back()->p.clear(); }
    }
    struct File { std::string name; uint64_t size, at; uint32_t n; };
    std::vector<File> files;
    uint64_t total = 0, odd = 0;
    for (uint32_t i = 0; i < dxbc::u32(&x[16]); i++) {
        const uint8_t* q = &x[24 + 24 * (size_t)i];
        const uint32_t name = dxbc::u32(q + 8);
        File f = {"", u64(q), u64(q + 16), dxbc::u32(q + 12)};
        if (name >= x.size() || f.at > x.size() || 16ull * f.n > x.size() - f.at) { odd++; continue; }
        f.name.assign((const char*)&x[name], strnlen((const char*)&x[name], x.size() - name));
        if (f.name.size() < 14 || f.name.substr(f.name.size() - 14) != ".gpu_resources") continue;
        if (f.size > 0xf0000000u) { odd++; continue; }
        total += f.size;
        files.push_back(f);
    }
    if (files.empty()) { result.error = "Its files with shaders were not found"; return result; }
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.size > b.size; });

    // 1. The shaders, each one once, to a file of this app's
    const fs::path pack = work / "shaders.bin";
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::mutex m;
    std::vector<PlanShader> shaders;
    std::vector<Links> takes, gives;
    std::vector<std::string> patches;
    std::set<std::array<uint8_t, 16>> seen;
    std::vector<uint32_t> of[6];
    uint64_t at = 0;
    unsigned copies = 0, unread = 0, strange = 0;
    std::atomic<size_t> next{0};
    std::atomic<uint64_t> done{0};
    std::atomic<int> live{0};
    std::atomic<bool> stop{false};
    auto search = [&] {
        Reader r(parts);
        Bytes b;
        for (size_t k; !stop && (k = next++) < files.size();) {
            const File& f = files[k];
            b.resize((size_t)f.size);
            bool good = true;
            for (uint32_t i = 0; i < f.n && good && !stop; i++) {
                const uint8_t* q = &x[(size_t)f.at + 16 * (size_t)i];
                const uint64_t to = u64(q), v = u64(q + 8), end = i + 1 < f.n ? u64(q + 16) : f.size;
                good = to <= end && end <= f.size && (v >> 56) < parts.size() && r.get((int)(v >> 56), v & 0xffffffffffffffull, end - to, b.data() + (size_t)to);
                if (good) done += end - to;
            }
            if (!good) { std::lock_guard<std::mutex> g(m); unread++; continue; }
            for (size_t i = 0; i + 36 <= b.size() && !stop;) {
                const uint8_t* p = (const uint8_t*)memchr(&b[i], 'D', b.size() - 35 - i);
                if (!p) break;
                i = p - b.data();
                const uint32_t size = !memcmp(p, "DXBC", 4) && dxbc::u32(p + 20) == 1 ? dxbc::u32(p + 24) : 0;
                if (size < 32 || size > b.size() - i || dxbc::u32(p + 28) > 64) { i++; continue; }
                i += size;
                std::array<uint8_t, 16> digest;
                memcpy(digest.data(), p + 4, 16);
                { std::lock_guard<std::mutex> g(m); copies++; if (seen.count(digest)) continue; }
                const int kind = dxbc::stage(p, size);
                const Links in = joints(p, size, true), given = joints(p, size, false);
                const std::string shape = patch(p, size);
                std::lock_guard<std::mutex> g(m);
                if (kind < 0 || kind > 5) { strange++; continue; }
                if (!seen.insert(digest).second) continue;
                static const uint8_t stages[6] = {SP, SV, SG, SH, SD, SC};
                PlanShader s = {};
                s.at = at + 4;
                s.size = s.plain = size;
                s.stage = stages[kind];
                of[s.stage].push_back((uint32_t)shaders.size());
                shaders.push_back(s);
                takes.push_back(in);
                gives.push_back(given);
                patches.push_back(shape);
                out.write((const char*)&size, 4);
                out.write((const char*)p, size);
                at += 4 + (uint64_t)size;
            }
        }
        live--;
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0, n = std::max(1u, std::min(6u, std::thread::hardware_concurrency() / 2)); i < n; i++) { live++; threads.emplace_back(search); }
    try {
        while (live) { progress((unsigned)(1000 * done / std::max<uint64_t>(1, total)), 1000); std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    } catch (...) { stop = true; for (auto& t : threads) t.join(); throw; }
    for (auto& t : threads) t.join();
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }
    if (shaders.empty()) { result.error = "No shaders in its files"; return result; }

    char intro[512];
    snprintf(intro, sizeof intro, "Helldivers 2, DirectX 12\n%zu files with graphics data, %.1f GB (%u not read, %u bundles closed:%s; %llu not understood)\n%u shaders: %zu different, %.0f MB; %u of another kind\n\nstage      shaders   left out of the plan\n",
             files.size(), total / 1073741824.0, unread, closed, closed ? shut.c_str() : " none", (unsigned long long)odd, copies, shaders.size(), at / 1048576.0, strange);
    return finish(work, pack, game / "bin" / "helldivers2.exe", OURS, intro, shaders, takes, gives, patches, of, seen);
}

// Each shader in a pipeline that DirectX accepts, and the plan written. Also for Halo Infinite.
inline unreal::Plan finish(const fs::path& work, const fs::path& pack, const fs::path& exe, unsigned ours, const std::string& intro, std::vector<PlanShader>& shaders,
                           std::vector<Links>& takes, std::vector<Links>& gives, std::vector<std::string>& patches, std::vector<uint32_t> (&of)[6],
                           const std::set<std::array<uint8_t, 16>>& seen) {
    unreal::Plan result;
    // 2. Each one in a pipeline that DirectX accepts: with another that gives, or takes, what it does
    std::map<std::string, uint32_t> ids;
    std::vector<const Links*> kinds;
    auto kind = [&](const Links& l) {
        std::string k;
        for (const Link& y : l) k += y.name + ":" + std::to_string(y.index) + ":" + std::to_string(y.reg) + ":" + std::to_string(y.mask) + ":" + std::to_string(y.type) + ";";
        auto it = ids.emplace(k, (uint32_t)kinds.size());
        if (it.second) kinds.push_back(&l);
        return it.first->second;
    };
    std::vector<uint32_t> in(shaders.size()), gone(shaders.size());
    for (size_t i = 0; i < shaders.size(); i++) { in[i] = kind(takes[i]); gone[i] = kind(gives[i]); }
    std::map<std::pair<uint32_t, uint32_t>, bool> memo;
    auto fit = [&](uint32_t from, uint32_t to) {
        auto it = memo.emplace(std::make_pair(from, to), false);
        if (it.second) it.first->second = messiah::follows(*kinds[from], *kinds[to]);
        return it.first->second;
    };
    std::map<uint32_t, std::vector<uint32_t>> byKind[6];  // by what they give
    for (int s : {SV, SD, SG}) for (uint32_t i : of[s]) byKind[s][gone[i]].push_back(i);
    std::map<uint32_t, std::vector<uint32_t>> before[6], drawn[6];
    std::map<std::pair<int, uint32_t>, size_t> turn;
    // Only with a position can it be followed by the pixel shader: the others are for tessellation
    auto placed = [&](uint32_t k) { return std::any_of(kinds[k]->begin(), kinds[k]->end(), [](const Link& y) { return y.name == "SV_POSITION"; }); };
    auto partner = [&](int stage, uint32_t what, PlanItem* spare) -> uint32_t {  // each time another, so that all get theirs; `spare`: for a pixel shader
        auto made = (spare ? drawn : before)[stage].emplace(what, std::vector<uint32_t>());
        std::vector<uint32_t>& v = made.first->second;
        if (made.second) for (auto& g : byKind[stage]) if (fit(g.first, what) && (!spare || placed(g.first))) v.insert(v.end(), g.second.begin(), g.second.end());
        if (v.empty()) return NOTHING;
        size_t& i = turn[{spare ? stage + 6 : stage, what}];
        const uint32_t r = v[i++ % v.size()];
        if (spare) for (size_t k = 0; k < 3 && k + 1 < v.size(); k++) spare->spare[k] = v[(i + k * std::max<size_t>(1, v.size() / 4)) % v.size()];
        return r;
    };
    std::vector<bool> used(shaders.size());
    std::vector<PlanItem> items;
    auto none = [] { PlanItem t; for (uint32_t& y : t.s) y = NOTHING; return t; };
    auto add = [&](const PlanItem& t) { for (uint32_t s : t.s) if (s != NOTHING) used[s] = true; items.push_back(t); };
    unsigned pairs = 0, tess = 0, geo = 0, alone = 0, apart = 0, noHull = 0, loose = 0;
    for (uint32_t s : of[SC]) { PlanItem t = none(); t.s[0] = s; add(t); }
    std::vector<PlanItem> chains;
    std::map<uint32_t, size_t> chainOf;  // domain -> chain
    std::map<uint32_t, size_t> hulls;    // how many times each hull shader has been taken
    for (uint32_t d : of[SD]) {
        uint32_t best = NOTHING;
        int how = 1;
        for (uint32_t h : of[SH]) {
            const int now = patches[h] == patches[d] ? sameParts(gives[h], takes[d]) : 0;
            if (now < how || (now == how && best != NOTHING && hulls[h] >= hulls[best])) continue;
            best = h;
            how = now;
        }
        // None: with one that at least gives enough, and Windows decides
        if (best == NOTHING) for (uint32_t h : of[SH]) if (patches[h] == patches[d] && fit(gone[h], in[d]) && (best == NOTHING || hulls[h] < hulls[best])) best = h, how = 0;
        if (best != NOTHING && !how) loose++;
        const uint32_t v = best == NOTHING ? NOTHING : partner(SV, in[best], nullptr);
        if (v == NOTHING) { noHull++; continue; }
        hulls[best]++;
        PlanItem t = none();
        t.s[SV] = v; t.s[SH] = best; t.s[SD] = d;
        chainOf[d] = chains.size();
        chains.push_back(t);
    }
    for (uint32_t p : of[SP]) {
        PlanItem t = none();
        const uint32_t v = partner(SV, in[p], &t);
        if (v != NOTHING) { t.s[SV] = v; t.s[SP] = p; add(t); pairs++; continue; }
        t = none();
        const uint32_t g = partner(SG, in[p], nullptr), gv = g == NOTHING ? NOTHING : partner(SV, in[g], nullptr);
        if (gv != NOTHING) { t.s[SV] = gv; t.s[SG] = g; t.s[SP] = p; add(t); geo++; continue; }
        for (auto& c : chainOf) if (fit(gone[c.first], in[p])) { t = chains[c.second]; t.s[SP] = p; add(t); tess++; break; }
    }
    std::map<uint32_t, uint32_t> pixel;  // for what a shader gives, a pixel shader that takes it
    auto pixelFor = [&](uint32_t what) {
        auto it = pixel.emplace(what, NOTHING);
        if (it.second) for (uint32_t p : of[SP]) if (fit(what, in[p])) { it.first->second = p; if (!takes[p].empty()) break; }
        return it.first->second;
    };
    for (auto& c : chains) {
        if (used[c.s[SH]] && used[c.s[SD]]) continue;
        PlanItem t = c;
        t.s[SP] = pixelFor(gone[t.s[SD]]);
        add(t);
        tess++;
    }
    for (uint32_t h : of[SH]) {  // hull shaders that no domain shader took
        if (used[h]) continue;
        for (auto& c : chains) {
            if (patches[h] != patches[c.s[SD]] || !sameParts(gives[h], takes[c.s[SD]])) continue;
            const uint32_t v = partner(SV, in[h], nullptr);
            if (v == NOTHING) break;
            PlanItem t = c;
            t.s[SV] = v;
            t.s[SH] = h;
            t.s[SP] = pixelFor(gone[t.s[SD]]);
            add(t);
            tess++;
            break;
        }
    }
    for (uint32_t v : of[SV]) {
        if (used[v]) continue;
        PlanItem t = none();
        // Without a position nothing can be drawn with it alone: those are for tessellation
        if (std::none_of(gives[v].begin(), gives[v].end(), [](const Link& y) { return y.name == "SV_POSITION"; })) {
            size_t c = 0;
            while (c < chains.size() && !fit(gone[v], in[chains[c].s[SH]])) c++;
            if (c == chains.size()) { apart++; continue; }
            t = chains[c];
            t.s[SV] = v;
            t.s[SP] = pixelFor(gone[t.s[SD]]);
            add(t);
            tess++;
            continue;
        }
        t.s[SV] = v;
        t.s[SP] = pixelFor(gone[v]);
        t.s[SP] == NOTHING ? alone++ : pairs++;
        add(t);
    }

    if (FILE* r = _wfopen((work / "plan.txt").c_str(), L"wb")) {
        static const char* names[6] = {"vertex", "hull", "domain", "pixel", "geometry", "compute"};
        fputs(intro.c_str(), r);
        for (int s = 0; s < 6; s++) if (!of[s].empty()) fprintf(r, "%-9s %8zu %8zu\n", names[s], of[s].size(), (size_t)std::count_if(of[s].begin(), of[s].end(), [&](uint32_t i) { return !used[i]; }));
        fprintf(r, "\nPlan: %zu pipelines\n  compute %zu\n  vertex+pixel %u\n  geometry %u\n  tessellation %u\n  vertex only %u\nVertex shaders without position that no hull shader takes: %u; domain shaders that no hull shader fits: %u, and with one that is not exact: %u\n", items.size(), of[SC].size(), pairs, geo, tess, alone, apart, noHull, loose);
        fclose(r);
    }
#ifndef CACHESMITH
    {   // which ones there are, to compare with a recording
        std::ofstream d(work / "digests.bin", std::ios::binary);
        for (auto& s : seen) d.write((const char*)s.data(), 16);
    }
#endif
    std::error_code ec;
    fs::remove(work / "rays.bin", ec);
    FILE* bin = _wfopen((work / "plan.bin").c_str(), L"wb");
    if (!bin) { result.error = "Cannot write to the work folder"; return result; }
    const fs::path both[2] = {pack, exe};
    PlanHeader head = {unreal::PLAN_MAGIC, 2, (uint32_t)shaders.size(), 0, (uint32_t)items.size(), 0, ours, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin) == 1;
    for (auto& y : both) {
        auto s = y.u8string();
        const uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin) == 1 && fwrite(s.data(), 1, n, bin) == n;
    }
    ok &= fwrite(shaders.data(), sizeof(PlanShader), shaders.size(), bin) == shaders.size();
    ok &= items.empty() || fwrite(items.data(), sizeof(PlanItem), items.size(), bin) == items.size();
    ok = !fclose(bin) && ok;
    if (!ok) result.error = "Disk full: cannot save the plan";
    result.shaders = (unsigned)shaders.size();
    result.fresh = (unsigned)items.size();
    return result;
}
}  // namespace stingray
