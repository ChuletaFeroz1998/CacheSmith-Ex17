// Path of Exile 2 (its own engine), DirectX 12. Its shaders come compiled in Bundles2\ShadersDX12\Folders\<xx>\
// shadercached3d12[.N].bundle.bin, not encrypted: blocks of 256 KB in Oodle, and inside one file after another:
//   u8 10, u32[3] thread group, u16 resources, 24 bytes each (name hash, number, register, size, kind, dimension),
//   u16 fields, 20 bytes each, 8 bytes, the DXBC container, 4 bytes
// What the driver keeps depends only on the shader and on the whole root signature, which the game makes for each pipeline:
//   a descriptor for each constant buffer (vertex, then pixel; in the order of the file), a table of 16 samplers, up to three
//   shared groups of resources (the place in the table is the number of the resource, and the empty ones are not declared) and
//   a table for what the shader has of its own.
// No file says which root signature goes with each shader, but two things tell it almost whole: the names of the resources of
// the vertex and the pixel shader that go together (what they pass to each other is nearly unique to each material), and a rule:
// a resource that is written somewhere comes after its own place for writing, which is left empty. What is left (how many more
// resources the material has that neither of them uses) is taken from how often it happens in a recording (poe2_forms.h).
// The game is only read: nothing is ever put in its folder, as it checks its own files.
#pragma once
#include <atomic>
#include <cmath>
#include <tuple>
#include <bitset>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include "poe2_common.h"
#include "poe2_forms.h"
#include "unreal_plan.h"

namespace poe2 {
using namespace unreal;
#ifndef VK_LEAST
#define VK_LEAST .03  // how likely it must be to try it with a vertex shader, in Vulkan
#define VK_MANY .5
#define VK_FEW 1
#define VK_MANYV .5
#define VK_FEWV 0
#define VK_SAME 20
#define VK_USE 1
#define VK_EMPTY 1
#define VK_WHOLE .12
#define VK_LEASTP .06  // the same with a pixel shader: its resources and its formats and blend together
#endif
static const unsigned RULES = 102;  // in PlanHeader::rules
typedef std::bitset<256> Regs;      // t0 to t127, u0 to u127
struct Range { bool uav; uint32_t reg, count, place; };
struct Form { std::vector<std::vector<Range>> groups; Regs has; };
// "Gt0,21,0;u0,1,21 Gt40,3,0", or "-" without shared groups.
inline Form readForm(const char* p) {
    Form f;
    for (; *p; p++) {
        if (*p == ' ' || *p == '-' || *p == ';') continue;
        if (*p == 'G') { f.groups.emplace_back(); continue; }
        if (f.groups.empty() || (*p != 't' && *p != 'u')) break;
        Range r; char* e;
        r.uav = *p == 'u';
        r.reg = strtoul(p + 1, &e, 10); r.count = *e ? strtoul(e + 1, &e, 10) : 0; r.place = *e ? strtoul(e + 1, &e, 10) : 0;
        for (uint32_t k = 0; k < r.count && r.reg + k < 128; k++) f.has.set((r.uav ? 128 : 0) + r.reg + k);
        f.groups.back().push_back(r);
        p = e - 1;
    }
    return f;
}
static const char PASS_GROUP[] = "Gt0,21,0;t21,2,22;t23,17,25;u0,1,21;u1,1,24";
typedef std::vector<std::pair<std::pair<int, int>, unsigned>> Often;
struct Known {
    std::map<std::pair<uint32_t, uint32_t>, std::map<int, double>> gaps;  // register, name -> which ones come after an empty place
    std::map<std::string, Often> more;                                    // sizes of the object constants -> registers after the last, third group
    std::map<uint32_t, Often> compute;
    std::map<std::string, Often> cases;                                   // level and case (see poe2_forms.h)
    std::vector<std::pair<unsigned, std::string>> whole;                  // compute, as they were
    Known() {
        for (const char* line : SEEN) {
            std::vector<std::string> w;
            for (const char* p = line; *p;) { const char* e = strchr(p, ' '); if (!e) e = p + strlen(p); w.emplace_back(p, e); p = *e ? e + 1 : e; }
            if (w[0] == "G") {
                auto& g = gaps[{(uint32_t)atoi(w[1].c_str()), (uint32_t)strtoul(w[2].c_str(), nullptr, 16)}];
                double all = 0;
                for (size_t i = 3; i < w.size(); i++) { int a = 0; unsigned n = 0; sscanf(w[i].c_str(), "%d:%u", &a, &n); g[a] = n; all += n; }
                for (auto& x : g) x.second /= all;
            } else if (w[0] == "E") {
                auto& o = more[w[1] + " " + w[2]];
                for (size_t i = 3; i < w.size(); i++) { int a = 0, b = 0; unsigned n = 0; sscanf(w[i].c_str(), "%d,%d:%u", &a, &b, &n); o.push_back({{a, b}, n}); }
            } else if (w[0] == "N") {
                auto& o = cases[w[1] + " " + w[2]];
                for (size_t i = 3; i < w.size(); i++) { int a = 0, b = 0; unsigned n = 0; sscanf(w[i].c_str(), "%d,%d:%u", &a, &b, &n); o.push_back({{a, b}, n}); }
            } else if (w[0] == "C") {
                auto& o = compute[(uint32_t)atoi(w[1].c_str())];
                for (size_t i = 2; i < w.size(); i++) { int b = 0; unsigned n = 0; sscanf(w[i].c_str(), "%d:%u", &b, &n); o.push_back({{0, b}, n}); }
            } else if (w[0] == "F") {
                std::string g;
                for (size_t i = 4; i < w.size(); i++) g += (g.empty() ? "" : " ") + w[i];
                whole.push_back({(unsigned)atoi(w[2].c_str()), g.empty() ? "-" : g});
            }
        }
        std::stable_sort(whole.begin(), whole.end(), [](auto& a, auto& b) { return a.first > b.first; });
    }
};
inline const Known& known() { static const Known k; return k; }
enum : uint32_t { C_PASS = 0x14477bfc, C_OBJECT = 0x06618b34, C_PIPELINE = 0x18f463ee };  // names of the shared constants
// Those that have an empty place before (the same buffer, for writing).
inline bool hasGap(uint32_t name) { return name == 0xd4e3a60c || name == 0x87786f58 || name == 0x33c46edb || name == 0x2cff0cc6 || name == 0x8a699a13; }
static const std::vector<uint32_t> GAPS[] = {{}, {40, 41}, {40, 42, 43}, {40, 42, 43, 46, 47}, {45, 46}, {41, 42}, {42, 43}};
// The third group has always the same three: which place this one has in it, or -1.
inline int inThird(uint32_t name) { return name == 0x05964536 || name == 0x4bdce32a ? 0 : name == 0x127b73d9 || name == 0x9acc4480 ? 1 : name == 0x8a5c3d80 ? 2 : -1; }

// ---- the bundles
struct Bundle {
    std::ifstream f;
    uint32_t plain = 0, count = 0, block = 0;
    std::vector<uint64_t> at;  // where each block begins; one more at the end
    bool open(const fs::path& p) {
        f.open(p, std::ios::binary);
        uint8_t h[60];
        if (!f.read((char*)h, 60)) return false;
        plain = dxbc::u32(h); count = dxbc::u32(h + 36); block = dxbc::u32(h + 40);
        if (!block || block > 1u << 24 || count != (plain + (uint64_t)block - 1) / block || count > 100000) return false;
        std::vector<uint32_t> n(count);
        if (count && !f.read((char*)n.data(), 4ull * count)) return false;
        at.assign(1, 60 + 4ull * count);
        for (uint32_t x : n) at.push_back(at.back() + x);
        return true;
    }
    bool read(uint32_t i, uint8_t* out, Bytes& tmp) {
        tmp.resize((size_t)(at[i + 1] - at[i]) + 64);  // the decoder may look a little further
        f.clear();
        f.seekg((std::streamoff)at[i]);
        if (!f.read((char*)tmp.data(), (std::streamsize)(at[i + 1] - at[i]))) return false;
        return oodle::unpack(tmp.data(), (size_t)(at[i + 1] - at[i]), out, std::min<size_t>(block, plain - (size_t)i * block));
    }
};
// For the helper: pieces of a bundle, without unpacking it whole. One per thread and bundle.
struct Piece {
    Bundle b;
    bool ok = false;
    uint32_t have = NOTHING;
    Bytes data, tmp;
    explicit Piece(const fs::path& p) { ok = b.open(p); }
    bool get(uint64_t at, uint32_t size, Bytes& out) {
        if (!ok || at + size > b.plain) return false;
        out.resize(size);
        for (uint32_t done = 0; done < size;) {
            const uint32_t i = (uint32_t)((at + done) / b.block), from = (uint32_t)((at + done) % b.block);
            if (i != have) { data.resize(b.block); have = NOTHING; if (!b.read(i, data.data(), tmp)) return false; have = i; }
            const uint32_t n = std::min(size - done, b.block - from);
            memcpy(&out[done], &data[from], n);
            done += n;
        }
        return true;
    }
};
inline std::vector<fs::path> bundles(const fs::path& game, bool vulkan = false) {
    const char* const name = vulkan ? "shadercachevulkan" : "shadercached3d12";
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator i(game / "Bundles2" / (vulkan ? "ShadersVulkan" : "ShadersDX12") / "Folders", ec), end; !ec && i != end; i.increment(ec)) {
        std::error_code e;
        for (fs::directory_iterator k(i->path(), e), stop; !e && k != stop; k.increment(e)) {
            const std::string n = lower(k->path().filename().string());
            if (n.compare(0, strlen(name), name) == 0 && n.size() > 11 && n.compare(n.size() - 11, 11, ".bundle.bin") == 0) out.push_back(k->path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

struct Shader {
    PlanShader p;
    std::vector<uint8_t> cbs;
    std::vector<uint32_t> res;  // kind << 16 | uav << 15 | register
    std::vector<std::pair<uint32_t, uint32_t>> own;  // t40 and on: register, name
    uint32_t u2 = 0;            // name of what is there
    uint32_t object = 0, pipeline = 0;  // size of those constants, 0 without them
    bool pass = false;
    uint64_t digest = 0, fields = 0;  // to study: which shader it is, and a sum of the fields of its constants
    uint32_t sig = 0;           // what goes from one stage to the other
    bool wanted = false;
};
struct Link { std::string name; uint32_t index, reg, mask, type; };
inline std::string links(const uint8_t* b, size_t size, const char* kind, std::vector<Link>& out) {
    uint32_t len = 0;
    const uint8_t* c = dxbc::chunk(b, size, kind, &len);
    out.clear();
    if (!c || len < 8) return "";
    const uint32_t n = dxbc::u32(c);
    if (n > 64 || 8ull + 32ull * n > len) return "";
    std::string key;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = c + 12 + 32 * i;
        const uint32_t name = dxbc::u32(e);
        Link l;
        if (name >= len || dxbc::u32(e + 16) == NOTHING) continue;
        l.name = lower(std::string((const char*)c + name, strnlen((const char*)c + name, len - name)));
        l.index = dxbc::u32(e + 4); l.type = dxbc::u32(e + 12); l.reg = dxbc::u32(e + 16); l.mask = e[20];
        if (l.name == "sv_isfrontface" || l.name == "sv_sampleindex" || l.name == "sv_primitiveid" || l.name == "sv_coverage") continue;  // the card gives them
        key += l.name + "," + std::to_string(l.index) + "," + std::to_string(l.reg) + "," + std::to_string(l.mask) + "," + std::to_string(l.type) + ";";
        out.push_back(l);
    }
    return key;
}
inline bool fits(const std::vector<Link>& out, const std::vector<Link>& in) {
    for (const Link& i : in) {
        bool ok = false;
        for (const Link& o : out) ok |= o.reg == i.reg && o.index == i.index && o.type == i.type && (o.mask & i.mask) == i.mask && o.name == i.name;
        if (!ok) return false;
    }
    return true;
}
struct File { FILE* f; ~File() { if (f) fclose(f); } };
typedef std::vector<std::pair<double, std::string>> Forms;  // the likely ones, best first
inline std::string third(uint32_t first, int count) { return count ? " Gt" + std::to_string(first) + "," + std::to_string(count) + ",0" : ""; }
inline Forms sorted(const std::map<std::string, double>& all, double least) {
    Forms o;
    for (auto& x : all) if (x.second > least) o.push_back({x.second, x.first});
    std::sort(o.begin(), o.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    return o;
}
inline std::string groupsUpTo(int gaps, uint32_t last, int size) {
    std::string s = PASS_GROUP;
    uint32_t place = 0, from = 0, at = 0;
    for (uint32_t r = 40; r <= last; r++) {
        const bool gap = std::find(GAPS[gaps].begin(), GAPS[gaps].end(), r) != GAPS[gaps].end();
        if (gap || r == 40) {
            if (r > 40) s += std::to_string(from) + "," + std::to_string(r - from) + "," + std::to_string(at) + ";t";
            else s += " Gt";
            from = r;
            at = place += gap;
        }
        place++;
    }
    if (last >= 40) s += std::to_string(from) + "," + std::to_string(last + 1 - from) + "," + std::to_string(at);
    return s + third(last + 1, size);
}
// To study what fails: other root signatures for two shaders that go together, with a number that says what is different.
inline std::vector<std::pair<unsigned, std::string>> others(const Shader& v, const Shader& p) {
    std::vector<std::pair<unsigned, std::string>> out;
    std::map<uint32_t, uint32_t> names(v.own.begin(), v.own.end());
    for (auto& x : p.own) names.insert(x);
    if (!v.pass && !p.pass) return out;
    for (auto& x : names) if (inThird(x.second) >= 0) return out;  // the end is seen
    const uint32_t top = names.empty() ? 39 : names.rbegin()->first;
    std::vector<int> gaps;
    for (int i = 0; i < (int)(sizeof GAPS / sizeof *GAPS); i++) {
        bool ok = true;
        for (auto& x : names) ok &= (std::find(GAPS[i].begin(), GAPS[i].end(), x.first) != GAPS[i].end()) == hasGap(x.second);
        // Two that only differ further than what is used are the same for now.
        if (ok) gaps.push_back(i);
    }
    const Known& k = known();
    std::vector<std::pair<double, int>> order;
    for (int i : gaps) {
        double w = 1e-3 / (1 + i);
        for (auto& x : names) { auto g = k.gaps.find(x); if (g != k.gaps.end()) { auto n = g->second.find(i); if (n != g->second.end()) w += n->second; } }
        order.push_back({-w, i});
    }
    std::sort(order.begin(), order.end());
    if (order.empty()) return out;
    for (unsigned e = 0; e <= 8; e++) out.push_back({e, groupsUpTo(order[0].second, top + e, 0)});
    for (unsigned e = 0; e <= 3; e++) out.push_back({10 + e, groupsUpTo(order[0].second, top + e, 3)});
    for (size_t i = 1; i < order.size() && i < 4; i++) for (unsigned e = 0; e <= 1; e++) out.push_back({20 + 2 * (unsigned)i + e, groupsUpTo(order[i].second, top + e, 0)});
    return out;
}
inline std::vector<std::pair<unsigned, std::string>> others(const Shader& c) {
    std::vector<std::pair<unsigned, std::string>> out;
    if (!c.pass || (c.u2 && c.u2 != 0x36a18ef4)) return out;
    uint32_t top = 0, t40 = 0;
    for (auto& x : c.own) if (inThird(x.second) >= 0) return out; else { top = x.first; t40 |= x.first == 40 || x.first == 41; }
    if (t40) return out;
    for (uint32_t d = 0; d < 2; d++) for (int size : {0, 3}) for (uint32_t more = 0; more < 4; more++) {
        const uint32_t first = 46 + d, n = (top >= first ? top + 1 - first : 0) + more;
        std::string s = std::string(PASS_GROUP) + " Gt42," + std::to_string(2 + d) + ",4";
        if (n) s += ";t" + std::to_string(first) + "," + std::to_string(n) + "," + std::to_string(10 + d);
        s += ";u2,1,0;u3,1,2;u4,1," + std::to_string(6 + d) + ";u5,1," + std::to_string(8 + d);
        out.push_back({40 + d * 8 + (size ? 4 : 0) + more, s + third(first + n, size)});
    }
    return out;
}
// What the shaders of a material use between them: where the third group begins, or -1, and the last register before it.
struct Material { int third = -1, last = 39; };
// A vertex and a pixel shader of the same material. Empty if they cannot be.
inline Forms likely(const Shader& v, const Shader& p, const Material* m) {
    if (!v.pass && !p.pass) return {{.95, "-"}, {.05, PASS_GROUP}};
    std::map<uint32_t, uint32_t> names(v.own.begin(), v.own.end());
    for (auto& x : p.own) if (names.insert(x).first->second != x.second) return {};
    const Known& k = known();
    std::vector<std::pair<double, int>> gaps;
    double all = 0;
    for (int i = 0; i < (int)(sizeof GAPS / sizeof *GAPS); i++) {
        double w = 1e-3 / (1 + i);
        bool ok = true;
        for (auto& x : names) {
            const bool in = std::find(GAPS[i].begin(), GAPS[i].end(), x.first) != GAPS[i].end();
            if (in != hasGap(x.second)) { ok = false; break; }
            auto g = k.gaps.find(x);
            if (g != k.gaps.end()) { auto n = g->second.find(i); if (n != g->second.end()) w += n->second; }
        }
        if (ok) { gaps.push_back({w, i}); all += w; }
    }
    int start = -1;
    for (auto& x : names) if (inThird(x.second) >= 0) start = (int)x.first - inThird(x.second);
    const int top = names.empty() ? 39 : (int)names.rbegin()->first;
    std::vector<std::tuple<double, int, int>> ends;  // weight, last register of the second group, size of the third
    if (start >= 40) {
        if (top < start + 3) ends = {{.95, start - 1, 3}, {.05, start - 1, 6}};
        else ends = {{1, start - 1, 6}};
    } else {
        // From how often it happens in all the cases to how often in the ones like this, giving more weight to these the more there are.
        bool gap = false, trail = false;
        for (auto& x : names) { gap |= hasGap(x.second); trail |= x.second == 0x33c46edb || x.second == 0x2cff0cc6; }
        const int kind = !gap ? 0 : trail ? 1 : 2, used = std::min(top - 39, 7), more = !m ? -1 : m->last <= top ? 0 : std::min(m->last - top, 3), third = m && m->third >= 0 ? 2 : 0;
        const std::string end = std::to_string(more) + "," + std::to_string(third), first = std::to_string(kind) + ",";
        std::map<std::pair<int, int>, double> now;
        for (const std::string& key : {std::string("4 -"), "3 " + end, "2 " + first + end, "1 " + first + std::to_string(std::min(used, 3)) + "," + end, "0 " + first + std::to_string(used) + "," + end}) {
            auto c = k.cases.find(key);
            if (c == k.cases.end()) continue;
            double n = 0;
            for (auto& x : c->second) n += x.second / 10.0;
            for (auto& x : now) x.second *= 6 / (n + 6);
            for (auto& x : c->second) now[x.first] += x.second / 10.0 / (n + 6);
        }
        for (auto& x : now) if (top + x.first.first >= 39) ends.push_back({x.second, top + x.first.first, x.first.second});
    }
    std::map<std::string, double> out;
    for (auto& g : gaps) for (auto& e : ends) {
        const uint32_t last = (uint32_t)std::get<1>(e);
        out[groupsUpTo(g.second, last, std::get<2>(e))] += g.first / all * std::get<0>(e);
    }
    return sorted(out, .002);
}
inline Forms likely(const Shader& c) {
    if (!c.pass) return {{1, "-"}};
    const Known& k = known();
    std::map<uint32_t, uint32_t> names(c.own.begin(), c.own.end());
    std::map<std::string, double> out;
    auto at = [&](uint32_t r) { auto x = names.find(r); return x == names.end() ? 0 : x->second; };
    if ((c.u2 && c.u2 != 0x36a18ef4) || at(40)) {  // not the usual particles: one of those seen that has all it uses
        Regs mine;
        for (uint32_t r : c.res) mine.set((r >> 15 & 1 ? 128 : 0) + (r & 127));
        for (auto& f : k.whole) if ((mine & ~readForm(f.second.c_str()).has).none()) out[f.second] = f.first;
        return sorted(out, 0);
    }
    const bool spline = at(44) == 0x057298e6;
    int start = -1;
    uint32_t top = 0;
    for (auto& x : names) if (inThird(x.second) >= 0) start = (int)x.first - inThird(x.second); else top = x.first;
    auto put = [&](bool with, int size, double w) {
        const uint32_t d = with, first = 46 + d;  // the first of its textures
        const uint32_t n = start >= (int)first ? start - first : top >= first ? top + 1 - first : 0;
        std::string s = PASS_GROUP;
        s += " Gt42," + std::to_string(2 + d) + ",4";
        if (n) s += ";t" + std::to_string(first) + "," + std::to_string(n) + "," + std::to_string(10 + d);
        s += ";u2,1,0;u3,1,2;u4,1," + std::to_string(6 + d) + ";u5,1," + std::to_string(8 + d);
        out[s + third(first + n, size)] += w;
    };
    Often o = {{{0, 3}, 1}, {{0, 0}, 1}};
    if (start >= 0) o = {{{0, 3}, 9}, {{0, 6}, 1}};
    else { auto x = k.compute.find(c.object); if (x != k.compute.end()) o = x->second; if (o.size() == 1) o.push_back({{0, o[0].first.second ? 0 : 3}, 0}); }
    double all = 0;
    for (auto& x : o) all += x.second;
    for (auto& x : o) put(spline, x.first.second, x.second / all + .02);
    if (!spline && !at(44)) for (auto& x : o) put(true, x.first.second, .1 * x.second / all);
    return sorted(out, 0);
}

}  // namespace poe2
#include "poe2_vulkan.h"
namespace poe2 {
// `part`: only one of every `part` shaders, to try (they are spread by a hash). `forms`: root signatures for each pixel shader.
inline Plan plan(const fs::path& game, const fs::path& out, const Progress& progress, unsigned part, unsigned pixelForms, unsigned vertexForms, unsigned computeForms, bool index = false, bool study = false, bool vulkan = false) {
    Plan result;
    const std::vector<fs::path> files = bundles(game, vulkan);
    if (files.empty()) { result.error = vulkan ? "The game's Vulkan shaders were not found (Bundles2\\ShadersVulkan)" : "The game's DirectX 12 shaders were not found (Bundles2\\ShadersDX12)"; return result; }
    if (files.size() > 65000) { result.error = "Too many files of shaders"; return result; }
    std::vector<Shader> all;
    std::map<std::string, uint32_t> sigIds[2];
    std::vector<std::vector<Link>> sigs[2];  // what vertex shaders give, what pixel shaders ask for
    std::unordered_map<std::string, uint32_t> digests;
    std::mutex m;
    std::atomic<size_t> next{0}, finished{0};
    std::atomic<unsigned> unread{0}, broken{0}, stages[7] = {};
    std::atomic<uint64_t> repeated{0}, bytes{0};
    std::atomic<bool> stop{false};
    auto work = [&] {
        Bytes data, tmp;
        std::vector<Shader> mine;
        std::vector<std::string> ids, keys;
        std::vector<std::vector<Link>> ls;
        for (size_t i; !stop && (i = next++) < files.size(); finished++) {
            Bundle b;
            if (!b.open(files[i])) { unread++; continue; }
            data.resize((size_t)b.plain + 64);
            bool ok = true;
            try { for (uint32_t k = 0; k < b.count && ok; k++) ok = b.read(k, &data[(size_t)k * b.block], tmp); } catch (std::exception&) { ok = false; }
            if (!ok) { unread++; continue; }
            const std::string folder = files[i].parent_path().filename().string();
            const bool wanted = part < 2 || strtoul(folder.c_str(), nullptr, 16) % part == 0;
            mine.clear(); ids.clear(); keys.clear(); ls.clear();
            size_t at = 0;
            if (vulkan) for (vk::Reader r{data.data(), b.plain, 0}; at < b.plain;) {
                Shader s;
                s.p = {}; s.p.pak = (uint16_t)i; s.wanted = wanted;
                std::string key, id; std::vector<Link> l;
                if (!vk::parse(r, s, key, l, id)) break;
                at = r.at;
                stages[s.p.stage == SP ? 0 : s.p.stage == SV ? 1 : s.p.stage == SC ? 5 : 6]++;
                if (s.p.stage == 255) continue;
                keys.push_back(key); ids.push_back(id); ls.push_back(std::move(l)); mine.push_back(std::move(s));
            }
            while (!vulkan && at + 40 < b.plain) {
                const uint8_t* d = &data[at];
                const size_t room = b.plain - at;
                const size_t n = d[13] | d[14] << 8;
                size_t q = 15 + 24 * n;
                if (d[0] != 10 || q + 2 > room) break;
                uint64_t fields = 0;  // the constants of the material: the same in all its shaders
                const size_t many = d[q] | d[q + 1] << 8;
                if (q + 2 + 20 * many > room) break;
                for (size_t k = 0; k < many; k++) {
                    if (std::binary_search(std::begin(COMMON), std::end(COMMON), dxbc::u32(d + q + 2 + 20 * k))) continue;
                    uint64_t h = 14695981039346656037ull;
                    for (int b = 0; b < 20; b++) h = (h ^ d[q + 2 + 20 * k + b]) * 1099511628211ull;
                    fields += h;
                }
                q += 2 + 20 * many + 8;
                if (q + 32 > room || memcmp(d + q, "DXBC", 4)) break;
                const uint32_t size = dxbc::u32(d + q + 24);
                if (size < 32 || size > room - q) break;
                Shader s;
                s.p = {};
                s.p.at = at + q; s.p.size = s.p.plain = size; s.p.pak = (uint16_t)i;
                uint32_t len = 0;
                const uint8_t* code = dxbc::chunk(d + q, size, "DXIL", &len);
                static const uint8_t stageOf[6] = {SP, SV, SG, SH, SD, SC};
                const uint32_t kind = code && len >= 4 ? dxbc::u32(code) >> 16 : 99;
                stages[std::min<uint32_t>(kind, 6)]++;
                if (kind == 0 || kind == 1 || kind == 5) {
                    s.p.stage = stageOf[kind];
                    bool strange = false;
                    for (size_t r = 0; r < n; r++) {
                        const uint8_t* e = d + 15 + 24 * r;
                        const uint32_t reg = dxbc::u32(e + 8), type = dxbc::u32(e + 16), name = dxbc::u32(e);
                        if (type == 0) {
                            s.cbs.push_back((uint8_t)reg);
                            if (name == C_PASS) s.pass = true;
                            if (name == C_OBJECT) s.object = dxbc::u32(e + 12);
                            if (name == C_PIPELINE) s.pipeline = dxbc::u32(e + 12);
                        }
                        else if (type != 3) {
                            const bool uav = type == 4 || type == 6 || type == 8;
                            if (reg > 127 || type > 8) { strange = true; continue; }
                            s.res.push_back(type << 16 | (uint32_t)uav << 15 | reg);
                            if (!uav && reg >= 40) s.own.push_back({reg, name});
                            if (uav && reg == 2) s.u2 = name;
                        }
                    }
                    if (strange) broken++;
                    else {
                        s.wanted = wanted;
                        ls.emplace_back();
                        keys.push_back(kind == 5 ? "" : links(d + q, size, kind == 1 ? "OSG1" : "ISG1", ls.back()));
                        ids.emplace_back((const char*)d + q + 4, 16);
                        memcpy(&s.digest, d + q + 4, 8);
                        s.fields = fields;
                        ids.back() += std::to_string(size);
                        mine.push_back(std::move(s));
                    }
                }
                at += q + size + 4;
            }
            if (at != b.plain) broken++;
            bytes += b.plain;
            std::lock_guard<std::mutex> guard(m);
            for (size_t k = 0; k < mine.size(); k++) {
                auto put = digests.insert({ids[k], (uint32_t)all.size()});
                if (!put.second) { repeated++; all[put.first->second].wanted |= mine[k].wanted; continue; }
                if (mine[k].p.stage != SC) {
                    const int w = mine[k].p.stage == SP;
                    auto id = sigIds[w].insert({keys[k], (uint32_t)sigs[w].size()});
                    if (id.second) sigs[w].push_back(ls[k]);
                    mine[k].sig = id.first->second;
                }
                all.push_back(std::move(mine[k]));
            }
        }
    };
    std::vector<std::thread> threads;
    for (int t = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 12)); t--;) threads.emplace_back(work);
    try {
        while (finished < files.size()) { progress((unsigned)finished, (unsigned)files.size()); Sleep(100); }
    } catch (...) {
        stop = true;
        for (auto& t : threads) t.join();
        throw;
    }
    for (auto& t : threads) t.join();
    digests.clear();

    // To study without the game: everything the choice below is made from.
    if (index) if (File f{openFile(out / "poe2_index.bin", "wb")}; f.f) {
        std::vector<uint8_t> b;
        auto put = [&](const void* v, size_t n) { b.insert(b.end(), (const uint8_t*)v, (const uint8_t*)v + n); if (b.size() > 1 << 20) { fwrite(b.data(), 1, b.size(), f.f); b.clear(); } };
        auto u8 = [&](uint32_t v) { const uint8_t x = (uint8_t)v; put(&x, 1); };
        auto u32 = [&](uint32_t v) { put(&v, 4); };
        for (int w = 0; w < 2; w++) {
            u32((uint32_t)sigs[w].size());
            for (auto& s : sigs[w]) {
                u8((uint32_t)s.size());
                for (const Link& l : s) { uint32_t h = 2166136261u; for (char c : l.name) h = (h ^ (uint8_t)c) * 16777619u; u32(h); u8(l.index); u8(l.reg); u8(l.mask); u8(l.type); }
            }
        }
        u32((uint32_t)all.size());
        for (const Shader& s : all) {
            put(&s.digest, 8); put(&s.fields, 8); u8(s.p.stage); u8(s.pass); u32(s.object); u32(s.pipeline); u32(s.sig); u32(s.u2);
            u8((uint32_t)s.cbs.size()); for (uint8_t c : s.cbs) u8(c);
            u8((uint32_t)s.res.size()); for (uint32_t x : s.res) u32(x);
            u8((uint32_t)s.own.size()); for (auto& x : s.own) { if (vulkan) u32(x.first); else u8(x.first); u32(x.second); }
        }
        fwrite(b.data(), 1, b.size(), f.f);
    }

    // Which vertex shaders can go with which pixel shaders, by what they hand over.
    std::vector<std::vector<uint32_t>> vertexOf(sigs[1].size()), pixelOf(sigs[0].size());
    {
        // Tens of thousands of each: only those that have the least common thing it asks for are looked at.
        auto keyOf = [](const Link& l) { return l.name + "," + std::to_string(l.index) + "," + std::to_string(l.reg) + "," + std::to_string(l.type); };
        std::unordered_map<std::string, std::vector<uint32_t>> having;
        for (uint32_t v = 0; v < sigs[0].size(); v++) for (const Link& l : sigs[0][v]) {
            auto& x = having[keyOf(l)];
            if (x.empty() || x.back() != v) x.push_back(v);
        }
        std::vector<uint32_t> every(sigs[0].size());
        for (uint32_t v = 0; v < every.size(); v++) every[v] = v;
        static const std::vector<uint32_t> none;
        for (uint32_t p = 0; p < sigs[1].size(); p++) {
            const std::vector<uint32_t>* least = &every;
            for (const Link& l : sigs[1][p]) {
                auto x = having.find(keyOf(l));
                if (x == having.end()) { least = &none; break; }
                if (x->second.size() < least->size()) least = &x->second;
            }
            for (uint32_t v : *least) if (fits(sigs[0][v], sigs[1][p])) { vertexOf[p].push_back(v); pixelOf[v].push_back(p); }
        }
    }
    // A test takes whole materials: a pixel shader and all the vertex shaders it can go with. That way what is compiled only to go
    // with another is wanted too, and the count comes out clean.
    if (part > 1) {
        std::vector<char> take[2] = {std::vector<char>(sigs[0].size()), std::vector<char>(sigs[1].size())};
        for (auto& x : sigIds[1]) {
            uint32_t h = 2166136261u;
            for (char c : x.first) h = (h ^ (uint8_t)c) * 16777619u;
            if ((h ^ h >> 15) % part || vertexOf[x.second].size() > 50) continue;
            take[1][x.second] = 1;
            for (uint32_t v : vertexOf[x.second]) take[0][v] = 1;
        }
        for (Shader& s : all) if (s.p.stage != SC) s.wanted = take[s.p.stage == SP][s.sig];
    }
    std::vector<uint32_t> pixels, vertexes, computes;
    for (uint32_t i = 0; i < all.size(); i++) {
        std::sort(all[i].own.begin(), all[i].own.end());
        (all[i].p.stage == SP ? pixels : all[i].p.stage == SV ? vertexes : computes).push_back(i);
    }
    // Those that are the same for this: what they pass, their constants and the names of their resources.
    struct Class { uint32_t one = 0; std::vector<uint32_t> members; };
    std::vector<Class> classes[2];
    std::vector<uint32_t> classOf(all.size(), NOTHING);
    std::vector<std::vector<uint32_t>> bySig[2];
    for (int w = 0; w < 2; w++) {
        bySig[w].resize(sigs[w].size());
        std::unordered_map<std::string, uint32_t> ids;
        for (uint32_t i : w ? pixels : vertexes) {
            const Shader& s = all[i];
            std::string id = std::to_string(s.sig) + "/" + std::string((const char*)s.cbs.data(), s.cbs.size()) + "/" + std::to_string(s.object) + "/" + std::to_string(s.pipeline) + (s.pass ? "p" : "/") + std::to_string(s.fields) + "/";
            id.append((const char*)s.own.data(), s.own.size() * sizeof s.own[0]);
            auto put = ids.insert({id, (uint32_t)classes[w].size()});
            if (put.second) { classes[w].emplace_back(); classes[w].back().one = i; bySig[w][s.sig].push_back(put.first->second); }
            classOf[i] = put.first->second;
            classes[w][classOf[i]].members.push_back(i);
        }
    }
    std::vector<char> needed[2];  // classes with some shader that is wanted
    for (int w = 0; w < 2; w++) for (auto& c : classes[w]) { char n = 0; for (uint32_t i : c.members) n |= all[i].wanted; needed[w].push_back(n); }
    std::map<std::pair<uint64_t, uint32_t>, Material> materials;
    for (const Shader& s : all) if (s.fields && s.p.stage != SC) {
        Material& m = materials[{s.fields, s.pipeline}];
        if (vulkan) for (auto& x : s.own) { if (vk::setOf(x.first) == 2) m.last = std::max(m.last, (int)vk::number(x.first)); else if (vk::setOf(x.first) == 3) m.third = 1; }
        else for (auto& x : s.own) if (inThird(x.second) < 0) m.last = std::max(m.last, (int)x.first); else { const int a = (int)x.first - inThird(x.second); m.third = m.third < 0 ? a : std::min(m.third, a); }
    }
    auto materialOf = [&](const Shader& s) -> const Material* { auto x = s.fields ? materials.find({s.fields, s.pipeline}) : materials.end(); return x == materials.end() ? nullptr : &x->second; };
    std::vector<std::string> formText;
    std::unordered_map<std::string, uint32_t> formIds;
    auto formId = [&](const std::string& s) { auto put = formIds.insert({s, (uint32_t)formText.size()}); if (put.second) formText.push_back(s); return put.first->second; };
    // For each class, how likely each root signature is: the form and the constants of the other stage. With a partner that gives it.
    typedef std::pair<uint32_t, std::vector<uint8_t>> Whole;
    struct Vote { double weight = 0, best = 0; uint32_t partner = NOTHING; };
    std::vector<std::map<Whole, Vote>> votes[2] = {std::vector<std::map<Whole, Vote>>(classes[0].size()), std::vector<std::map<Whole, Vote>>(classes[1].size())};
    // What a vertex shader sees of its partner: its constants and, in Vulkan, which of its outputs it reads.
    auto seenOf = [&](const Shader& p) {
        std::vector<uint8_t> v = p.cbs;
        if (vulkan) { std::set<uint32_t> s; for (const Link& l : sigs[1][p.sig]) s.insert(l.reg); v.push_back(255); for (uint32_t x : s) v.push_back((uint8_t)x); }
        return v;
    };
    static const size_t MOST = 2500;  // a pixel shader that asks for nothing goes with every vertex shader
    size_t pairs = 0;
    for (uint32_t c = 0; c < classes[1].size(); c++) {
        const Shader& p = all[classes[1][c].one];
        if (c % 4096 == 0) progress((unsigned)files.size(), (unsigned)files.size());
        const std::vector<uint8_t> look = seenOf(p);
        std::vector<uint32_t> with;
        for (uint32_t v : vertexOf[p.sig]) for (uint32_t x : bySig[0][v]) with.push_back(x);
        for (int loose = 0; loose < 2 && votes[1][c].empty(); loose++)  // the second time, without asking for the same material constants
            for (size_t i = 0, step = std::max<size_t>(1, with.size() / MOST); i < with.size(); i += step) {
                const uint32_t x = with[i];
                if (!needed[1][c] && !needed[0][x]) continue;
                const Shader& v = all[classes[0][x].one];
                if (!loose && v.pipeline && p.pipeline && v.pipeline != p.pipeline) continue;
                const double same = v.fields && v.fields == p.fields ? (vulkan ? VK_SAME : 5) : 1, nv = same * std::pow((double)classes[0][x].members.size(), vulkan ? VK_MANYV : .5) * (vulkan ? std::pow((double)pixelOf[v.sig].size(), -VK_FEWV) * vk::use(v) : 1), np = same * std::pow((double)classes[1][c].members.size(), vulkan ? VK_MANY : .5) * (vulkan ? std::pow((double)with.size(), -VK_FEW) * std::pow(vk::use(p), VK_USE) : 1);
                pairs++;
                int r = 0;
                for (auto& f : vulkan ? vk::likely(v, p, materialOf(p.fields ? p : v)) : likely(v, p, materialOf(p.fields ? p : v))) {
                    if (r++ == 10) break;
                    const uint32_t id = formId(f.second);
                    auto add = [&](Vote& o, double w, uint32_t partner) { o.weight += w; if (w > o.best) { o.best = w; o.partner = partner; } };
                    add(votes[1][c][{id, v.cbs}], f.first * nv, x);
                    add(votes[0][x][{id, look}], f.first * np, c);
                }
            }
    }
    auto share = [](const std::map<Whole, Vote>& all, double weight) { double sum = 0; for (auto& x : all) sum += x.second.weight; return sum ? weight / sum : 0; };
    // The best one, and the others that have at least this chance; no more than `most`.
    // The pixel shader with nothing inside, of the shadows and the depth (Vulkan): any vertex shader fits, so nothing tells which. In a
    // recording, 169 of 2606 vertex shaders went with it, those that give little. With the resources they have with their other partners.
    if (vulkan) for (uint32_t x = 0; x < classes[1].size(); x++) {
        const Shader& p = all[classes[1][x].one];
        if (!p.cbs.empty() || !p.res.empty() || p.u2 || !sigs[1][p.sig].empty()) continue;
        const std::vector<uint8_t> look = seenOf(p);
        for (uint32_t c = 0; c < classes[0].size(); c++) {
            const size_t n = sigs[0][all[classes[0][c].one].sig].size();
            const double much = VK_EMPTY * (n < 7 ? .24 : n == 7 ? .18 : n < 12 ? .08 : n < 14 ? .05 : .01);
            std::map<uint32_t, double> forms;
            double sum = 0;
            for (auto& o : votes[0][c]) { forms[o.first.first] += o.second.weight; sum += o.second.weight; }
            for (auto& f : forms) { Vote& v = votes[0][c][{f.first, look}]; v.weight = f.second * much / (1 - std::min(.9, much)); v.partner = x; }
        }
        break;
    }
    auto best = [&](const std::map<Whole, Vote>& all, double least, unsigned most) {
        std::vector<std::pair<double, const std::pair<const Whole, Vote>*>> o;
        for (auto& x : all) o.push_back({-x.second.weight, &x});
        std::sort(o.begin(), o.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first < b.first : a.second->first < b.second->first; });
        double sum = 0;
        for (auto& x : o) sum -= x.first;
        size_t n = 0;
        while (n < o.size() && n < most && (!n || -o[n].first >= least * sum)) n++;
        o.resize(n);
        return o;
    };
    // form, constants of the vertex shader and of the pixel shader, class of interface of the vertex shader -> those that want it
    std::map<std::tuple<uint32_t, std::vector<uint8_t>, std::vector<uint8_t>, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>> wants;
    struct Alone { uint32_t shader, partner, rank; double sure; };
    std::vector<std::pair<uint32_t, Alone>> alone;  // form
    unsigned lonely = 0, without = 0, both = 0, aloneV = 0;
    for (uint32_t c = 0; c < classes[0].size(); c++) {
        std::vector<uint32_t> mine;
        for (uint32_t s : classes[0][c].members) if (all[s].wanted) mine.push_back(s);
        if (mine.empty()) continue;
        unsigned r = 0;
        for (auto& o : best(votes[0][c], vulkan ? VK_LEAST / vk::use(all[classes[0][c].one]) : .06, vertexForms)) {
            const Whole& w = o.second->first;
            auto& list = wants[std::make_tuple(w.first, all[mine[0]].cbs, w.second, all[mine[0]].sig)];
            for (uint32_t s : mine) { list.push_back({s, (uint32_t)alone.size()}); alone.push_back({w.first, {s, classes[1][o.second->second.partner].one, r, vulkan ? share(votes[0][c], -o.first) * vk::use(all[s]) : 1}}); }
            r++;
        }
        if (!r) lonely += (unsigned)mine.size();
    }
    struct Made { PlanItem t; unsigned rank; double sure = 1; };  // `sure`: how likely it is that the game uses it (Vulkan)
    std::vector<Made> made;
    std::vector<std::string> stateText;  // Vulkan: the formats and blends
    std::map<std::string, uint32_t> stateIds;
    unsigned stateless = 0;
    std::map<uint32_t, std::vector<std::pair<double, uint32_t>>> stateOf;  // by outputs
    auto statesOf = [&](uint32_t p) -> const std::vector<std::pair<double, uint32_t>>& {
        const uint32_t u = all[p].u2;
        auto put = stateOf.insert({u, {}});
        if (put.second) for (auto& s : vk::states(u & 255, u >> 8)) {
            auto id = stateIds.insert({s.second->text, (uint32_t)stateText.size()});
            if (id.second) stateText.push_back(s.second->text);
            put.first->second.push_back({s.first, id.first->second});
        }
        return put.first->second;
    };
    auto stateList = [&](uint32_t p, double sure) { auto& s = statesOf(p); size_t n = std::min<size_t>(1, s.size()); stateless += !n; while (n < s.size() && sure * s[n].first * vk::use(all[p]) >= VK_LEASTP) n++; return std::max<size_t>(1, n); };
    auto turnState = [&](uint32_t p, size_t n) { if (!vulkan) return (uint32_t)NOTHING; auto& s = statesOf(p); return n < s.size() ? s[n].second : (uint32_t)NOTHING; };
    auto turnSure = [&](uint32_t p, size_t n) { auto& s = statesOf(p); return n < s.size() ? s[n].first : 1; };
    for (uint32_t c = 0; c < classes[1].size(); c++) {
        std::vector<uint32_t> mine;
        for (uint32_t s : classes[1][c].members) if (all[s].wanted) mine.push_back(s);
        if (mine.empty()) continue;
        unsigned r = 0;
        for (auto& o : best(votes[1][c], vulkan ? VK_LEASTP / vk::use(all[classes[1][c].one]) : .06, pixelForms)) {
            const double share_ = vulkan ? share(votes[1][c], -o.first) : 1;
            const Whole& w = o.second->first;
            std::vector<std::vector<std::pair<uint32_t, uint32_t>>*> lists;
            const std::vector<uint32_t>& close = vertexOf[all[mine[0]].sig];
            const std::vector<uint8_t> look = seenOf(all[mine[0]]);
            for (size_t i = 0; i < close.size() && i < MOST; i++) { auto x = wants.find(std::make_tuple(w.first, w.second, look, close[i])); if (x != wants.end()) lists.push_back(&x->second); }
            for (uint32_t p : mine) for (size_t turn = 0, turns = vulkan ? stateList(p, share_) : 1; turn < turns; turn++) {
                uint32_t v = classes[0][o.second->second.partner].one;
                while (!lists.empty() && lists.back()->empty()) lists.pop_back();
                if (!lists.empty()) {  // better one that is wanted with the same root signature
                    v = lists.back()->back().first;
                    alone[lists.back()->back().second].second.shader = NOTHING;
                    lists.back()->pop_back();
                    both++;
                }
                made.push_back({PlanItem{{v, NOTHING, NOTHING, p, NOTHING}, {w.first, turnState(p, turn), NOTHING}}, 2 * r, vulkan ? share_ * turnSure(p, turn) * vk::use(all[p]) : 1});
            }
            r++;
        }
        if (!r) without += (unsigned)mine.size();
    }
    if (study) {  // instead of the likely ones, those that were not tried, in the order of their number
        made.clear(); alone.clear();
        for (uint32_t c = 0; c < classes[1].size(); c++) {
            if (!all[classes[1][c].one].wanted) continue;
            std::set<std::pair<uint32_t, std::vector<uint8_t>>> tried;
            const auto had = best(votes[1][c], .06, 8), more = best(votes[1][c], 0, 1000);
            for (auto& o : had) tried.insert(o.second->first);
            std::set<std::vector<uint8_t>> constants;
            for (auto& o : more) {  // one vertex shader for each set of constants, the likeliest
                if (constants.size() == 3 || !constants.insert(o.second->first.second).second) continue;
                const uint32_t v = classes[0][o.second->second.partner].one;
                for (auto& f : others(all[v], all[classes[1][c].one])) {
                    if (constants.size() > 1 && f.first > 2) continue;
                    const uint32_t id = formId(f.second);
                    if (!tried.insert({id, all[v].cbs}).second) continue;
                    for (uint32_t p : classes[1][c].members) made.push_back({PlanItem{{v, NOTHING, NOTHING, p, NOTHING}, {id, NOTHING, NOTHING}}, f.first + 100 * (unsigned)(constants.size() - 1)});
                }
            }
        }
    }
    for (auto& x : alone) if (x.second.shader != NOTHING) {
        made.push_back({PlanItem{{x.second.shader, NOTHING, NOTHING, x.second.partner, NOTHING}, {x.first, turnState(x.second.partner, 0), NOTHING}}, 2 * x.second.rank + 1, x.second.sure});
        aloneV++;
    }
    unsigned withoutC = 0;
    for (uint32_t c : computes) {
        if (!all[c].wanted) continue;
        const Forms f = vulkan ? vk::likely(all[c]) : likely(all[c]);
        withoutC += f.empty();
        if (study) {
            std::set<std::string> tried;
            for (unsigned r = 0; r < f.size() && r < computeForms; r++) tried.insert(f[r].second);
            for (auto& o : others(all[c])) if (tried.insert(o.second).second) made.push_back({PlanItem{{c, NOTHING, NOTHING, NOTHING, NOTHING}, {formId(o.second), NOTHING, NOTHING}}, o.first});
            continue;
        }
        for (unsigned r = 0; r < f.size() && r < computeForms; r++) made.push_back({PlanItem{{c, NOTHING, NOTHING, NOTHING, NOTHING}, {formId(f[r].second), NOTHING, NOTHING}}, 2 * r});
    }
    if (vulkan) for (Made& x : made) x.rank = (unsigned)std::min(60., std::max(0., -4 * std::log2(std::max(1e-6, x.sure))));  // the likeliest ones first, so that it can be left halfway
    std::stable_sort(made.begin(), made.end(), [](const Made& a, const Made& b) { return a.rank < b.rank; });

    // Only the shaders in use.
    std::vector<uint32_t> to(all.size(), NOTHING);
    std::vector<PlanShader> used;
    std::vector<PlanItem> items;
    std::vector<uint32_t> origin;
    for (Made& x : made) {
        for (uint32_t& s : x.t.s) if (s != NOTHING) { if (to[s] == NOTHING) { to[s] = (uint32_t)used.size(); used.push_back(all[s].p); origin.push_back(s); } s = to[s]; }
        items.push_back(x.t);
    }
    size_t wantedOnes[3] = {}, ranks[8] = {};
    for (uint32_t i = 0; i < all.size(); i++) if (all[i].wanted) wantedOnes[all[i].p.stage == SP ? 0 : all[i].p.stage == SV ? 1 : 2]++;
    for (Made& x : made) ranks[std::min(x.rank, 7u)]++;
    if (File f{openFile(out / "plan.txt", "wb")}; f.f) {
        fprintf(f.f, "Path of Exile 2, %s: %zu bundles of shaders, %.1f GB unpacked; not read %u, with something odd %u\n", vulkan ? "Vulkan" : "DirectX 12", files.size(), bytes / 1073741824.0, (unsigned)unread, (unsigned)broken);
        fprintf(f.f, "Shaders: pixel %u, vertex %u, geometry %u, hull %u, domain %u, compute %u, other %u\nDifferent: %zu (pixel %zu, vertex %zu, compute %zu); repeated %llu\n",
                (unsigned)stages[0], (unsigned)stages[1], (unsigned)stages[2], (unsigned)stages[3], (unsigned)stages[4], (unsigned)stages[5], (unsigned)stages[6], all.size(), pixels.size(), vertexes.size(), computes.size(), (unsigned long long)repeated);
        fprintf(f.f, "Interfaces: vertex %zu, pixel %zu; classes: vertex %zu, pixel %zu; pairs looked at %zu; shared groups tried %zu\n\n", sigs[0].size(), sigs[1].size(), classes[0].size(), classes[1].size(), pairs, formText.size());
        if (part > 1) fprintf(f.f, "A TEST: only 1 of every %u shaders\n", part);
        fprintf(f.f, "Wanted: pixel %zu, vertex %zu, compute %zu; root signatures for each: %u, %u, %u\n", wantedOnes[0], wantedOnes[1], wantedOnes[2], pixelForms, vertexForms, computeForms);
        fprintf(f.f, "Without a partner: pixel %u, vertex %u; compute without any that fits %u\n\n", without, lonely, withoutC);
        fprintf(f.f, "Plan: %zu pipelines with %zu shaders; %u serve a pixel and a vertex shader, %u only a vertex shader\n  by turn (even: pixel and compute, odd: vertex):", items.size(), used.size(), both, aloneV);
        for (size_t n : ranks) fprintf(f.f, " %zu", n);
        fprintf(f.f, "\n");
        if (vulkan) fprintf(f.f, "Formats and blends: %zu; pixel shaders without one %u\n", stateText.size(), stateless);
    }
    // To compare with what the game keeps: each pipeline, with its form and the digest of its shaders.
    if (vulkan) { if (File f{openFile(out / "poe2_items.txt", "wb")}; f.f) for (size_t i = 0; i < items.size(); i++) {
        const uint32_t a = origin[items[i].s[0]], b = items[i].s[3] == NOTHING ? NOTHING : origin[items[i].s[3]];
        fprintf(f.f, "%u %u %d %016llx%c %016llx%c\n", made[i].rank, items[i].spare[0], (int)items[i].spare[1], (unsigned long long)all[a].digest, all[a].wanted ? '+' : '-', b == NOTHING ? 0ull : (unsigned long long)all[b].digest, b != NOTHING && all[b].wanted ? '+' : '-');
    } }
    else if (File f{openFile(out / "poe2_items.txt", "wb")}; f.f) for (size_t i = 0; i < items.size(); i++) fprintf(f.f, "%u %u %d %d\n", made[i].rank, items[i].spare[0], (int)origin[items[i].s[0]], items[i].s[3] == NOTHING ? -1 : (int)origin[items[i].s[3]]);
    if (items.empty()) { result.error = unread ? "The game's shaders could not be read" : "No shaders found"; return result; }
    File bin{openFile(out / "plan.bin", "wb")};
    if (!bin.f) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {PLAN_MAGIC, (uint32_t)files.size() + 1, (uint32_t)used.size(), 0, (uint32_t)items.size(), 0, RULES, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin.f) == 1;
    std::vector<fs::path> names = files;
    names.push_back(game / "Bundles2");  // says where the game is
    for (const fs::path& p : names) {
        auto s = p.u8string();
        uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin.f) == 1 && fwrite(s.data(), 1, n, bin.f) == n;
    }
    ok &= fwrite(used.data(), sizeof(PlanShader), used.size(), bin.f) == used.size();
    ok &= fwrite(items.data(), sizeof(PlanItem), items.size(), bin.f) == items.size();
    // The constants and the registers of each shader, for what is not in the shared groups.
    if (File f{openFile(out / "poe2_layouts.txt", "wb")}; f.f) for (const std::string& s : formText) ok &= fprintf(f.f, "%s\n", s.c_str()) > 0; else ok = false;
    if (vulkan) { if (File f{openFile(out / "poe2_states.txt", "wb")}; f.f) for (const std::string& s : stateText) ok &= fprintf(f.f, "%s\n", s.c_str()) > 0; else ok = false; }
    if (File f{openFile(out / "poe2_shaders.bin", "wb")}; f.f) for (uint32_t s : origin) {
        const Shader& x = all[s];
        const uint8_t n[2] = {(uint8_t)x.cbs.size(), (uint8_t)x.res.size()};
        ok &= fwrite(n, 1, 2, f.f) == 2;
        if (n[0]) ok &= fwrite(x.cbs.data(), 1, n[0], f.f) == n[0];
        if (n[1]) ok &= fwrite(x.res.data(), 4, n[1], f.f) == n[1];
    } else ok = false;
    if (!ok) { result.error = "Disk full: cannot save the plan"; return result; }
    result.shaders = (unsigned)used.size();
    result.fresh = (unsigned)items.size();
    return result;
}
}  // namespace poe2
