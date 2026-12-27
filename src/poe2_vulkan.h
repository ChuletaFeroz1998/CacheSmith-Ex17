// Path of Exile 2 in Vulkan. Its shaders come in Bundles2\ShadersVulkan, not encrypted, as those of DirectX 12 but with every name written:
//   u8 18, entry\0, u32[3] thread group, two lists of what goes in and out (u32[2], name\0, u32 location),
//   constants (u32 number, u32 set, name\0, u32 size, fields: name\0, u32 size, u32 offset), textures (u32 number, u32 set, name\0, u32 kind),
//   buffers (u32 number, u32 set, name\0, u8: 0 if written), written images (the same), u32 size, the SPIR-V, 5 bytes, u32
// What the driver keeps depends on the shader, on the whole pipeline layout and, for a pixel shader, on the formats and the blend.
// The layout: set 0, 16 samplers; 1, 42 resources of the engine; 2, those of the material, from number 42; 3, others after them; 5, the
// images of the screen effects (then set 1 is empty); 6 to 8, constants of the vertex or compute shader; 9 to 11, of the pixel shader.
// Everything but the unused places of the sets 2 and 3 is seen in the shader. For those, poe2_vulkan_forms.h and poe2_forms.h.
#pragma once
#include "poe2_vulkan_forms.h"

namespace poe2 {
namespace vk {
// MurmurHash2 of the name in UTF-16, as in the files of DirectX 12. `base`: without the "__3" at the end.
inline uint32_t hash(const char* s, size_t n, bool base) {
    if (base) { size_t e = n; while (e && s[e - 1] >= '0' && s[e - 1] <= '9') e--; if (e < n && e > 2 && s[e - 1] == '_' && s[e - 2] == '_') n = e - 2; }
    const uint32_t m = 0x5bd1e995;
    uint32_t h = (uint32_t)n * 2;
    size_t i = 0;
    for (; i + 1 < n; i += 2) { uint32_t k = (uint8_t)s[i] | (uint32_t)(uint8_t)s[i + 1] << 16; k *= m; k ^= k >> 24; k *= m; h *= m; h ^= k; }
    if (i < n) { h ^= (uint8_t)s[i]; h *= m; }
    h ^= h >> 13; h *= m; h ^= h >> 15;
    return h;
}
// In `own`: number | set << 8 | kind << 12, and the hash of the name. Kinds as in Vulkan: 2 image, 3 written image, 4 and 5 texel buffers, 7 buffer.
inline uint32_t number(uint32_t v) { return v & 255; }
inline uint32_t setOf(uint32_t v) { return v >> 8 & 15; }
inline uint32_t kindOf(uint32_t v) { return v >> 12; }
inline uint32_t blendTexture() { static const uint32_t h = hash("user_blend_texture", 18, true); return h; }
inline int third(uint32_t name) { return name == blendTexture() ? 0 : inThird(name); }

struct Prefix { std::string text; uint32_t first = 42; std::string kinds; double times = 0; };
struct State { unsigned outputs, discards; std::string text; double times; };
struct Seen {
    std::vector<Prefix> prefix;
    std::map<std::pair<uint32_t, uint32_t>, std::map<int, double>> names;  // number, name -> prefix -> how often
    std::vector<std::tuple<std::string, std::string, double>> compute;
    std::vector<State> states;
    double all = 0;
    Seen() {
        std::map<std::string, int> ids;
        for (const char* line : SEEN_VULKAN) {
            std::vector<std::string> w;
            for (const char* p = line; *p;) { const char* e = strchr(p, ' '); if (!e) e = p + strlen(p); w.emplace_back(p, e); p = *e ? e + 1 : e; }
            if (w[0] == "P") { Prefix x; x.text = w[1]; x.first = atoi(w[1].c_str()); x.kinds = w[1].substr(w[1].find(':') + 1); x.times = atof(w[2].c_str()); all += x.times; ids[w[1]] = (int)prefix.size(); prefix.push_back(x); }
            else if (w[0] == "W") names[{(uint32_t)atoi(w[2].c_str()), (uint32_t)strtoul(w[3].c_str(), nullptr, 16)}][ids[w[1]]] = atof(w[4].c_str());
            else if (w[0] == "C") compute.push_back(std::make_tuple(w[1], w[2], atof(w[3].c_str())));
            else if (w[0] == "S") states.push_back({(unsigned)atoi(w[1].c_str()), (unsigned)atoi(w[2].c_str()), w[3] + " " + w[4] + " " + w[5], atof(w[6].c_str())});
        }
        for (auto& x : names) { double n = 0; for (auto& y : x.second) n += y.second; for (auto& y : x.second) y.second /= n; }
    }
};
inline const Seen& seen() { static const Seen s; return s; }
inline bool same(char c, uint32_t kind) { return c == 's' ? kind == 7 : c == 't' ? kind == 2 : c == 'b' ? kind == 4 : c == 'w' ? kind == 5 : c == 'i' ? kind == 3 : false; }

struct Used { uint32_t kind, name; };
struct Names { std::map<uint32_t, Used> two, three, five; bool ok = true; };
inline void gather(Names& n, const Shader& s) {
    for (auto& x : s.own) {
        auto& m = setOf(x.first) == 2 ? n.two : setOf(x.first) == 3 ? n.three : n.five;
        auto put = m.insert({number(x.first), {kindOf(x.first), x.second}});
        n.ok &= put.first->second.name == x.second && put.first->second.kind == kindOf(x.first);
    }
}
inline char letter(uint32_t kind) { return kind == 7 ? 's' : kind == 2 ? 't' : kind == 4 ? 'b' : kind == 5 ? 'w' : 'i'; }
inline std::string screen(const Names& n) {
    if (n.five.empty()) return "-";
    std::string s;
    for (uint32_t i = 0; i <= n.five.rbegin()->first; i++) { auto x = n.five.find(i); s += x == n.five.end() ? 't' : letter(x->second.kind); }
    return "0:" + s;
}
inline char at(const Prefix& p, uint32_t b) { return b < p.first ? '.' : b < p.first + p.kinds.size() ? p.kinds[b - p.first] : 't'; }
inline std::string second(const Prefix& p, int last) {
    if (last < (int)p.first) return "-";
    std::string s = std::to_string(p.first) + ":";
    for (int b = p.first; b <= last; b++) s += at(p, b);
    return s;
}
// A vertex and a pixel shader of the same material: "set 2, set 3, set 5".
inline Forms likely(const Shader& v, const Shader& p, const Material* m) {
    Names n;
    gather(n, v); gather(n, p);
    if (!n.ok) return {};
    if (!n.five.empty() || (v.cbs.empty() && p.cbs.empty())) return {{1, "- - " + screen(n)}};
    const Known& k = known();
    const Seen& w = seen();
    const int top = n.two.empty() ? 41 : (int)n.two.rbegin()->first;
    if (!v.pass && !p.pass && n.two.empty() && n.three.empty()) return {{1, "- - -"}};
    std::map<std::string, double> out;
    std::vector<std::pair<double, const Prefix*>> fit;
    double all = 0;
    for (size_t i = 0; i < w.prefix.size(); i++) {
        const Prefix& q = w.prefix[i];
        double x = (n.two.empty() ? 1 : 1e-3) * q.times / w.all;
        bool ok = true;
        for (auto& u : n.two) {
            if (!same(at(q, u.first), u.second.kind)) { ok = false; break; }
            auto g = w.names.find({u.first, u.second.name});
            if (g != w.names.end()) { auto o = g->second.find((int)i); if (o != g->second.end()) x += o->second; }
        }
        if (ok) { fit.push_back({x, &q}); all += x; }
    }
    int start = -1, end = 0;
    for (auto& u : n.three) { if (third(u.second.name) >= 0) start = (int)u.first - third(u.second.name); end = std::max(end, (int)u.first); }
    if (start < 0 && !n.three.empty()) start = (int)n.three.begin()->first;
    for (auto& f : fit) {
        const Prefix& q = *f.second;
        const double x = f.first / all;
        const int least = q.kinds.empty() ? 41 : (int)(q.first + q.kinds.size()) - 1;
        if (start >= 0) {
            if (start - 1 < least) continue;
            const std::string s = second(q, start - 1) + " " + std::to_string(start) + ":";
            if (n.three.begin()->second.name == blendTexture()) out[s + "t -"] += x;
            else if (end < start + 3) { out[s + "ttt -"] += .95 * x; out[s + "tttsbs -"] += .05 * x; }
            else out[s + "tttsbs -"] += x;
            continue;
        }
        // The same cases as in DirectX 12, where they were counted: by the register, which skips the empty places.
        bool gap = false, trail = false;
        for (auto& u : n.two) { gap |= hasGap(u.second.name); trail |= u.second.name == 0x33c46edb || u.second.name == 0x2cff0cc6; }
        int count = 0, more = !m || m->last < 42 ? -1 : 0;
        for (int b = 42; b <= top; b++) count += at(q, b) != '.';
        if (m && m->last >= 42) for (int b = top + 1; b <= m->last && more < 3; b++) more += at(q, b) != '.';
        const std::string tail = std::to_string(more) + "," + std::to_string(m && m->third >= 0 ? 2 : 0), first = std::to_string(!gap ? 0 : trail ? 1 : 2) + ",";
        std::map<std::pair<int, int>, double> now;
        for (const std::string& key : {std::string("4 -"), "3 " + tail, "2 " + first + tail, "1 " + first + std::to_string(std::min(count, 3)) + "," + tail, "0 " + first + std::to_string(std::min(count, 7)) + "," + tail}) {
            auto c = k.cases.find(key);
            if (c == k.cases.end()) continue;
            double t = 0;
            for (auto& y : c->second) t += y.second / 10.0;
            for (auto& y : now) y.second *= 6 / (t + 6);
            for (auto& y : c->second) now[y.first] += y.second / 10.0 / (t + 6);
        }
        if (m && m->last > top && m->last >= least) out[second(q, m->last) + " - -"] += x * VK_WHOLE;  // as many as another shader of the material uses
        for (auto& y : now) {
            int last = top, e = y.first.first;
            for (; e > 0; e--) do last++; while (at(q, last) == '.');
            for (; e < 0; e++) do last--; while (last >= 42 && at(q, last) == '.');
            if (last < least || last < 41) continue;
            const int size = y.first.second;
            const std::string s = second(q, last) + " ";
            if (!size) out[s + "- -"] += x * y.second;
            else if (size == 1 || size == 3 || size == 6) out[s + std::to_string(last + 1) + (size == 1 ? ":t -" : size == 3 ? ":ttt -" : ":tttsbs -")] += x * y.second;
        }
    }
    double sum = 0;
    for (auto& x : out) sum += x.second;
    for (auto& x : out) x.second /= sum;
    return sorted(out, .002);
}
inline Forms likely(const Shader& c) {
    Names n;
    gather(n, c);
    if (!n.five.empty() || c.cbs.empty()) return {{1, "- - " + screen(n)}};
    std::map<std::string, double> out;
    auto often = known().compute.find(c.object);
    double all = 0;
    for (auto& f : seen().compute) {
        const std::string& a = std::get<0>(f); const std::string& b = std::get<1>(f);
        std::string s = a + " -";
        uint32_t first = atoi(a.c_str()), start = 0;
        const std::string kinds = a == "-" ? "" : a.substr(a.find(':') + 1);
        if (b != "-") { start = first + (uint32_t)kinds.size() + (kinds.back() == 's'); s = a + " " + std::to_string(start) + ":" + b; }
        bool ok = true;
        for (auto& u : n.two) ok &= u.first >= first && u.first < first + kinds.size() && same(kinds[u.first - first], u.second.kind);
        for (auto& u : n.three) ok &= start && u.first >= start && u.first < start + b.size() && same(b[u.first - start], u.second.kind);
        if (!ok || (a == "-") != (n.two.empty() && n.three.empty() && !c.pass)) continue;
        double x = std::get<2>(f);
        if (often != known().compute.end()) { double t = .5; for (auto& y : often->second) if ((y.first.second != 0) == (b != "-")) t += y.second; x *= t; }
        out[s + " -"] += x;
        all += x;
    }
    if (out.empty()) {  // not one of those seen: just what it uses
        auto list = [&](const std::map<uint32_t, Used>& m) { if (m.empty()) return std::string("-"); std::string s = std::to_string(m.begin()->first) + ":"; for (uint32_t b = m.begin()->first; b <= m.rbegin()->first; b++) { auto x = m.find(b); s += x == m.end() ? '.' : letter(x->second.kind); } return s; };
        return {{1, list(n.two) + " " + list(n.three) + " -"}};
    }
    for (auto& x : out) x.second /= all;
    return sorted(out, .01);
}
// Formats, blend and depth that a pixel shader may have, with how likely each one is, the usual ones first. For the driver only the formats,
// the blend and whether it writes depth count (measured with 617.42): of each of those, its usual comparison and stencil.
typedef std::vector<std::pair<double, const State*>> States;
inline States states(unsigned outputs, unsigned discards) {
    std::map<std::string, std::pair<double, const State*>> times;
    double all = 0;
    for (int loose = 0; loose < 2 && times.empty(); loose++) for (auto& s : seen().states) if (s.outputs == outputs && (loose || s.discards == discards)) {
        const size_t z = s.text.rfind(' '), w = s.text.find('.', z);
        auto& x = times[s.text.substr(0, z) + s.text.substr(w, 2)];
        x.first += s.times; all += s.times;
        if (!x.second || s.times > x.second->times) x.second = &s;
    }
    States o;
    for (auto& x : times) o.push_back({x.second.first / all, x.second.second});
    std::sort(o.begin(), o.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second->text < b.second->text; });
    return o;
}

// How often the game uses a shader of each kind, against the average, in a recording: to spend less on those it hardly uses.
inline double use(const Shader& s) {
    if (s.p.stage == SP) switch (s.u2) { case 263: return .3; case 7: return 1.3; case 256: return 1.2; case 1: case 257: return 1.4; case 3: return 2; case 0: return 3; default: return 1; }
    const size_t n = s.own.size();
    return n == 1 ? .4 : n == 0 ? .8 : n == 2 || n == 3 ? 1.4 : 1;
}

// ---- one shader of a bundle
struct Reader {
    const uint8_t* b; size_t size, at; bool ok = true;
    uint32_t u() { if (at + 4 > size) { ok = false; return 0; } const uint32_t v = dxbc::u32(b + at); at += 4; return v; }
    const char* z(size_t& n) { const void* e = at < size ? memchr(b + at, 0, size - at) : nullptr; if (!e) { ok = false; n = 0; return ""; } const char* s = (const char*)b + at; n = (const uint8_t*)e - (b + at); at += n + 1; return s; }
};
// Fills `s` and moves on to the next one. False: it is not what was expected.
inline bool parse(Reader& r, Shader& s, std::string& key, std::vector<Link>& link, std::string& id) {
    size_t n;
    if (r.at + 20 > r.size || r.b[r.at] != 18) return false;
    r.at++; r.z(n); r.at += 12;
    std::vector<Link> io[2];
    for (int w = 0; w < 2; w++) for (uint32_t k = r.u(); k-- && r.ok;) { r.at += 8; const char* t = r.z(n); Link l = {std::string(t, n), 0, 0, 0, 0}; l.reg = r.u(); io[w].push_back(l); }
    for (uint32_t k = r.u(); k-- && r.ok;) {
        r.u(); const uint32_t set = r.u(); const char* t = r.z(n); const uint32_t name = hash(t, n, false), size = r.u();
        s.cbs.push_back((uint8_t)set);
        if (name == C_PASS) s.pass = true;
        if (name == C_OBJECT) s.object = size;
        if (name == C_PIPELINE) s.pipeline = size;
        for (uint32_t f = r.u(); f-- && r.ok;) {
            t = r.z(n); const uint32_t field = hash(t, n, false), a = r.u(), b = r.u();
            if (std::binary_search(std::begin(COMMON), std::end(COMMON), field) || name == C_PASS || name == C_OBJECT) continue;
            uint64_t h = 14695981039346656037ull;
            for (uint32_t x : {field, a, b}) for (int i = 0; i < 4; i++) h = (h ^ (x >> 8 * i & 255)) * 1099511628211ull;
            s.fields += h;
        }
    }
    auto have = [&](uint32_t num, uint32_t set, uint32_t name, uint32_t kind) { s.res.push_back(kind << 12 | set << 8 | (num & 255)); if (set == 2 || set == 3 || set == 5) s.own.push_back({kind << 12 | set << 8 | (num & 255), name}); };
    for (uint32_t k = r.u(); k-- && r.ok;) { const uint32_t num = r.u(), set = r.u(); const char* t = r.z(n); const uint32_t name = hash(t, n, true), kind = r.u(); have(num, set, name, kind == 5 ? 4 : 2); }
    for (int w = 0; w < 2; w++) for (uint32_t k = r.u(); k-- && r.ok;) { const uint32_t num = r.u(), set = r.u(); const char* t = r.z(n); const uint32_t name = hash(t, n, true); const uint8_t kind = r.at < r.size ? r.b[r.at++] : 0; have(num, set, name, !w ? 7 : kind == 5 ? 5 : 3); }
    const uint32_t size = r.u();
    if (!r.ok || size < 20 || size & 3 || r.at + size + 9 > r.size || dxbc::u32(r.b + r.at) != 0x07230203) return false;
    std::sort(s.cbs.begin(), s.cbs.end());
    s.p.at = r.at; s.p.size = s.p.plain = size;
    const uint8_t* c = r.b + r.at;
    uint64_t a = 0x9E3779B97F4A7C15ull, b = size;
    uint32_t model = ~0u; bool discards = false;
    for (size_t i = 0; i + 8 <= size; i += 8) { uint64_t v; memcpy(&v, c + i, 8); a = (a ^ v) * 0xff51afd7ed558ccdull; a ^= a >> 32; b = (b + v) * 0xc4ceb9fe1a85ec53ull; b ^= b >> 29; }
    { const uint32_t v = dxbc::u32(c + size - 4); a = (a ^ v) * 0xff51afd7ed558ccdull; }
    for (size_t i = 20; i + 4 <= size;) {
        const uint32_t w = dxbc::u32(c + i), op = w & 0xffff, len = (w >> 16) * 4;
        if (!len || i + len > size) return false;
        if (op == 15 && model == ~0u) model = dxbc::u32(c + i + 4);
        discards |= op == 252 || op == 4416 || op == 5380;
        i += len;
    }
    s.p.stage = model == 0 ? SV : model == 4 ? SP : model == 5 ? SC : 255;
    s.digest = a;
    id.assign((const char*)&a, 8); id.append((const char*)&b, 8);
    if (model == 4) { for (auto& l : io[1]) if (l.reg < 8) s.u2 |= 1u << l.reg; s.u2 |= discards ? 256 : 0; }  // outputs, and whether it discards
    link = io[model == 0 ? 1 : 0];
    if (model != 5) for (auto& l : link) key += l.name + "," + std::to_string(l.reg) + ";";
    r.at += size + 9;
    return true;
}
}  // namespace vk
}  // namespace poe2
