// The plan of Battlefield V (DICE's Frostbite), DirectX 12. Data\Win32\installation\<package>\cas.cat lists the files of the package:
// after 16 letters ("NyanNyan..."), u32 how many, 20 bytes, and for each one its SHA-1, u32 position, size, 0 and number of cas_NN.cas.
// A file is in blocks of up to 64 KB: big-endian u32 size unpacked, u8 method (0 stored, 0x0f Zstandard), 4 bits, 20 bits size.
// Its shaders are in about a hundred databases, one for each level or part: u32 1, 3, size less 16; and, among much else, the shaders
// one kind after another (vertex, each with its input signature in a DXBC of its own; pixel, hull, domain, compute, ray tracing), and
// then the combinations the game can ask for: u32 how many and, for each, 184 bytes: flags, 0, and which one of each kind it uses
// (vertex, pixel, geometry, hull, domain, compute, two of ray tracing), or -1. A pixel shader that only paints red means none at all.
// Another database, the system's, has its shaders from the byte 52 and is paired by what they give and take. Only reads files.
// Ray tracing: 16 bytes after each of its shaders comes the identifier that the game names it with; and in the combinations, the last
// two are which any hit and which closest hit shader; but when there is an any hit one and the flags lack 0x40, the game may put
// with it a closest hit shader of the system's, always the same, instead of the one that the list says. In the system's, after it: u32 0, the name of its function and the identifier.
// The game makes a collection of each hit group and of each of the system's, and then joins them, which is quick. Compiled in frost_rays.h.
#pragma once
#include "frost_recipes.h"
#include "frost_roots.h"
#include "messiah_plan.h"
#include "tank_plan.h"
#include "zstd.h"

namespace frostbite {
namespace fs = std::filesystem;
using namespace unityplan;
typedef std::vector<uint8_t> Bytes;
typedef std::array<uint8_t, 16> Digest;
static const unsigned OURS = 400;  // PlanHeader::rules

struct Item { uint32_t at, size; uint16_t cas; };
inline bool block(const uint8_t* p, size_t left, uint32_t& plain, uint8_t& method, uint32_t& size) {
    if (left < 8) return false;
    plain = tank::be32(p) & 0xffffff;
    method = p[4];
    size = (uint32_t)(p[5] & 15) << 16 | p[6] << 8 | p[7];
    return p[5] >> 4 == 7;
}
inline bool whole(const Bytes& b, Bytes& out) {
    out.clear();
    Bytes part;
    for (size_t at = 0; at < b.size();) {
        uint32_t plain, size;
        uint8_t method;
        if (!block(&b[at], b.size() - at, plain, method, size) || size > b.size() - at - 8) return false;
        const uint8_t* p = &b[at] + 8;
        at += 8 + (size_t)size;
        if (method == 0) { out.insert(out.end(), p, p + size); continue; }
        if (method != 0x0f) return false;
        part.clear();
        try { zstd::frame(p, size, part); } catch (std::exception&) { return false; }
        if (part.size() != plain) return false;
        out.insert(out.end(), part.begin(), part.end());
    }
    return true;
}

struct Found { size_t at; uint32_t size; uint8_t stage; };  // stage: as in dxbc.h; 6 a signature alone, 7 ray tracing
inline std::vector<Found> shadersIn(const Bytes& d) {
    std::vector<Found> out;
    for (size_t i = 0; i + 36 <= d.size();) {
        const uint8_t* p = (const uint8_t*)memchr(&d[i], 'D', d.size() - 35 - i);
        if (!p) break;
        i = p - d.data();
        const uint32_t size = !memcmp(p, "DXBC", 4) && dxbc::u32(p + 20) == 1 ? dxbc::u32(p + 24) : 0;
        if (size < 32 || size > d.size() - i || dxbc::u32(p + 28) > 64) { i++; continue; }
        uint32_t n = 0;
        const int s = dxbc::stage(p, size);
        out.push_back({i, size, (uint8_t)(dxbc::chunk(p, size, "DXIL", &n) ? 7 : s < 0 || s > 5 ? 6 : s)});
        i += size;
    }
    return out;
}
// The pixel shader it writes in the list for those that have none: solid red. The game leaves it out.
inline bool placeholder(const uint8_t* p, uint32_t size) {
    static const uint32_t red[15] = {0x50, 15, 0x0100086a, 0x03000065, 0x001020f2, 0, 0x08000036, 0x001020f2, 0, 0x00004002, 0x3f800000, 0, 0, 0x3f800000, 0x0100003e};
    uint32_t n = 0;
    const uint8_t* c = dxbc::chunk(p, size, "SHEX", &n);
    return c && n == sizeof red && !memcmp(c, red, sizeof red);
}
// The highest register it declares of each kind, plus 1. Models 4 and 5.
struct Uses { unsigned cbs = 0, textures = 0, samplers = 0, uavs = 0; };
inline Uses uses(const uint8_t* p, uint32_t size) {
    Uses r;
    uint32_t len = 0;
    const uint8_t* c = dxbc::chunk(p, size, "SHEX", &len);
    if (!c) c = dxbc::chunk(p, size, "SHDR", &len);
    for (size_t i = 8; c && i + 4 <= len;) {
        const uint32_t t = dxbc::u32(c + i), op = t & 0x7ff;
        const size_t n = op == 0x35 ? i + 8 <= len ? dxbc::u32(c + i + 4) : 0 : t >> 24 & 0x7f;
        if (!n || n * 4 > len - i) break;
        if (n >= 3) {
            const unsigned reg = dxbc::u32(c + i + 8) + 1;
            unsigned* to = op == 0x59 ? &r.cbs : op == 0x5a ? &r.samplers : op == 0x58 || op == 0xa1 || op == 0xa2 ? &r.textures : op >= 0x9c && op <= 0x9e ? &r.uavs : nullptr;
            if (to && reg <= 256) *to = std::max(*to, reg);
        }
        i += n * 4;
    }
    return r;
}
// The function of a ray tracing library, from its RDAT part. kind: 7 ray generation, 9 any hit, 10 closest hit, 11 miss, 12 callable.
struct Function { std::string name; uint32_t kind = 0, payload = 0, attributes = 0; };
inline bool function(const uint8_t* p, uint32_t size, Function& out) {
    uint32_t len = 0;
    const uint8_t* c = dxbc::chunk(p, size, "RDAT", &len);
    if (!c || len < 8 || dxbc::u32(c + 4) > 32 || 8 + 4ull * dxbc::u32(c + 4) > len) return false;
    const uint8_t *names = nullptr, *list = nullptr;
    uint32_t much = 0;
    for (uint32_t i = 0; i < dxbc::u32(c + 4); i++) {
        const uint32_t at = dxbc::u32(c + 8 + 4 * i);
        if (at > len - 8 || dxbc::u32(c + at + 4) > len - 8 - at) return false;
        if (dxbc::u32(c + at) == 1) { names = c + at + 8; much = dxbc::u32(c + at + 4); }
        if (dxbc::u32(c + at) == 4 && dxbc::u32(c + at + 4) >= 36) list = c + at + 8;
    }
    if (!names || !list || dxbc::u32(list) != 1 || dxbc::u32(list + 4) < 28 || dxbc::u32(list + 12) >= much) return false;
    const char* n = (const char*)names + dxbc::u32(list + 12);
    out = {std::string(n, strnlen(n, much - dxbc::u32(list + 12))), dxbc::u32(list + 24), dxbc::u32(list + 28), dxbc::u32(list + 32)};
    return !out.name.empty();
}
// rays.bin: u32 how many and these. `any` may be none (~0).
struct Ray { uint32_t shader, any; Digest name, anyName; uint32_t system; };
static_assert(sizeof(Ray) == 44, "as in rays.bin");

struct Combination { uint64_t s[8]; uint32_t flags; };
static const uint64_t NONE = ~0ull;
// `many`: how many there are of each kind, as in Found
inline bool combinations(const Bytes& d, size_t from, const size_t (&many)[8], std::vector<Combination>& out) {
    const size_t top[8] = {many[dxbc::VS], many[dxbc::PS], many[dxbc::GS], many[dxbc::HS], many[dxbc::DS], many[dxbc::CS], many[7], many[7]};
    for (size_t o = from; o + 4 + 184 <= d.size() && o < from + (1 << 20); o++) {
        const uint32_t n = dxbc::u32(&d[o]);
        if (!n || n > 1u << 24 || (uint64_t)n * 184 > d.size() - o - 4) continue;
        out.clear();
        for (uint32_t i = 0; i < n; i++) {
            uint64_t q[10];
            memcpy(q, &d[o + 4 + (size_t)i * 184], 80);
            Combination c;
            c.flags = (uint32_t)q[0];
            bool good = !(q[0] >> 32) && !(q[1] >> 32), any = false;
            for (int k = 0; k < 8; k++) { c.s[k] = q[2 + k]; good &= c.s[k] == NONE || c.s[k] < top[k]; any |= c.s[k] != NONE; }
            if (!good || !any) break;
            out.push_back(c);
        }
        if (out.size() == n) return true;
    }
    out.clear();
    return false;
}

// `eleven`: for DirectX 11, where the driver goes by the shader alone: each one once in shaders.bin, and no list.
inline unreal::Plan plan(const fs::path& game, const fs::path& work, const unreal::Progress& progress, bool eleven = false) {
    unreal::Plan result;
    const fs::path base = game / "Data" / "Win32" / "installation";
    struct Package { fs::path dir; std::vector<Item> items; std::map<uint16_t, tank::Data> cas; };
    std::vector<Package> packages;
    std::error_code ec;
    for (auto& x : fs::directory_iterator(base, ec)) if (x.is_directory(ec)) { packages.emplace_back(); packages.back().dir = x.path(); }
    size_t all = 0;
    unsigned odd = 0, closed = 0;
    for (Package& p : packages) {
        const Bytes b = messiah::whole(p.dir / "cas.cat");
        static const char word[] = "NyanNyanNyanNyan";
        size_t at = std::search(b.begin(), b.begin() + std::min<size_t>(b.size(), 4096), word, word + 16) - b.begin() + 16;
        if (at + 24 > b.size()) { odd++; continue; }
        const uint32_t n = dxbc::u32(&b[at]);
        at += 24;
        if ((uint64_t)n * 36 > b.size() - at) { odd++; continue; }
        for (uint32_t i = 0; i < n; i++, at += 36) p.items.push_back({dxbc::u32(&b[at + 20]), dxbc::u32(&b[at + 24]), (uint16_t)dxbc::u32(&b[at + 32])});
        std::sort(p.items.begin(), p.items.end(), [](const Item& x, const Item& y) { return x.cas != y.cas ? x.cas < y.cas : x.at < y.at; });
        for (const Item& x : p.items) if (!p.cas.count(x.cas)) {
            char name[16];
            snprintf(name, sizeof name, "cas_%02u.cas", x.cas);
            if (!p.cas[x.cas].open(p.dir / name)) closed++;
        }
        all += p.items.size();
    }
    if (!all) { result.error = "Its lists of files are not there, or in an unknown format"; return result; }

    // 1. Which files are databases, or a shader alone: by how they begin
    struct Base { const Package* p; Item x; int kind; };  // 0 a database, 1 the system's, 2 a shader alone
    std::vector<Base> bases;
    std::mutex m;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    std::vector<std::pair<Package*, size_t>> parts;
    for (Package& p : packages) for (size_t i = 0; i < p.items.size(); i += 256) parts.push_back({&p, i});
    auto look = [&] {
        Bytes b, d;
        for (size_t k; !stop && (k = next++) < parts.size(); done++) {
            Package& p = *parts[k].first;
            for (size_t i = parts[k].second; i < std::min(parts[k].second + 256, p.items.size()) && !stop; i++) {
                const Item& x = p.items[i];
                const tank::Data& f = p.cas.find(x.cas)->second;
                uint32_t plain, size;
                uint8_t method;
                if (x.size < 256 || !f.size || !f.read(x.at, 16, b) || !block(b.data(), 16, plain, method, size) || plain < 128 || (method != 0x0f && method)) continue;
                d.clear();
                if (!method) { if (!f.read(x.at + 8, 64, d)) continue; }
                else {
                    if (!f.read(x.at + 8, std::min(size, x.size - 8), b)) continue;
                    try { zstd::frame(b.data(), b.size(), d, 64); } catch (std::exception&) { continue; }
                }
                if (d.size() < 64) continue;
                int kind = -1;
                if (!memcmp(d.data(), "DXBC", 4)) kind = 2;
                else if (dxbc::u32(&d[0]) == 1 && dxbc::u32(&d[4]) == 3) kind = 0;
                static const char word[] = "DXBC";
                if (kind < 0 || !kind) if (std::search(d.begin(), d.begin() + 64, word, word + 4) != d.begin() + 64) kind = 1;
                if (kind < 0) continue;
                std::lock_guard<std::mutex> g(m);
                bases.push_back({&p, x, kind});
            }
        }
    };
    const unsigned cores = std::max(2u, std::min(16u, std::thread::hardware_concurrency()));
    auto run = [&](const std::function<void()>& what, size_t total, unsigned n, unsigned from, unsigned to) {
        std::vector<std::thread> t;
        next = done = 0;
        for (unsigned i = 0; i < n; i++) t.emplace_back(what);
        try {
            while (done < total) { progress(from + (unsigned)((to - from) * done / std::max<size_t>(1, total)), 1000); std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        } catch (...) { stop = true; for (auto& x : t) x.join(); throw; }
        for (auto& x : t) x.join();
    };
    run(look, parts.size(), cores, 0, 500);
    if (bases.empty()) { result.error = "Its shader databases were not found"; return result; }
    std::sort(bases.begin(), bases.end(), [](const Base& a, const Base& b) { return a.x.size > b.x.size; });

    // 2. The shaders, each one once, to a file of this app's; and the combinations
    const fs::path pack = work / "shaders.bin";
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::vector<PlanShader> shaders;
    std::vector<Links> in, gives;   // only of the system's
    std::vector<bool> nothing;      // see placeholder()
    std::set<uint64_t> names;       // of each shader, as the game writes them down
    std::vector<uint32_t> intrinsics;  // compute shaders of the system with a version for NVIDIA's extensions
    std::map<std::pair<Digest, bool>, uint32_t> known;
    std::set<std::array<uint32_t, 4>> joins;  // V P H D
    std::vector<PlanShader> rayShaders;
    std::map<Digest, uint32_t> knownRays;
    std::map<std::array<uint32_t, 11>, Ray> groups;  // each hit group or shader of the system once
    struct Named { uint32_t shader; Digest name; };
    std::vector<Named> anyAlone;  // those that go with the system's closest hit shader
    Named standard = {NOTHING, {}};
    static const Digest STANDARD = {0xdf, 0xe4, 0x5c, 0x66, 0xa3, 0x79, 0x9b, 0x28, 0xb1, 0x8f, 0xcc, 0x76, 0x90, 0x12, 0xb6, 0xa9};  // 665CE4DF-79A3-289B-B18F-CC769012B6A9
    std::map<uint32_t, unsigned> marks;  // the flags of those with any hit, for plan.txt
    unsigned odder = 0;
    uint64_t at = 0;
    unsigned unread = 0, tables = 0, copies = 0, rays = 0, rows = 0, others = 0;
    std::string lines;
    auto open = [&] {
        Bytes b, d;
        for (size_t k; !stop && (k = next++) < bases.size(); done++) {
            const Base& base = bases[k];
            const tank::Data& f = base.p->cas.find(base.x.cas)->second;
            if (!f.read(base.x.at, base.x.size, b) || !whole(b, d)) { std::lock_guard<std::mutex> g(m); unread++; continue; }
            Bytes().swap(b);
            const std::vector<Found> list = shadersIn(d);
            if (list.empty()) continue;
            size_t many[8] = {};
            for (auto& x : list) many[x.stage]++;
            std::vector<Combination> combos;
            const bool system = base.kind != 0, table = !system && combinations(d, list.back().at + list.back().size, many, combos);
            std::vector<uint32_t> of[8];  // by kind, its number in the plan
            std::vector<Links> li(list.size()), lo(list.size());
            if (system) for (size_t i = 0; i < list.size(); i++) if (list[i].stage < 6) { li[i] = links(&d[list[i].at], list[i].size, true); lo[i] = links(&d[list[i].at], list[i].size, false); }
            std::lock_guard<std::mutex> g(m);
            char line[200];
            snprintf(line, sizeof line, "%8.1f MB  V %5zu P %5zu H %3zu D %3zu G %3zu C %5zu  ray tracing %5zu  combinations %6zu  %s %s\n", d.size() / 1048576.0, many[dxbc::VS], many[dxbc::PS], many[dxbc::HS], many[dxbc::DS], many[dxbc::GS], many[dxbc::CS],
                     many[7], combos.size(), system ? "system " : table ? "       " : "NO LIST", (const char*)base.p->dir.filename().u8string().c_str());
            if (base.kind != 2) lines += line;
            if (!system) tables += table;
            rays += (unsigned)many[7];
            rows += (unsigned)combos.size();
            for (size_t i = 0; i < list.size(); i++) {
                const Found& x = list[i];
                if (x.stage > 5) continue;
                copies++;
                Digest digest;
                memcpy(digest.data(), &d[x.at + 4], 16);
                auto put = known.emplace(std::make_pair(digest, system && !eleven), (uint32_t)shaders.size());
                of[x.stage].push_back(put.first->second);
                if (!put.second) continue;
                static const uint8_t stages[6] = {SP, SV, SG, SH, SD, SC};
                PlanShader s = {};
                s.at = at + 4;
                s.size = s.plain = x.size;
                s.stage = stages[x.stage];
                s.flags = system ? 64 : 0;
                if (x.stage == dxbc::CS) {  // which root signature: `cbs` 0 the ordinary one, else the system's with that many constant buffers
                    const Uses u = uses(&d[x.at], x.size);
                    if (system || u.uavs > 1 || u.samplers || u.textures > 58 || u.cbs > 4) { s.cbs = (uint8_t)std::max(1u, std::min(14u, u.cbs)); if (!system) others++; }
                }
                if (base.kind == 1 && s.stage == SC && i) {  // its name and options are before it
                    static const char word[] = "PC_NV_Intrinsics";
                    const auto from = d.begin() + list[i - 1].at + list[i - 1].size, to = d.begin() + x.at;
                    if (std::search(from, to, word, word + 16) != to) intrinsics.push_back((uint32_t)shaders.size());
                }
                shaders.push_back(s);
                in.push_back(li[i]);
                gives.push_back(lo[i]);
                names.insert(recipes::city(&d[x.at], x.size));
                nothing.push_back(x.stage == dxbc::PS && placeholder(&d[x.at], x.size));
                out.write((const char*)&x.size, 4);
                out.write((const char*)&d[x.at], x.size);
                at += 4 + (uint64_t)x.size;
            }
            if (eleven) continue;
            std::vector<Named> hits, anys;
            auto add = [&](const Named& a, const Named* b) {
                Ray y = {a.shader, b ? b->shader : NOTHING, a.name, b ? b->name : Digest{}, system ? 1u : 0u};
                std::array<uint32_t, 11> key;
                memcpy(key.data(), &y, sizeof y);
                groups.emplace(key, y);
            };
            for (const Found& x : list) {
                if (x.stage != 7) continue;
                Function f;
                Named n = {};
                bool good = function(&d[x.at], x.size, f);
                const size_t after = x.at + x.size + (system ? 5 + f.name.size() : 16);
                good = good && after + 16 <= d.size() && (!system || !memcmp(&d[after - 1 - f.name.size()], f.name.c_str(), f.name.size() + 1));
                if (good) memcpy(n.name.data(), &d[after], 16);
                if (!good || n.name == Digest{}) { odder++; if (!system) { hits.push_back({NOTHING, {}}); anys.push_back({NOTHING, {}}); } continue; }
                Digest digest;
                memcpy(digest.data(), &d[x.at + 4], 16);
                auto put = knownRays.emplace(digest, (uint32_t)rayShaders.size());
                n.shader = put.first->second;
                if (put.second) {
                    PlanShader s = {};
                    s.at = at + 4;
                    s.size = s.plain = x.size;
                    s.stage = f.kind == 7 ? 6 : f.kind == 11 ? 7 : f.kind == 12 ? 9 : 8;
                    rayShaders.push_back(s);
                    out.write((const char*)&x.size, 4);
                    out.write((const char*)&d[x.at], x.size);
                    at += 4 + (uint64_t)x.size;
                }
                if (system) { if (f.kind != 9) add(n, nullptr); if (f.kind == 10 && n.name == STANDARD) standard = n; }
                else if (f.kind == 9) anys.push_back(n);
                else hits.push_back(n);
            }
            for (auto& c : combos) {
                if (c.s[7] == NONE) continue;
                if (c.s[7] >= hits.size() || hits[c.s[7]].shader == NOTHING || (c.s[6] != NONE && (c.s[6] >= anys.size() || anys[c.s[6]].shader == NOTHING))) { odder++; continue; }
                if (c.s[6] == NONE) { add(hits[c.s[7]], nullptr); continue; }
                // Without 0x40, some with the system's and some with their own (144 and 515 in a recording): both are compiled
                add(hits[c.s[7]], &anys[c.s[6]]);
                marks[c.flags]++;
                if (!(c.flags & 0x40) || (c.flags & 0x200)) anyAlone.push_back(anys[c.s[6]]);
            }
            auto pick = [&](int stage, uint64_t i) { return i == NONE ? NOTHING : of[stage][(size_t)i]; };
            for (auto& c : combos) if (c.s[0] != NONE && c.s[2] == NONE) joins.insert({pick(dxbc::VS, c.s[0]), pick(dxbc::PS, c.s[1]), pick(dxbc::HS, c.s[3]), pick(dxbc::DS, c.s[4])});
        }
    };
    run(open, bases.size(), std::min(4u, cores), 500, 1000);
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }

    if (eleven) {
        size_t kinds[16] = {};
        for (auto& s : shaders) kinds[s.stage]++;
        result.shaders = (uint32_t)shaders.size();
        if (!result.shaders) result.error = "No shaders in its files";
        if (FILE* r = _wfopen((work / "plan.txt").c_str(), L"wb")) {
            fprintf(r, "Battlefield V, DirectX 11\n%zu packages (%u not understood, %u files closed), %zu files\n%zu databases and shaders alone (%u not read); %u copies, %zu different, %.0f MB\n\n"
                       "vertex %zu\npixel %zu\nhull %zu\ndomain %zu\ngeometry %zu\ncompute %zu\n\n%s",
                    packages.size(), odd, closed, all, bases.size(), unread, copies, shaders.size(), at / 1048576.0, kinds[SV], kinds[SP], kinds[SH], kinds[SD], kinds[SG], kinds[SC], lines.c_str());
            fclose(r);
        }
        return result;
    }

    // 3. The driver keeps each shader by itself, with its root signature: every one once is enough, in the first combination it is in
    std::vector<PlanItem> items;
    std::set<std::pair<uint32_t, int>> used;
    auto none = [] { PlanItem t; for (uint32_t& x : t.s) x = NOTHING; return t; };
    unsigned pairs = 0, tess = 0, alone = 0, compute = 0, systemPairs = 0, systemCompute = 0, lonely = 0, unlisted = 0;
    std::map<uint32_t, std::vector<uint32_t>> partners;  // pixel -> vertex
    for (auto& j : joins) if (j[1] != NOTHING && j[2] == NOTHING) partners[j[1]].push_back(j[0]);
    for (auto& j : joins) {
        const bool empty = j[1] == NOTHING || nothing[j[1]], patches = j[2] != NOTHING && j[3] != NOTHING;
        const int root = patches ? empty ? NO_PIXEL : ALL : empty ? VERTEX : PAIR;
        PlanItem t = none();
        bool fresh = used.insert({j[0], root}).second;
        t.s[SV] = j[0];
        if (!empty) { t.s[SP] = j[1]; fresh |= used.insert({j[1], root}).second; }
        if (patches) { t.s[SH] = j[2]; t.s[SD] = j[3]; fresh |= used.insert({j[2], root}).second; fresh |= used.insert({j[3], root}).second; }
        if (!fresh) continue;
        if (root == PAIR) { auto& v = partners[j[1]]; size_t k = 0; for (uint32_t x : v) if (x != j[0] && k < 3) t.spare[k++] = x; }
        items.push_back(t);
        (root == PAIR ? pairs : root == VERTEX ? alone : tess)++;
    }
    std::map<std::string, std::vector<uint32_t>> givers;  // the system's vertex shaders, by what they give
    auto text = [](const Links& l) { std::string k; for (const Link& x : l) k += x.name + ":" + std::to_string(x.index) + ":" + std::to_string(x.reg) + ":" + std::to_string(x.mask) + ":" + std::to_string(x.type) + ";"; return k; };
    for (uint32_t i = 0; i < shaders.size(); i++) if (shaders[i].stage == SV && shaders[i].flags & 64) givers[text(gives[i])].push_back(i);
    std::set<uint32_t> vertexUsed;
    for (uint32_t i = 0; i < shaders.size(); i++) {
        const PlanShader& s = shaders[i];
        const bool system = s.flags & 64;
        PlanItem t = none();
        if (s.stage == SC) { t.s[0] = i; items.push_back(t); (system ? systemCompute : compute)++; continue; }
        if (!system) { unlisted += (s.stage == SV || s.stage == SP) && !nothing[i] && !used.count({i, PAIR}) && !used.count({i, VERTEX}) && !used.count({i, ALL}) && !used.count({i, NO_PIXEL}); continue; }
        if (s.stage != SP) continue;
        size_t k = 0;
        for (int round = 0; round < 2 && k < 4; round++) for (auto& g : givers) {  // first, one that has not been used
            if (!messiah::follows(gives[g.second[0]], in[i])) continue;
            for (uint32_t v : g.second) {
                if (k >= 4 || (vertexUsed.count(v) != 0) != (round != 0) || t.s[SV] == v) continue;
                if (!k) t.s[SV] = v; else t.spare[k - 1] = v;
                k++;
                if (!round) break;
            }
        }
        if (!k) { lonely++; continue; }
        vertexUsed.insert(t.s[SV]);
        t.s[SP] = i;
        items.push_back(t);
        systemPairs++;
    }

    // Those of ray traced reflections, made when the game starts: the names do not say which of the two versions each one is, so all are
    // also compiled telling NVIDIA's library where its slot is (u7), in the two ways there are: with the pipeline, and before it.
    const uint32_t real = (uint32_t)shaders.size();
    for (int way = 0; way < 2; way++) for (uint32_t i : intrinsics) {
        PlanShader s = shaders[i];
        if (way) s.flags |= 128; else s.nv = 8;
        PlanItem t = none();
        t.s[0] = (uint32_t)shaders.size();
        shaders.push_back(s);
        items.push_back(t);
    }

    if (standard.shader != NOTHING) for (const Named& a : anyAlone) {
        Ray y = {standard.shader, a.shader, standard.name, a.name, 0};
        std::array<uint32_t, 11> key;
        memcpy(key.data(), &y, sizeof y);
        groups.emplace(key, y);
    }
    // Those of ray tracing go last: no pipeline of the plan has them
    std::vector<Ray> list;
    size_t withAny = 0, ofSystem = 0;
    for (auto& g : groups) {
        Ray y = g.second;
        y.shader += (uint32_t)shaders.size();
        if (y.any != NOTHING) { y.any += (uint32_t)shaders.size(); withAny++; }
        ofSystem += y.system;
        list.push_back(y);
    }
    std::stable_sort(list.begin(), list.end(), [](const Ray& a, const Ray& b) { return a.system > b.system; });
    shaders.insert(shaders.end(), rayShaders.begin(), rayShaders.end());

    if (FILE* r = _wfopen((work / "plan.txt").c_str(), L"wb")) {
        fprintf(r, "Battlefield V, DirectX 12\n%zu packages (%u not understood, %u files closed), %zu files\n%zu databases and shaders alone (%u not read), %u with their list; %u copies, %zu different; %u of ray tracing\n%.0f MB of shaders, %u combinations listed, %zu different\n\n",
                packages.size(), odd, closed, all, bases.size(), unread, tables, copies, (size_t)real, rays, at / 1048576.0, rows, joins.size());
        fprintf(r, "Plan: %zu pipelines\n  vertex+pixel %u\n  vertex only %u\n  tessellation %u\n  compute %u (%u with the root signatures of the system)\n  system, vertex+pixel %u\n  system, compute %u, and %zu of them for NVIDIA's extensions, in two ways\nVertex and pixel shaders in no combination: %u\nPixel shaders of the system that nothing fits: %u\nRay tracing: %zu shaders, %zu collections: %zu of the system, %zu closest hit alone, %zu with any hit (%u not understood)\n\n",
                items.size(), pairs, alone, tess, compute, others, systemPairs, systemCompute, intrinsics.size(), unlisted, lonely,
                rayShaders.size(), list.size(), ofSystem, list.size() - ofSystem - withAny, withAny, odder);
        if (!marks.empty()) {
            fprintf(r, "Flags of those with any hit:");
            for (auto& x : marks) fprintf(r, " %X=%u", x.first, x.second);
            fprintf(r, "\n\n");
        }
#ifndef CACHESMITH
        wchar_t local[MAX_PATH] = L"";
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) && fs::is_directory(fs::path(local) / "Battlefield V" / "shaders", ec)) {
            const recipes::List used = recipes::all(fs::path(local) / "Battlefield V" / "shaders");
            static const char* kinds[6] = {"vertex", "pixel", "domain", "hull", "geometry", "compute"};
            size_t have[6] = {}, miss[6] = {}, shown = 0;
            std::string which;
            for (auto& u : used.shaders) {
                if (names.count(u.first)) { have[u.second.stage]++; continue; }
                miss[u.second.stage]++;
                char line[120];
                snprintf(line, sizeof line, "  %016llx %-8s %7u bytes, in %u pipelines\n", (unsigned long long)u.first, kinds[u.second.stage], u.second.size, u.second.times);
                if (shown++ < 200) which += line;
            }
            fprintf(r, "What the game wrote down that it has used: %zu files (%zu not understood), %zu pipelines, %zu shaders\n", used.files, used.odd, used.pipelines, used.shaders.size());
            for (int k = 0; k < 6; k++) if (have[k] + miss[k]) fprintf(r, "  %-8s %6zu are here, %zu are not\n", kinds[k], have[k], miss[k]);
            fprintf(r, "%s\n", which.c_str());
        }
#endif
        fputs(lines.c_str(), r);
        fclose(r);
    }
    FILE* bin = _wfopen((work / "plan.bin").c_str(), L"wb");
    if (!bin) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {unreal::PLAN_MAGIC, 2, (uint32_t)shaders.size(), 0, (uint32_t)items.size(), 0, OURS, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin) == 1;
    for (const fs::path& x : {pack, game / "bfv.exe"}) {  // the second one only says where the game is
        const auto name = x.u8string();
        const uint32_t n = (uint32_t)name.size();
        ok &= fwrite(&n, 4, 1, bin) == 1 && fwrite(name.data(), 1, n, bin) == n;
    }
    ok &= fwrite(shaders.data(), sizeof(PlanShader), shaders.size(), bin) == shaders.size();
    ok &= items.empty() || fwrite(items.data(), sizeof(PlanItem), items.size(), bin) == items.size();
    ok = !fclose(bin) && ok;
    fs::remove(work / "rays.bin", ec);
    if (!list.empty()) {
        std::ofstream f(work / "rays.bin", std::ios::binary);
        const uint32_t n = (uint32_t)list.size();
        f.write((const char*)&n, 4);
        f.write((const char*)list.data(), (std::streamsize)(list.size() * sizeof(Ray)));
        f.close();
        ok = f && ok;
    }
    if (!ok) result.error = "Disk full: cannot save the plan";
    else if (items.empty()) result.error = "No pipelines could be planned";
    result.shaders = real;
    result.fresh = (unsigned)items.size();
    return result;
}
}  // namespace frostbite
