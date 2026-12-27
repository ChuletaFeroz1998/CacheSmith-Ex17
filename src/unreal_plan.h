// Unreal Engine 4.26, 4.27, 5.1 and 5.6: reads the shaders a game ships and its own pipeline list, and works out
// what to compile ahead. Only reads the game's files. worker12.h does the compiling.
//
// NVIDIA keeps every stage of a DirectX 12 pipeline on its own, keyed by the shader and the root
// signature. Unreal's root signature depends only on which stages are present and how many constant
// buffers each one uses, so the plan needs one pipeline per (shader, root signature), not per pair.
#pragma once
#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include "dxbc.h"
#include "oodle.h"
#include "unity_blob.h"
#include "unreal_columns.h"
#include "unreal_pak.h"
#include "unreal_downloads.h"
#include "unreal_toc.h"

namespace unreal {
namespace fs = std::filesystem;
typedef std::string Hash;  // 20 bytes; 8 from 5.8 on

inline std::string lower(std::string s) { for (char& c : s) c = (char)tolower((unsigned char)c); return s; }
inline bool ends(const std::string& s, const std::string& e) { return s.size() >= e.size() && !s.compare(s.size() - e.size(), e.size(), e); }
inline double pct(size_t a, size_t b) { return b ? 100.0 * a / b : 0; }

enum { SV = 0, SH = 1, SD = 2, SP = 3, SG = 4, SC = 5 };  // Unreal's shader stage numbers; in 5.x, 1 = mesh and 2 = amplification
static const uint32_t NOTHING = 0xffffffffu;

// Called with (done, total); throws to stop.
typedef std::function<void(unsigned, unsigned)> Progress;

// ---- plan.bin: Header, then pak paths (u32 bytes + UTF-8), Shader[], Item[]
// `rules`: how Unreal builds the root signatures, by version: 0 = 4.26 and 4.27, 1 = 5.1 to 5.3, 2 = 5.5 to 5.7,
// 3 = 5.0, 4 = 5.4, 5 = 5.8 and 5.9.
inline int rulesFor(int major, int minor) {  // -1 if that version is not supported
    if (major == 6 && minor == 0) return 5;  // Fortnite; taken as 5.9, not proven yet
    static const int five[] = {3, 1, 1, 1, 4, 2, 2, 2, 5, 5};
    return major == 4 && (minor == 26 || minor == 27) ? 0 : major == 5 && minor >= 0 && minor < 10 ? five[minor] : -1;
}
inline const char* rulesName(unsigned r) { static const char* n[] = {"4.26-4.27", "5.1-5.3", "5.5-5.7", "5.0", "5.4", "5.8-5.9"}; return r < 6 ? n[r] : "?"; }
inline bool manySamplers(unsigned r) { return r == 2 || r == 4 || r == 5; }  // tables of 32 instead of 16
inline bool everyTable(unsigned r) { return r == 3; }                         // also the ones a stage does not need, as in 4.x
inline bool vertexUavs(unsigned r) { return r == 2 || r == 5; }
inline bool meshUavs(unsigned r) { return r == 5; }
inline bool raysKnown(unsigned r) { return r == 0 || r == 1 || r == 3 || r == 4; }  // ray tracing pipelines: 4.26 to 5.4 (see unreal_rays.h)
inline bool nvidiaTable(unsigned r) { return r == 5; }                        // a table for NVIDIA's extensions, in space 1001
struct PlanHeader { uint32_t magic, paks, shaders, known, items, keyed, rules; uint8_t key[32]; };  // the `known` items come first; keyed: 1 = with a key, 2 = the 4.26 of Kuro
static const uint32_t PLAN_MAGIC = 0x39505753;
struct PlanShader { uint64_t at; uint32_t size, plain, skip, length; uint16_t pak; uint8_t stage, cbs, samplers, srvs, uavs;
                    uint8_t nv, lock, flags; uint64_t spaces; };  // nv: UAV slot + 1 of NVIDIA's shader extensions, 0 without them.
                                          // lock: 0, or 16 + where the encrypted blocks start (modulo 16)
                                          // flags: see Body. skip, length: its piece of a group of shaders;
                                          // length 0 = not in a group
                                          // spaces: the register spaces of its lists of textures without end, in the order it has them: 5 bits each, the first in the lowest
// Shader numbers: compute alone in s[0] (its stage says so), or V H D P G. `spare` holds other vertex shaders
// that give the same root signature, to try if the runtime rejects the pair.
struct PlanItem { uint32_t s[5]; uint32_t spare[3] = {NOTHING, NOTHING, NOTHING}; };
// The first stage: vertex, or mesh in pipelines without one.
inline int front(const PlanItem& t) { return t.s[SV] != NOTHING ? SV : SH; }

// ---- one shader as Unreal stores it: resource table, DXBC container, optional data
struct Body {
    const uint8_t* code = nullptr; uint32_t size = 0, whole = 0;  // whole: with the optional data that follows
    bool counts = false, oddExtension = false, square = false;  // square: as in Final Fantasy VII Rebirth
    uint8_t flags = 0;  // 1 = diagnostic buffer, 2 and 4 = bindless resources and samplers, 8 = AMD's extensions,
                        // 16 = root constants, 32 = NVIDIA's extensions with a table of their own,
                        // 64 = Square Enix's root signature: as many samplers as the shader has, and `spaces`
    uint64_t spaces = 0;
    std::string note;  // of those with several spaces, what the list says and what the game keeps apart, to check the order
    uint8_t nv = 0;
    uint8_t samplers = 0, srvs = 0, cbs = 0, uavs = 0;
};
// What the shaders in pieces of Unreal 6 need, all in one chunk: the table and the dictionary they are compressed with.
struct Pieces {
    columns::Table table;
    Bytes dictionary;
    bool ready() const { return !dictionary.empty(); }
    void open(const Bytes& b) {  // "SMATCHNK", version, size of the table and of the dictionary; the table: size, compressed size, Oodle
        if (b.size() < 40 || memcmp(b.data(), "SMATCHNK", 8) || dxbc::u32(&b[8]) != 1) throw std::runtime_error("unknown format");
        uint64_t first, second, plain;
        memcpy(&first, &b[12], 8); memcpy(&second, &b[20], 8); memcpy(&plain, &b[28], 8);
        const uint32_t size = dxbc::u32(&b[36]);
        if (first > b.size() - 28 || second > b.size() - 28 - first || first < 12 || size > first - 12 || plain > 256u << 20) throw std::runtime_error("truncated");
        Bytes t((size_t)plain);
        if (!oodle::unpack(&b[40], size, t.data(), t.size())) throw std::runtime_error("could not be decompressed");
        table.open(t);
        dictionary.assign(b.begin() + 28 + (size_t)first, b.begin() + 28 + (size_t)(first + second));
    }
};

inline bool unpack(uint32_t size, uint32_t plain, Bytes& b) {
    if (size == plain) return true;
    Bytes out(plain);
    if (b.size() > 2 && (b[0] & 0x3F) == 0x0C && ((b[1] & 0x7F) == 6 || (b[1] & 0x7F) == 10 || (b[1] & 0x7F) == 2) &&
        oodle::unpack(b.data(), b.size(), out.data(), out.size())) { b.swap(out); return true; }
    if (!zlib::unpack(b.data(), b.size(), out.data(), out.size()) && !blob::lz4(b.data(), b.size(), out.data(), out.size())) return false;
    b.swap(out);
    return true;
}
inline Body body(const Bytes& b) {
    Body r;
    if (b.size() < 36) return r;
    uint32_t extra = dxbc::u32(&b[b.size() - 4]);
    if (extra < 4 || extra > b.size()) return r;
    size_t end = b.size() - extra;
    for (size_t i = 0; i + 32 <= end; i++)
        if (!memcmp(&b[i], "DXBC", 4) && dxbc::u32(&b[i + 20]) == 1 && dxbc::u32(&b[i + 24]) <= end - i) {
            r.code = &b[i];
            r.size = (uint32_t)(end - i);
            r.whole = (uint32_t)(b.size() - i);
            break;
        }
    for (size_t at = end; at + 5 <= b.size() - 4;) {
        uint8_t key = b[at];
        uint32_t n = dxbc::u32(&b[at + 1]);
        at += 5;
        if (n > b.size() - 4 - at) break;
        if (key == 'p' && (n == 8 || n == 5 || n == 40)) { r.counts = true; r.square = n == 40; if (r.square) r.flags |= 64;  // 40: the 4.26 of Square Enix, the same first five and the rest zeros
            if (n == 5) r.flags |= (b[at] & 6) | (b[at] & 8 ? 16 : 0) | (b[at] & 64 ? 1 : 0); r.samplers = b[at + 1]; r.srvs = b[at + 2]; r.cbs = b[at + 3]; r.uavs = b[at + 4]; }
        if (key == 'x' && (n == 1 || n == 2) && b[at] & 16) r.flags |= 1;
        if (key == 'v' && n > 4) {  // count, then: vendor, buffer, slot, size, bound, type
            uint32_t count = dxbc::u32(&b[at]), width = count ? (n - 4) / count : 0;
            for (uint32_t i = 0; i < count && i < 16; i++) {
                const uint8_t* e = &b[at + 4 + (size_t)i * width];
                if ((width != 15 && width != 12) || (n - 4) % count) { r.oddExtension = true; break; }
                uint32_t maker = dxbc::u32(e), slot = e[6] | e[7] << 8;
                if (maker == 0x1002) { r.flags |= 8; continue; }  // AMD's need nothing special in 4.x
                if (maker == 0x10DE && e[width - 1] == 4 && slot < 64) r.nv = (uint8_t)(slot + 1);
                else r.oddExtension = true;
            }
        }
        at += n;
    }
    if (uint32_t len = 0, head = 0, count = 0; r.code && r.square) {
        const uint8_t* v = dxbc::chunk(r.code, r.size, "PSV0", &len);
        if (v && len >= 8 && (head = dxbc::u32(v)) <= len - 8 && (count = dxbc::u32(v + 4 + head)) && len - 8 - head >= 4) {
            const uint32_t each = dxbc::u32(v + 8 + head);
            for (uint32_t i = 0; each >= 16 && i < count && 12ull + head + (uint64_t)each * (i + 1) <= len; i++) {
                const uint8_t* e = v + 12 + head + (size_t)each * i;  // type, space, first, last
                const uint32_t space = dxbc::u32(e + 4);
                if (dxbc::u32(e) < 3 || dxbc::u32(e) > 5 || !space || space > 31) continue;
                // In the order of the shader's own list, not from low to high: with another order the root signature is another
                // one, and so is the key (15 pipelines of a recording, 45 to 230 ms each, all of them with such a list).
                int k = 0;
                while (k < 12 && (r.spaces >> 5 * k & 31) && (r.spaces >> 5 * k & 31) != space) k++;
                if (k < 12) r.spaces |= (uint64_t)space << 5 * k;
                char c[48];
                snprintf(c, sizeof c, " %u:%u:%u:%u", dxbc::u32(e), space, dxbc::u32(e + 8), dxbc::u32(e + 12));
                r.note += c;
            }
            if (r.spaces >> 5) {
                char c[8];
                std::string all;
                for (int i = 4; i < 20; i++) { snprintf(c, sizeof c, "%02x", r.code[i]); all += c; }
                all += r.note + " |";
                for (size_t at = end; at + 5 <= b.size() - 4;) {
                    const uint32_t n = dxbc::u32(&b[at + 1]);
                    if (n > b.size() - 9 - at) break;
                    if (b[at] == 'p' || b[at] == 'x' || b[at] == '6') { all += ' '; all += (char)b[at]; all += ':'; for (uint32_t i = 0; i < n && i < 64; i++) { snprintf(c, sizeof c, "%02x", b[at + 5 + i]); all += c; } }
                    at += 5 + (size_t)n;
                }
                r.note = all;
            } else r.note.clear();
        }
    }
    // Some use NVIDIA's extensions without saying so in that data (Gears of War: E-Day, those that trace rays): what
    // gives them away is a UAV in space 1001 in the shader's own list of resources.
    uint32_t len = 0, head = 0, count = 0, each = 0;
    const uint8_t* v = r.code && !r.nv ? dxbc::chunk(r.code, r.size, "PSV0", &len) : nullptr;
    if (v && len >= 8 && (head = dxbc::u32(v)) <= len - 8 && (count = dxbc::u32(v + 4 + head)) && len - 8 - head >= 4) {
        each = dxbc::u32(v + 8 + head);
        for (uint32_t i = 0; each >= 16 && i < count && 12ull + head + (uint64_t)each * (i + 1) <= len; i++) {
            const uint8_t* e = v + 12 + head + (size_t)each * i;
            if (dxbc::u32(e) >= 6 && dxbc::u32(e + 4) == 1001 && dxbc::u32(e + 8) < 64) { r.nv = (uint8_t)(dxbc::u32(e + 8) + 1); r.flags |= 32; }
        }
    }
    return r;
}

// What of a shader decides its part of the root signature, besides the number of constant buffers.
inline unsigned tablesOf(const PlanShader& p, unsigned rules) {
    bool uavs = p.stage == SP || p.stage == SC || (vertexUavs(rules) && p.stage == SV) || (meshUavs(rules) && (p.stage == SH || p.stage == SD)), all = everyTable(rules);
    return (p.srvs || all ? 1 : 0) | (p.samplers || all ? 2 : 0) | (uavs && (p.uavs || all) ? 4 : 0);
}
inline unsigned flagsOf(const PlanShader& p, unsigned rules) { return p.flags | (p.nv && nvidiaTable(rules) ? 32 : 0); }

// ---- signatures: which stage can feed which
typedef std::set<std::tuple<std::string, uint32_t, uint32_t>> Sig;  // name, index, register
inline Sig signature(const uint8_t* b, size_t size, const char* part, bool input) {
    Sig out;
    uint32_t len = 0, stride = 32, lead = 4;
    char v1[5] = {part[0], part[1], part[2], '1', 0};
    const uint8_t* c = dxbc::chunk(b, size, v1, &len);
    if (!c) { c = dxbc::chunk(b, size, part, &len); stride = 24; lead = 0; }
    if (!c && part[0] == 'O') { c = dxbc::chunk(b, size, "OSG5", &len); stride = 28; lead = 4; }  // geometry shaders of model 5
    if (!c || len < 8) return out;
    uint32_t n = dxbc::u32(c), dxil = 0;
    if (n > 64 || 8ull + (uint64_t)n * stride > len) return out;
    // DirectX 12 turns down a pixel shader that reads the layer (4) or the viewport (5) if nothing writes it. Seen with
    // shader model 6; the older ones stay as they were.
    const uint32_t unfed = dxbc::chunk(b, size, "DXIL", &dxil) ? 6 : 4;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = c + 8 + i * stride + lead;
        uint32_t at = dxbc::u32(e), sys = dxbc::u32(e + 8), reg = dxbc::u32(e + 16);
        if (at >= len || reg == 0xffffffffu) continue;
        if (input && sys >= unfed) continue;  // the hardware can supply these
        out.emplace(lower(std::string((const char*)c + at, strnlen((const char*)c + at, len - at))), dxbc::u32(e + 4), reg);
    }
    return out;
}

// To read: what a shader takes ("ISG") or gives ("OSG", "PSG"), as name:register:mask:used:type:system.
inline std::string signatureText(const uint8_t* b, size_t size, const char* part) {
    uint32_t len = 0, stride = 32, lead = 4;
    char v1[5] = {part[0], part[1], part[2], '1', 0};
    const uint8_t* c = dxbc::chunk(b, size, v1, &len);
    if (!c) { char v0[5] = {part[0], part[1], part[2], 'N', 0}; c = dxbc::chunk(b, size, v0, &len); stride = 24; lead = 0; }
    std::string out;
    if (!c || len < 8) return out;
    const uint32_t n = dxbc::u32(c);
    if (n > 64 || 8ull + (uint64_t)n * stride > len) return out;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = c + 8 + i * stride + lead;
        const uint32_t at = dxbc::u32(e);
        char t[64];
        snprintf(t, sizeof t, "%u:r%d:%x:%x:t%u:s%u ", dxbc::u32(e + 4), (int)dxbc::u32(e + 16), e[20], e[21], dxbc::u32(e + 12), dxbc::u32(e + 8));
        if (at < len) out += std::string((const char*)c + at, strnlen((const char*)c + at, len - at)) + t;
    }
    return out;
}

inline FILE* openFile(const fs::path& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(p.c_str(), std::wstring(mode, mode + strlen(mode)).c_str());
#else
    return fopen(p.c_str(), mode);
#endif
}
struct Shader { Hash hash; PlanShader p; int in = -1, out = -1, patch = -1, inMore = -1, outMore = -1; bool position = false, usable = false, rays = false; };

// What a DXIL shader is, in Unreal's numbers: the shader itself says so. 100 = a library (ray tracing), -1 = not known.
inline int kindOf(const Body& d) {
    uint32_t len = 0;
    const uint8_t* c = dxbc::chunk(d.code, d.size, "DXIL", &len);
    if (!c || len < 4) return -1;
    static const int kinds[6] = {SP, SV, SG, SH, SD, SC};
    const uint32_t k = dxbc::u32(c) >> 16;
    return k < 6 ? kinds[k] : k == 6 ? 100 : k == 13 ? SH : k == 14 ? SD : -1;  // 13 and 14: mesh and amplification, numbered as in 5.x
}

// A shader library inside a .pak. If the .pak compresses it as a whole, it is first unpacked to a file in `folder`.
struct Library {
    Pak& p; const Entry& e;
    fs::path file;  // the unpacked copy, or empty
    std::ifstream f;
    uint64_t size;
    Library(Pak& pak, const Entry& entry, const fs::path& folder, const std::string& name, const Progress& progress) : p(pak), e(entry), size(entry.method ? entry.plain : entry.size) {
        if (!e.method) {
            if (!e.encrypted || (e.sealed >= e.size && !p.aside && !p.counted)) return;
            file = folder / name;  // encrypted only in part: the rest of the program reads it better in one piece
            std::ofstream out(file, std::ios::binary);
            for (uint64_t at = 0; at < size; at += 4u << 20) {
                progress((unsigned)(at >> 20), (unsigned)(size >> 20));
                Bytes b = p.part(e, at, std::min<uint64_t>(4u << 20, size - at));
                if (!out.write((const char*)b.data(), (std::streamsize)b.size())) throw std::runtime_error("disk full: cannot unpack the library");
            }
            out.close();
            f.open(file, std::ios::binary);
            if (!f) throw std::runtime_error("cannot open the unpacked library");
            return;
        }
        const std::string how = e.method > p.methods.size() ? "" : lower(p.methods[e.method - 1]);
        if (how != "oodle" && how != "zlib") throw std::runtime_error("compressed in a way that is not supported");
        file = folder / name;
        std::ofstream out(file, std::ios::binary);
        uint64_t at = 0, done = 0;
        for (size_t i = 0; i < e.blocks.size(); i++) {
            if (i % 200 == 0) progress((unsigned)i, (unsigned)e.blocks.size());
            uint32_t n = e.blocks[i];
            uint64_t plain = std::min<uint64_t>(e.blockSize ? e.blockSize : size, size - done);
            if (n > 64u << 20 || plain > 64u << 20) throw std::runtime_error("bad block");
            Bytes b = p.readEntry(e, at, n), o((size_t)plain);
            at += e.encrypted ? (n + 15) & ~15u : n;
            if (n == plain) o = b;
            else if (!(how == "zlib" ? zlib::unpack(b.data(), n, o.data(), o.size()) : oodle::unpack(b.data(), b.size(), o.data(), o.size()))) throw std::runtime_error("a block could not be decompressed");
            if (!out.write((const char*)o.data(), (std::streamsize)o.size())) throw std::runtime_error("disk full: cannot unpack the library");
            done += plain;
        }
        out.close();
        if (done != size) throw std::runtime_error("truncated library");
        f.open(file, std::ios::binary);
        if (!f) throw std::runtime_error("cannot open the unpacked library");
    }
    // One already written by this app; `entry` has a method, so that everything is read from the file.
    Library(Pak& pak, const Entry& entry, const fs::path& ready) : p(pak), e(entry), file(ready), f(ready, std::ios::binary), size(entry.plain) {
        if (!f) throw std::runtime_error("cannot open the unpacked library");
    }
    uint64_t base() const { return file.empty() ? e.data() : 0; }
    uint8_t lock() const { return (uint8_t)(file.empty() && e.encrypted ? 16 + e.data() % 16 : 0); }
    Bytes get(uint64_t at, uint64_t n) {
        if (file.empty()) return p.part(e, at, n);
        if (at > size || n > size - at) throw std::runtime_error("truncated file");
        Bytes b((size_t)n);
        f.seekg((std::streamoff)at);
        if (n && !f.read((char*)b.data(), (std::streamsize)n)) throw std::runtime_error("read error");
        return b;
    }
};

}  // namespace unreal
#include "unreal_inline.h"
namespace unreal {
struct Analysis {
    unsigned rules = 0;
    bool remember = false;                         // keep the signatures, for unreal_everywhere.h
    std::set<std::array<uint8_t, 16>> signatures;
    std::vector<Shader> all;  // one per distinct shader
    std::unordered_map<Hash, uint32_t> id;
    std::vector<std::vector<uint32_t>> groups;  // shaders of every material, or a whole global library
    std::set<size_t> globals;  // the groups that are a global library
    std::vector<Sig> sigs;
    std::map<Sig, int> sigIds;
    std::unordered_map<uint64_t, bool> memo, exactMemo;
    std::vector<std::map<std::tuple<std::string, uint32_t, uint32_t>, std::pair<uint32_t, uint32_t>>> details;  // type and mask
    std::map<std::pair<int, std::vector<uint32_t>>, int> detailIds;
    unsigned renumbered = 0, dxil = 0, sm5 = 0, unread = 0, noCounts = 0, vendor = 0, nvidia = 0, most[4] = {};

    int sigId(const Sig& g) {
        auto it = sigIds.find(g);
        if (it == sigIds.end()) { it = sigIds.emplace(g, (int)sigs.size()).first; sigs.push_back(g); }
        return it->second;
    }
    bool fits(int out, int in) {
        if (out < 0 || in < 0) return false;
        uint64_t key = (uint64_t)(uint32_t)out << 32 | (uint32_t)in;
        auto it = memo.find(key);
        if (it != memo.end()) return it->second;
        return memo[key] = std::includes(sigs[out].begin(), sigs[out].end(), sigs[in].begin(), sigs[in].end());
    }

    // Like `fits`, and every value also has the same type and all the components that are read. The runtime
    // turns down nearly every pair that fails this (tested on Stellar Blade), so the game cannot use them either.
    bool exact(const Shader& a, const Shader& b) {
        if (!fits(a.out, b.in)) return false;
        uint64_t key = (uint64_t)(uint32_t)a.outMore << 32 | (uint32_t)b.inMore;
        auto it = exactMemo.find(key);
        if (it != exactMemo.end()) return it->second;
        bool ok = true;
        for (auto& x : details[b.inMore]) {
            auto y = details[a.outMore].find(x.first);
            ok &= y != details[a.outMore].end() && y->second.first == x.second.first && !(x.second.second & ~y->second.second);
        }
        return exactMemo[key] = ok;
    }
    // The same for mesh shaders, whose values come from two lists and are matched by name.
    std::vector<std::string> notes;  // see Body::note
    std::map<std::tuple<int, int, int>, bool> meshMemo;
    // DirectX turns down a mesh shader and a pixel shader when a value has other components in one than in the other, even if the
    // pixel shader reads fewer (with vertex shaders that is fine); the register does not matter. Checked in Final Fantasy VII
    // Rebirth against 41,127 pairs tried: it tells all of those turned down (9,875) and none of the rest. Not used in other
    // games, which turn down almost none.
    bool sameParts(uint32_t reads, uint32_t given) const { return square ? reads == given : !(reads & ~given); }
    bool meshFits(const Shader& m, const Shader& p) {
        auto it = meshMemo.emplace(std::make_tuple(m.outMore, m.inMore, p.inMore), true);
        if (!it.second) return it.first->second;
        bool ok = true;
        for (auto& x : details[p.inMore]) {
            bool found = false;
            for (int list : {m.outMore, m.inMore})
                for (auto& y : details[list])
                    found |= std::get<0>(x.first) == std::get<0>(y.first) && std::get<1>(x.first) == std::get<1>(y.first) &&
                             x.second.first == y.second.first && sameParts(x.second.second, y.second.second);
            ok &= found;
        }
        return it.first->second = ok;
    }
    int detailId(const uint8_t* code, uint32_t size, const char* part, bool input, int sig) {
        std::map<std::tuple<std::string, uint32_t, uint32_t>, std::pair<uint32_t, uint32_t>> m;
        uint32_t len = 0, stride = 32, lead = 4;
        char v1[5] = {part[0], part[1], part[2], '1', 0};
        const uint8_t* c = dxbc::chunk(code, size, v1, &len);
        if (!c) { c = dxbc::chunk(code, size, part, &len); stride = 24; lead = 0; }
        if (!c && part[0] == 'O') { c = dxbc::chunk(code, size, "OSG5", &len); stride = 28; lead = 4; }
        uint32_t n = c && len >= 8 ? dxbc::u32(c) : 0, dxil = 0;
        const uint32_t unfed = dxbc::chunk(code, size, "DXIL", &dxil) ? 6 : 4;  // as in `signature`
        if (n > 64 || 8ull + (uint64_t)n * stride > len) n = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* e = c + 8 + i * stride + lead;
            uint32_t at = dxbc::u32(e), reg = dxbc::u32(e + 16);
            if (at >= len || reg == NOTHING || (input && dxbc::u32(e + 8) >= unfed)) continue;
            m[{lower(std::string((const char*)c + at, strnlen((const char*)c + at, len - at))), dxbc::u32(e + 4), reg}] = {dxbc::u32(e + 12), e[20]};
        }
        std::vector<uint32_t> key;
        for (auto& x : m) { key.push_back(x.second.first); key.push_back(x.second.second); }
        auto it = detailIds.emplace(std::make_pair(sig, key), (int)details.size());
        if (it.second) details.push_back(std::move(m));
        return it.first->second;
    }

    void load(Library& from, uint16_t pakNumber, const Progress& progress) {
        auto get = [&](uint64_t at, uint64_t n) { return from.get(at, n); };
        ShaderLib lib;
        lib.open(from.size, get);
        size_t n = lib.shaders.size();
        uint64_t at = 4 + 4 + (uint64_t)lib.width * lib.maps + 4;
        Bytes h = get(at, (uint64_t)lib.width * n);
        at += h.size() + 4;
        Bytes m = get(at, 16ull * lib.maps);
        at += m.size() + 4 + 17ull * n;
        auto count = [&] { uint32_t v; Bytes b = get(at, 4); memcpy(&v, b.data(), 4); at += 4; return v; };
        uint32_t preload = count();
        at += 16ull * preload;
        uint32_t k = count();
        Bytes ix = get(at, 4ull * k);

        std::vector<uint32_t> number(n);
        for (size_t i = 0; i < n; i++) {
            if (i % 500 == 0) progress((unsigned)i, (unsigned)n);
            const ShaderLib::Code& c = lib.shaders[i];
            Hash hash((const char*)h.data() + lib.width * i, lib.width);
            auto fresh = id.emplace(hash, (uint32_t)all.size());
            number[i] = fresh.first->second;
            if (!fresh.second) continue;
            Shader s;
            s.hash = hash;
            s.p = PlanShader{from.base() + lib.codeAt + c.offset, c.size, c.plain, 0, 0, pakNumber, c.stage, 0, 0, 0, 0, 0, from.lock(), 0};
            if (c.size <= 64u << 20 && c.plain <= 64u << 20) {
                Bytes b = get(lib.codeAt + c.offset, c.size);
                if (unpack(c.size, c.plain, b)) read(s, b);
                else unread++;
            } else unread++;
            all.push_back(std::move(s));
        }
        bool global = from.e.name.find("-Global-") != std::string::npos;  // its shaders are combined freely
        if (global) { globals.insert(groups.size()); groups.push_back(number); return; }
        for (uint32_t i = 0; i < lib.maps; i++) {
            uint32_t first = dxbc::u32(&m[16 * i]), many = dxbc::u32(&m[16 * i + 4]);
            if ((uint64_t)first + many > k) throw std::runtime_error("bad shader map");
            groups.emplace_back();
            for (uint32_t j = 0; j < many; j++) {
                uint32_t s = dxbc::u32(&ix[4 * (size_t)(first + j)]);
                if (s >= n) throw std::runtime_error("bad shader index");
                groups.back().push_back(number[s]);
            }
        }
    }

    // The same from a .utoc. `where` finds every group; `file` gives the number of a .ucas and `keep` puts aside a group
    // that cannot be read directly, and says where.
    std::unordered_set<uint32_t> absent;  // shaders whose code has not been found yet
    unsigned recovered = 0;               // those found later, in another library
    struct Spot { Toc* toc; const Toc::Chunk* chunk; };
    // Unreal 6, shader model 6: a group put back together, and where each of its shaders is. Several at the same time, each
    // thread with its own copy of the dictionary the game compresses them with.
    const Pieces* pieces = nullptr;
    unsigned rebuilt = 0, unlike = 0;   // unlike: without the signature they had, so they are left out
    std::string firstOdd;               // what went wrong with the first group that could not be read
    struct Whole { Bytes bytes; std::vector<std::pair<uint32_t, uint32_t>> at; unsigned unlike = 0; std::string error; bool ok = false; };
    struct Batch { size_t first = 0; std::vector<Whole> groups; } batch;
    template <class Where> void rebuildFrom(const IoLib& lib, size_t first, Where where) {
        const size_t many = std::min<size_t>(256, lib.groups.size() - first);
        batch.first = first;
        batch.groups.assign(many, Whole());
        std::vector<Bytes> raw(many);
        for (size_t i = 0; i < many; i++) {
            const IoLib::Group& g = lib.groups[first + i];
            Spot spot = where(g.id);
            try { if (g.kind == 1 && spot.toc && spot.chunk->size == g.size && g.plain <= 64u << 20) raw[i] = spot.toc->get(*spot.chunk); } catch (std::runtime_error&) {}
        }
        std::atomic<size_t> next{0};
        auto work = [&] {
            Bytes room = pieces->dictionary;
            const size_t start = room.size();
            for (size_t i; (i = next++) < many;) {
                const IoLib::Group& g = lib.groups[first + i];
                Whole& w = batch.groups[i];
                if (raw[i].empty()) continue;
                try {
                    const uint8_t* data = raw[i].data();
                    if (g.size != g.plain) {
                        if (room.size() < start + g.plain) room.resize(start + g.plain);
                        if (!oodle::unpack(data, raw[i].size(), &room[start], g.plain, start)) throw std::runtime_error("a group could not be decompressed");
                        data = &room[start];
                    }
                    columns::Group c;
                    c.open(data, g.plain);
                    if (c.shaders != g.count) throw std::runtime_error("a group has another number of shaders");
                    for (uint32_t k = 0; k < c.shaders; k++) {
                        bool same = false;
                        Bytes one = columns::build(pieces->table, c, &same);
                        if (!same) { w.unlike++; one.clear(); }
                        w.at.push_back({(uint32_t)w.bytes.size(), (uint32_t)one.size()});
                        w.bytes.insert(w.bytes.end(), one.begin(), one.end());
                    }
                    w.ok = true;
                } catch (std::exception& x) { w.error = x.what(); }
                Bytes().swap(raw[i]);
            }
        };
        std::vector<std::thread> threads;
        for (int t = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 16)); t--;) threads.emplace_back(work);
        for (std::thread& t : threads) t.join();
    }
    template <class Where, class File, class Keep> void load(const IoLib& lib, bool global, Where where, File file, Keep keep, const Progress& progress) {
        std::vector<uint32_t> number(lib.shaders.size(), NOTHING);
        for (size_t i = 0; i < lib.groups.size(); i++) {
            if (i % 100 == 0) progress((unsigned)i, (unsigned)lib.groups.size());
            const IoLib::Group& g = lib.groups[i];
            Bytes b;
            PlanShader at{};
            at.size = g.size; at.plain = g.plain;
            bool ok = g.size <= 64u << 20 && g.plain <= 64u << 20;
            Spot spot = where(g.id);
            Whole* whole = nullptr;
            if (g.kind) {
                if (i == 0 || i >= batch.first + batch.groups.size()) rebuildFrom(lib, i, where);
                whole = &batch.groups[i - batch.first];
                ok = whole->ok;
                unlike += whole->unlike;
                if (!whole->error.empty() && firstOdd.empty()) firstOdd = whole->error;
                if (ok) { b.swap(whole->bytes); at.size = at.plain = (uint32_t)b.size(); keep(b, at); }
            }
            else try {
                if (ok && (ok = spot.toc && spot.chunk->size == g.size)) {
                    b = spot.toc->get(*spot.chunk);
                    size_t part = 0;
                    if (spot.toc->direct(*spot.chunk, part, at.at)) { at.pak = file(spot.toc->parts[part]); at.lock = spot.toc->encrypted ? 16 : 0; }
                    else keep(b, at);
                    ok = unpack(g.size, g.plain, b);
                }
            } catch (std::runtime_error&) { ok = false; }
            for (uint32_t k = 0; k < g.count; k++) {
                uint32_t n = lib.index[g.first + k];
                const IoLib::Code& c = lib.shaders[n];
                auto fresh = id.emplace(lib.hashes[n], (uint32_t)all.size());
                number[n] = fresh.first->second;
                // Known only from a list whose files are not here (Fortnite downloads some while playing), and now there is one with it.
                uint32_t from = c.at, size = c.size;
                if (whole) { const bool there = ok && c.at < whole->at.size(); from = there ? whole->at[c.at].first : 0; size = there ? whole->at[c.at].second : 0; rebuilt += size != 0; }
                const bool found = !fresh.second && ok && size && absent.erase(fresh.first->second);
                if (!fresh.second && !found) continue;
                Shader s;
                s.hash = lib.hashes[n];
                s.p = at;
                s.p.stage = c.stage; s.p.skip = from; s.p.length = size;
                if (ok && size) read(s, Bytes(b.begin() + from, b.begin() + from + size));
                else { unread++; absent.insert((uint32_t)all.size()); }
                if (found) { unread--; recovered++; all[fresh.first->second] = std::move(s); }
                else all.push_back(std::move(s));
            }
        }
        for (uint32_t& n : number) if (n == NOTHING) throw std::runtime_error("a shader is in no group");
        if (global) { globals.insert(groups.size()); groups.push_back(number); return; }
        for (auto& m : lib.maps) {
            groups.emplace_back();
            for (uint32_t k = 0; k < m.second; k++) groups.back().push_back(number[lib.index[m.first + k]]);
        }
    }

    // A few shaders of every kind, as they come in the game, to study what is not known: [size][stage][bytes]...
    bool square = false;  // the 4.26 of Square Enix
    FILE* samples = nullptr;
    std::map<std::string, unsigned> kinds;
    void sample(unsigned stage, const Body& d, const Bytes& b) {
        std::string keys = std::to_string(stage) + " flags " + std::to_string(d.flags) + (d.oddExtension ? " odd" : "") + (d.nv ? " nv" : "") + " data ";
        uint32_t extra = b.size() >= 4 ? dxbc::u32(&b[b.size() - 4]) : 0;
        if (extra >= 4 && extra <= b.size()) {
            std::set<uint8_t> k;
            for (size_t at = b.size() - extra; at + 5 <= b.size() - 4;) { k.insert(b[at]); uint32_t n = dxbc::u32(&b[at + 1]); at += 5; if (n > b.size() - 4 - at) break; at += n; }
            for (uint8_t c : k) if (c > 32 && c < 127) keys += (char)c;
        } else keys += "none";
        unsigned& n = kinds[keys];
        if (n++ < 2 && samples && b.size() < 1u << 20) { uint32_t h[2] = {(uint32_t)b.size(), stage}; fwrite(h, 4, 2, samples); fwrite(b.data(), 1, b.size(), samples); }
    }

    void read(Shader& s, const Bytes& b) {
        Body d = body(b);
        if (kinds.size() < 400) sample(s.p.stage, d, b);
        if (!d.code) { unread++; return; }
        if (remember && d.size >= 20) { std::array<uint8_t, 16> x; memcpy(x.data(), d.code + 4, 16); signatures.insert(x); }
        (dxbc::chunk(d.code, d.size, "DXIL", nullptr) ? dxil : sm5)++;
        if (!d.counts) { noCounts++; return; }
        if (d.oddExtension) { vendor++; return; }  // an extension we do not know how to ask for
        if (d.nv) nvidia++;
        s.usable = true;
        if (!rules || d.square) {  // Kuro (Wuthering Waves) and Square Enix count two more kinds in 4.26, so the others have other numbers
            const int kind = kindOf(d);
            s.rays = kind == 100;
            if (kind >= 0 && kind < 100 && kind != s.p.stage) { s.p.stage = (uint8_t)kind; renumbered++; }
        }
        s.p.cbs = d.cbs; s.p.samplers = d.samplers; s.p.srvs = d.srvs; s.p.uavs = d.uavs; s.p.nv = d.nv;
        s.p.flags = rules ? d.flags : 0;
        s.p.spaces = d.spaces;
        if (!d.note.empty() && notes.size() < 4000) notes.push_back(std::to_string(s.p.stage) + " " + d.note);
        square |= d.square;
        unsigned v[4] = {d.cbs, d.samplers, d.srvs, d.uavs};
        for (int i = 0; i < 4; i++) most[i] = std::max(most[i], v[i]);
        if (s.p.stage > SG) return;
        if (rules && s.p.stage == SD) return;
        if (rules && s.p.stage == SH) {  // what it gives per vertex and per triangle
            Sig out = signature(d.code, d.size, "OSGN", false), more = signature(d.code, d.size, "PSGN", false);
            for (auto& x : out) if (std::get<0>(x) == "sv_position") s.position = true;
            s.out = sigId(out);
            s.patch = sigId(more);
            s.outMore = detailId(d.code, d.size, "OSGN", false, s.out);
            s.inMore = detailId(d.code, d.size, "PSGN", false, s.patch);
            return;
        }
        if (s.p.stage != SV) s.in = sigId(signature(d.code, d.size, "ISGN", true));
        if (s.p.stage != SP) {
            Sig out = signature(d.code, d.size, "OSGN", false);
            for (auto& x : out) if (std::get<0>(x) == "sv_position") s.position = true;
            s.out = sigId(out);
        }
        if (s.in >= 0) s.inMore = detailId(d.code, d.size, "ISGN", true, s.in);
        if (s.out >= 0) s.outMore = detailId(d.code, d.size, "OSGN", false, s.out);
        if (s.p.stage == SH || s.p.stage == SD) s.patch = sigId(signature(d.code, d.size, "PSGN", false));
    }
};

// ---- the game's own list of pipelines (file version 19 = UE 4.26, 29 = 5.6, 32 = 5.9)
struct Known { std::set<Hash> compute; std::set<std::vector<Hash>> graphics; unsigned other = 0; };
inline void pipelines(const Bytes& c, Known& k, int tail) {
    Reader r(c.data(), c.size());
    if (r.get<uint64_t>() != 0x5049504543414348ull) throw std::runtime_error("unknown pipeline list format");
    uint32_t version = r.get<uint32_t>();
    if (version < 19 || version > 32) throw std::runtime_error("unsupported pipeline list version " + std::to_string(version));
    size_t H = version >= 31 ? 8 : 20, lead = version >= 31 ? 8 : 4;  // size of a hash; where they start in a pipeline
    bool checked = false;
    r.skip(21);
    uint64_t toc = r.get<uint64_t>();
    if (toc > c.size()) throw std::runtime_error("truncated pipeline list");
    r.at = (size_t)toc;
    r.skip(8);
    r.skip(r.get<uint8_t>() ? 20 : 4);
    for (uint32_t n = r.get<uint32_t>(); n--;) {
        r.skip(4);
        uint64_t at = r.get<uint64_t>(), size = r.get<uint64_t>();
        r.skip(52);
        r.skip((uint64_t)H * r.get<uint32_t>());
        r.skip(tail ? tail : version >= 22 ? 18 : 10);
        if (at > c.size() || size > c.size() - at || size < 4 + H) throw std::runtime_error("bad pipeline");
        const char* d = (const char*)c.data() + at;
        uint32_t type = dxbc::u32((const uint8_t*)d);
        if (type == 0 && !checked) {  // a compute one is just the start and a hash: some studios mix versions (Gears of War: E-Day)
            checked = true;
            for (size_t l : {4, 8}) if (size == l + H) lead = l;
        }
        if (type == 0) k.compute.insert(Hash(d + lead, H));
        else if (type == 1 && size >= lead + 5 * H + (version == 20 ? 40 : 0)) {  // vertex, pixel, geometry, hull and domain (until 20), mesh and amplification (from 20)
            int last = version == 20 ? 5 : 3;
            auto h = [&](int i) { return Hash(d + lead + H * (i < 3 ? i : i - 3 + last), H); };
            k.graphics.insert({h(0), h(3), h(4), h(1), h(2)});
        } else k.other++;
    }
}

inline void pipelines(const Bytes& c, Known& k) {
    Known first = k;
    try { pipelines(c, first, 0); k = std::move(first); } catch (std::runtime_error&) {  // Kuro's 22 is shorter
        first = k;
        pipelines(c, first, 10);
        k = std::move(first);
    }
}

struct Plan { unsigned shaders = 0, known = 0, fresh = 0; std::string error; bool crashData = false, listed = false; unsigned fromKeys = 0, downloaded = 0, hidden = 0, unreadPackages = 0, unreadFiles = 0; };  // crashData: see below


// Tries the key (or none) on every .pak. Those that do not open are left out of the analysis.
// All of them; those that stay encrypted; shader libraries that can be read; libraries that open but are compressed.
// The .pak files of a game: those in its folder and, in the games of Kuro, the ones it downloads: Saved\Resources\<version>\...
// (the newest version; what is only for textures, voices or videos is left out).
inline std::vector<fs::path> pakFiles(const fs::path& paksDir) {
    std::vector<fs::path> out, more;
    for (auto& in : pakFolders(paksDir)) {
        const size_t first = out.size();
        for (auto& x : fs::directory_iterator(in)) if (x.path().extension() == ".pak") out.push_back(x.path());
        std::sort(out.begin() + first, out.end());
    }
    std::error_code ec;
    fs::path best;
    std::vector<int> newest;
    for (auto& x : fs::directory_iterator(paksDir.parent_path().parent_path() / "Saved" / "Resources", ec)) {
        int a = 0, b = 0, c = 0;
        if (!x.is_directory(ec) || sscanf(x.path().filename().u8string().c_str(), "%d.%d.%d", &a, &b, &c) != 3 || !fs::exists(x.path() / "Mount", ec)) continue;
        std::vector<int> v = {a, b, c};
        if (best.empty() || v > newest) { best = x.path(); newest = v; }
    }
    if (!best.empty()) for (auto& kind : fs::directory_iterator(best, ec)) {
        const std::string k = lower(kind.path().filename().u8string());
        if (!kind.is_directory(ec) || ends(k, "_hd") || k == "rolevoice" || k.compare(0, 5, "lang_") == 0) continue;
        std::error_code e2;
        for (fs::recursive_directory_iterator it(kind.path(), e2), end; !e2 && it != end; it.increment(e2))
            if (it->path().extension() == ".pak") more.push_back(it->path());
    }
    std::sort(more.begin(), more.end());
    out.insert(out.end(), more.begin(), more.end());
    return out;
}

// Fortnite locks each of some packages with a key of its own. How many of them there are, and how many these keys open.
struct Opened { unsigned tocs = 0, tocsOpen = 0, paks = 0, paksOpen = 0; };
inline bool openWith(Pak& p, const fs::path& x, const std::vector<aes::Key>& ring) {  // false: still locked
    p.open(x);
    if (!p.locked) return true;
    for (const aes::Key& k : ring) {
        Pak q;
        q.key = &k;
        try { q.open(x); } catch (std::runtime_error&) { continue; }
        if (q.locked) continue;
        q.aside = true;
        p = std::move(q);
        return true;
    }
    return false;
}
inline Opened tryRing(const fs::path& paksDir, const std::vector<aes::Key>& ring) {
    Opened r;
    for (auto& x : containers(paksDir)) try {
        Toc t;
        t.open(x);
        if (!t.encrypted) continue;
        r.tocs++;
        for (const aes::Key& k : ring) if (t.unlock(k)) { r.tocsOpen++; break; }
    } catch (std::runtime_error&) {}
    for (const fs::path& x : pakFiles(paksDir)) try {
        Pak p;
        bool ok = openWith(p, x, ring);
        if (!p.encryptedIndex) continue;
        r.paks++;
        r.paksOpen += ok;
    } catch (std::runtime_error&) {}
    return r;
}

}  // namespace unreal
#include "unreal_everywhere.h"
namespace unreal {
struct Locks { unsigned paks = 0, closed = 0, libraries = 0, packed = 0; bool loose = false; };  // loose: no library, and files that may have shaders inside
inline Locks tryKey(const fs::path& paksDir, const aes::Key* key) {
    Locks r;
    for (auto& x : containers(paksDir)) {
        try {
            Toc t;
            t.key = key;
            t.open(x);
            for (const Toc::Chunk& c : t.chunks) {
                if (c.id[11] != Toc::LIBRARY) continue;
                r.paks++;  // they count as one more file
                bool good = !t.encrypted;
                if (t.encrypted && key) try { IoLib lib; lib.open(t.get(c)); good = true; } catch (std::runtime_error&) {}
                r.libraries += good;
                r.closed += !good;
                break;
            }
        } catch (std::runtime_error&) {}
    }
    for (const fs::path& x : pakFiles(paksDir)) {
        r.paks++;
        try {
            Pak p;
            p.key = key;
            p.open(x);
            bool closed = p.locked;
            for (const Entry& e : p.files) {
                r.loose |= e.name.find("GlobalShaderCache") != std::string::npos || ends(e.name, ".uexp");
                if (!ends(lower(e.name), ".ushaderbytecode")) continue;
                if (e.method) { r.packed++; continue; }
                bool good = !e.encrypted;
                if (e.encrypted && key) {
                    Bytes b = p.part(e, 0, 4);  // a library starts with its version, a small number
                    good = dxbc::u32(b.data()) >= 1 && dxbc::u32(b.data()) <= 16;
                }
                if (good) r.libraries++;
                else closed = true;
            }
            r.closed += closed;
        } catch (std::runtime_error&) {}  // another problem, which the analysis will explain
    }
    return r;
}

// Writes plan.txt (to read) and plan.bin (for the worker) into `out`.
inline bool isSM6(const std::string& name) { return lower(name).find("pcd3d_sm6") != std::string::npos; }

// The same for .pak files: the number of the last patch that brings each library or list of pipelines.
struct Newest {
    std::unordered_map<std::string, long> by;
    static std::string name(const Pak& p, const Entry& e) { return lower(p.mount + e.name); }
    static bool wanted(const Entry& e) { return ends(lower(e.name), ".ushaderbytecode") || ends(lower(e.name), ".upipelinecache"); }
    Newest(const fs::path& paksDir, const aes::Key* key) {
        for (const fs::path& x : pakFiles(paksDir)) if (long n = patchNumber(x)) try {
            Pak p;
            p.key = key;
            p.open(x);
            if (!p.locked) for (const Entry& e : p.files) if (wanted(e)) { long& v = by[name(p, e)]; v = std::max(v, n); }
        } catch (std::runtime_error&) {}  // said later
    }
    bool old(const fs::path& file, const Pak& p, const Entry& e) const { auto it = by.find(name(p, e)); return it != by.end() && it->second > patchNumber(file); }
};

// `listOnly`: only what is in the game's own list of pipelines, if it has one.
// `mobile`: only the shaders for feature level ES3.1, which Fortnite uses in its Performance mode.
inline Plan plan(const fs::path& paksDir, const fs::path& out, const Progress& progress, const uint8_t* rawKey = nullptr, unsigned rules = 0, bool listOnly = false, bool mobile = false,
                 const std::vector<aes::Key>* ring = nullptr,    // keys to try on every locked file
                 const fs::path& downloads = fs::path(), bool search = false) {  // search: for shaders inside every file
                       // where the game keeps what it downloads while playing
    aes::Key key;
    if (rawKey) key.load(rawKey);
    Plan result;
    struct File { FILE* f; ~File() { if (f) fclose(f); } } report{openFile(out / "plan.txt", "wb")};
    if (!report.f) { result.error = "Cannot write to the work folder"; return result; }

    File samples{openFile(out / "samples.bin", "wb")};
    Analysis a;
    a.rules = rules;
    a.samples = samples.f;
    a.remember = search;
    Known known;
    std::vector<fs::path> unpacked;
    size_t locked = 0, unknown = 0;
    std::vector<fs::path> paks = pakFiles(paksDir);
    if (paks.size() > 20000) paks.resize(20000);

    // Unreal 5: the shaders are in .utoc and .ucas files.
    std::vector<std::unique_ptr<Toc>> tocs, others;  // others: without shaders by what they say, only for `search`
    std::vector<std::string> closed;                 // packages that cannot be read
    std::unordered_map<std::string, Analysis::Spot> chunks;
    bool ioSM6 = false;
    unsigned shutTocs = 0, openTocs = 0, shutPaks = 0, openPaks = 0;
    if (rules) {
        std::vector<fs::path> list = containers(paksDir);
        for (auto& x : list) {
            auto t = std::make_unique<Toc>();
            try {
                t->key = rawKey ? &key : nullptr;
                t->open(x);
                bool shut = t->encrypted && !rawKey;
                if (shut && ring) for (const aes::Key& k : *ring) if (t->unlock(k)) { shut = false; t->aside = true; break; }
                if (shut && ring) { fprintf(report.f, "%s: locked, none of the keys opens it (it asks for %s)\n", (const char*)x.filename().u8string().c_str(), t->keyId.c_str()); shutTocs++; closed.push_back((const char*)x.filename().u8string().c_str()); continue; }
                unsigned libraries = 0, groups = 0;
                for (const Toc::Chunk& c : t->chunks) { libraries += c.id[11] == Toc::LIBRARY; groups += c.id[11] == Toc::GROUP; }
                if (!libraries && !groups) {
                    if (shut) closed.push_back((const char*)x.filename().u8string().c_str());
                    else if (search) others.push_back(std::move(t));
                    continue;
                }
                fprintf(report.f, "%s: version %u, %u libraries, %u groups of shaders%s%s\n", (const char*)x.filename().u8string().c_str(), t->version,
                        libraries, groups, t->encrypted ? ", encrypted" : "", t->parts.size() > 1 ? ", in several files" : "");
                if (shut) { locked++; continue; }
                openTocs += t->aside;
                for (const Toc::Chunk& c : t->chunks) if (c.id[11] == Toc::GROUP) chunks[c.id] = {t.get(), &c};
                tocs.push_back(std::move(t));
            } catch (std::runtime_error& e) { unknown++; closed.push_back(std::string((const char*)x.filename().u8string().c_str()) + ": " + e.what()); fprintf(report.f, "%s: %s\n", (const char*)x.filename().u8string().c_str(), e.what()); }
        }
    }
    std::error_code none_;
    if (rules && !downloads.empty() && fs::exists(downloads / "cas.jrn", none_)) try {
        const Downloads::Places here = Downloads::places(downloads);
        fprintf(report.f, "downloaded while playing: %zu pieces of any kind\n", here.size());
        std::vector<fs::path> lists;
        for (auto& x : fs::directory_iterator(paksDir)) if (x.path().extension() == ".uondemandtoc") lists.push_back(x.path());
        std::sort(lists.begin(), lists.end());
        for (const fs::path& x : lists) try {
            unsigned total = 0;
            std::unique_ptr<Toc> t = Downloads::open(x, downloads, here, [&](const std::string& id) { return chunks.count(id) != 0; }, total);
            if (!total) continue;
            fprintf(report.f, "  %s: %u groups of shaders to download, %zu are here and not in the game's files\n", (const char*)x.filename().u8string().c_str(), total, t->chunks.size());
            for (const Toc::Chunk& c : t->chunks) chunks.emplace(c.id, Analysis::Spot{t.get(), &c});
            result.downloaded += (unsigned)t->chunks.size();
            tocs.push_back(std::move(t));
        } catch (std::runtime_error& e) { fprintf(report.f, "  %s: %s\n", (const char*)x.filename().u8string().c_str(), e.what()); }
    } catch (std::exception& e) { fprintf(report.f, "downloaded while playing: %s\n", e.what()); }
    auto where = [&](const std::string& id) { auto it = chunks.find(id); return it == chunks.end() ? Analysis::Spot{nullptr, nullptr} : it->second; };
    // What needed one of the keys goes last, to tell what they add.
    std::stable_partition(tocs.begin(), tocs.end(), [](const std::unique_ptr<Toc>& t) { return !t->aside; });
    struct Io { IoLib lib; std::string id; bool sm6, aside = false; };
    unsigned inPieces = 0;  // libraries whose shaders are incomplete: a table of the game has the rest
    Pieces pieces;
    std::vector<Io> libs;
    std::unordered_map<std::string, const Toc::Chunk*> newest;  // a patch brings its libraries whole
    unsigned replaced = 0;
    for (auto& t : tocs) for (const Toc::Chunk& c : t->chunks) if (c.id[11] == Toc::LIBRARY) newest[c.id] = &c;
    for (auto& t : tocs)
        for (const Toc::Chunk& c : t->chunks) {
            if (c.id[11] != Toc::LIBRARY) continue;
            if (newest[c.id] != &c) { replaced++; continue; }
            if (!c.id.compare(0, 8, "\x6a\xe4\x11\x9f\xf8\xb2\x6a\xe1", 8)) {  // xxh3 of "materializationcanonical-pcd3d_sm6", in UTF-16
                if (!mobile) try { pieces.open(t->get(c)); fprintf(report.f, "table of the shaders in pieces: %zu types, %zu constants, %zu tiles\n", pieces.table.types.size(), pieces.table.constants.size(), pieces.table.tiles.size()); }
                    catch (std::runtime_error& e) { fprintf(report.f, "table of the shaders in pieces: %s\n", e.what()); }
                continue;
            }
            Io io;
            io.id = c.id;
            io.sm6 = false;
            io.aside = t->aside;
            try {
                io.lib.open(t->get(c));
                if (std::any_of(io.lib.groups.begin(), io.lib.groups.end(), [](const IoLib::Group& g) { return g.kind != 0; })) {
                    io.sm6 = true;  // only those are kept so
                    inPieces++;
                }
                else for (const IoLib::Group& g : io.lib.groups) {  // which kind: look at the first shader that is not for ray tracing
                    Analysis::Spot s = where(g.id);
                    if (!g.count || io.lib.shaders[io.lib.index[g.first]].stage > SC || !s.toc) continue;
                    Bytes b;
                    try { b = s.toc->get(*s.chunk); } catch (std::runtime_error&) { if (s.toc->fetched) continue; throw; }
                    if (!unpack(g.size, g.plain, b)) throw std::runtime_error("a group could not be decompressed");
                    const IoLib::Code& k = io.lib.shaders[io.lib.index[g.first]];
                    Bytes one(b.begin() + k.at, b.begin() + k.at + k.size);
                    Body d = body(one);
                    if (!d.code) continue;
                    io.sm6 = dxbc::chunk(d.code, d.size, "DXIL", nullptr) != nullptr;
                    break;
                }
                ioSM6 |= io.sm6;
                libs.push_back(std::move(io));
            } catch (std::runtime_error& e) { fprintf(report.f, "library in %s: %s\n", (const char*)t->path.filename().u8string().c_str(), e.what()); (t->encrypted ? locked : unknown)++; }
        }
    if (replaced) fprintf(report.f, "%u libraries replaced by newer patches\n", replaced);
    if (inPieces) fprintf(report.f, "%u libraries keep their shaders in pieces%s\n", inPieces, mobile ? ": not read" : "");
    if (mobile) {
        ioSM6 = false;
        libs.erase(std::remove_if(libs.begin(), libs.end(), [](const Io& io) { return io.sm6; }), libs.end());
    } else if (inPieces && !pieces.ready()) { result.error = "The game keeps its shaders in pieces, and its table could not be read. See plan.txt"; return result; }
    a.pieces = &pieces;
    std::vector<fs::path> cas;  // numbered after the .pak files
    const Newest newer(paksDir, rawKey ? &key : nullptr);
    for (size_t i = 0; i < paks.size(); i++) {
        Pak p;
        try {
            p.key = rawKey ? &key : nullptr;
            if (ring) openWith(p, paks[i], *ring) ? (openPaks += p.aside) : shutPaks++;
            else p.open(paks[i]);
            fprintf(report.f, "pak %zu: %s, %.1f MB, mark %08X, version %u%s, %s", i, (const char*)paks[i].filename().u8string().c_str(), p.length / 1048576.0, p.mark, p.version, p.kuro ? " (Kuro)" : "",
                    p.locked ? "encrypted index\n" : "");
            if (p.locked) { locked++; closed.push_back((const char*)paks[i].filename().u8string().c_str()); if (ring) fprintf(report.f, "  it asks for the key %s\n", p.keyId.c_str()); continue; }
            fprintf(report.f, "%zu files, compression:", p.files.size());
            for (auto& m : p.methods) if (!m.empty()) fprintf(report.f, " %s", m.c_str());
            fputc('\n', report.f);
        } catch (std::runtime_error& x) {
            unknown++;
            closed.push_back(std::string((const char*)paks[i].filename().u8string().c_str()) + ": " + x.what());
            fprintf(report.f, "pak %zu: %s\n  its last bytes:", i, x.what());
            try { for (uint8_t b : p.read(p.length - std::min<uint64_t>(p.length, 256), std::min<uint64_t>(p.length, 256))) fprintf(report.f, " %02x", b); } catch (std::runtime_error&) {}
            fputc('\n', report.f);
            continue;
        }
        bool sm6 = ioSM6;  // with both kinds, DirectX 12 uses shader model 6
        for (const Entry& e : p.files) sm6 |= (ends(lower(e.name), ".ushaderbytecode") || ends(lower(e.name), ".upipelinecache")) && isSM6(e.name);
        for (const Entry& e : p.files) {
            std::string n = lower(e.name);
            bool code = ends(n, ".ushaderbytecode"), pso = ends(n, ".upipelinecache");
            // With this on, NVIDIA's crash reports (Aftermath) add data to every shader, and that changes its code.
            if (ends(n, "/config/defaultengine.ini") && n.compare(0, 7, "engine/") && e.plain < 4u << 20 && (!e.encrypted || p.key)) try {
                Library from(p, e, out, "library_list.bin", progress);
                Bytes b = from.get(0, from.size);
                std::string text = lower(std::string(b.begin(), b.end())), mark = "r.gpucrashdebugging.aftermath.dumpshaderdebuginfo";
                for (size_t k = 0; (k = text.find(mark, k)) != std::string::npos;) {
                    size_t line = text.rfind('\n', k), v = k + mark.size();
                    line = line == std::string::npos ? 0 : line + 1;
                    while (v < text.size() && (text[v] == ' ' || text[v] == '=')) v++;
                    if (text.find_first_not_of(" \t+", line) == k) result.crashData = text[v] == '1' || text[v] == 't';
                    k += mark.size();
                }
                if (result.crashData) fprintf(report.f, "%s: NVIDIA's crash reports are on, with shader data\n", e.name.c_str());
            } catch (std::runtime_error&) {}
            if (!code && !pso) continue;
            fprintf(report.f, "%s  %.1f MB\n", e.name.c_str(), e.size / 1048576.0);
            if (newer.old(paks[i], p, e)) { fprintf(report.f, "  replaced by a newer patch\n"); continue; }
            if (sm6 && !mobile && !isSM6(e.name)) { fprintf(report.f, "  not for this mode: the game uses shader model 6\n"); continue; }
            if (mobile && n.find("es31") == std::string::npos && n.find("es3_1") == std::string::npos) { fprintf(report.f, "  not for this mode\n"); continue; }
            if (e.encrypted && !p.key) { fprintf(report.f, "  encrypted: not read\n"); continue; }
            try {
                if (code) {
                    Library from(p, e, out, "library_" + std::to_string(unpacked.size()) + ".bin", progress);
                    if (!from.file.empty()) { fprintf(report.f, "  compressed by the .pak: unpacked, %.1f MB\n", from.size / 1048576.0); unpacked.push_back(from.file); }
                    size_t number = from.file.empty() ? i : paks.size() + unpacked.size() - 1;
                    if (number > 65000) throw std::runtime_error("too many files");
                    a.load(from, (uint16_t)number, progress);
                }
                else {
                    Library from(p, e, out, "library_list.bin", progress);
                    if (from.size > 512u << 20) throw std::runtime_error("too big");
                    const Bytes list = from.get(0, from.size);
                    // As it is in the game, to study the ones that cannot be read
                    if (list.size() < 16u << 20) { File raw{openFile(out / "game_list.bin", "wb")}; if (raw.f) fwrite(list.data(), 1, list.size(), raw.f); }
                    pipelines(list, known);
                }
            } catch (std::runtime_error& x) { fprintf(report.f, "  %s\n", x.what()); }
        }
    }
    if (a.renumbered > a.all.size() / 10) {
        unsigned n = 0;
        for (Shader& s : a.all) if (s.rays && s.p.stage >= 8) { s.p.stage -= 2; n++; }
        fprintf(report.f, "The game numbers its kinds of shaders in another way: %u corrected, and %u of ray tracing\n", a.renumbered, n);
    }
    if (a.all.empty() && libs.empty() && !rules && !locked) try {  // every material has its own
        fprintf(report.f, "No shader library: looking for the shaders inside the game's files\n");
        Loose loose;
        const unsigned first = (unsigned)unpacked.size();
        inlineShaders(paks, out, first, rawKey ? &key : nullptr, progress, loose);
        fprintf(report.f, "%zu files, %zu read (%.1f GB), %zu not read%s%s\n", loose.files, loose.read, loose.bytes / 1073741824.0, loose.unread, loose.firstBad.empty() ? "" : "; the first: ", loose.firstBad.c_str());
        for (int k = 0; k < 2; k++) {
            const Loose::Part& t = loose.part[k];
            fprintf(report.f, "%s: %zu shaders in %zu groups, %.1f MB\n", k ? "the engine's" : "materials", t.codes.size(), t.groups.size(), t.written / 1048576.0);
        }
        if (loose.odd) fprintf(report.f, "%zu groups (%zu shaders) found the second way, so without their names; the first in %s\n", loose.odd, loose.oddShaders, loose.firstOdd.c_str());
        for (int k = 0; k < 2; k++) {
            unpacked.push_back(out / ("library_" + std::to_string(first + k) + ".bin"));
            if (loose.part[k].codes.empty()) continue;
            Pak none;
            Entry e;
            e.name = k ? "Inline-Global-" : "Inline";
            e.method = 1;
            e.plain = fs::file_size(unpacked.back());
            Library from(none, e, unpacked.back());
            a.load(from, (uint16_t)(paks.size() + unpacked.size() - 1), progress);
        }
    } catch (std::runtime_error& x) { fprintf(report.f, "  %s\n", x.what()); }
    size_t beforeCas = paks.size() + unpacked.size();
    if (!libs.empty()) {
        fs::path aside = out / ("library_" + std::to_string(unpacked.size()) + ".bin");
        File loose{openFile(aside, "wb")};
        uint64_t written = 0;
        if (!loose.f) { result.error = "Cannot write to the work folder"; return result; }
        unpacked.push_back(aside);
        beforeCas++;
        auto file = [&](const fs::path& p) {
            size_t n = std::find(cas.begin(), cas.end(), p) - cas.begin();
            if (n == cas.size()) cas.push_back(p);
            if (beforeCas + n > 65000) throw std::runtime_error("too many files");
            return (uint16_t)(beforeCas + n);
        };
        auto keep = [&](const Bytes& b, PlanShader& at) {
            if (fwrite(b.data(), 1, b.size(), loose.f) != b.size()) throw std::runtime_error("disk full: cannot unpack the library");
            at.at = written; at.pak = (uint16_t)(beforeCas - 1); at.lock = 0;
            written += b.size();
        };
        static const char names[2][9] = {"\xf4\xd8\xf5\x09\x78\x12\xb6\xd1", "\xea\x43\x7c\x20\xfd\xab\xbf\xac"};  // Unreal's hash of the names of the global libraries, SM5 and SM6
        size_t open = 0, openRead = 0;
        bool counted = false;
        for (Io& io : libs) {
            if (io.aside && !counted) { counted = true; open = a.all.size(); openRead = a.unread; }
            bool global = !io.id.compare(0, 8, std::string(names[0], 8)) || !io.id.compare(0, 8, std::string(names[1], 8));
            // Unreal 6 names them with xxh3: "global-pcd3d_es31-pcd3d_es3_1" and "global-pcd3d_sm5-pcd3d_sm5", in UTF-16.
            static const char es31[] = "\x20\x5a\x33\x40\x67\xc2\x45\x91", five[] = "\xc3\xfa\xd9\x8e\x7c\xa0\xcc\x31", six[] = "\x16\x80\xba\xe1\xae\x38\xd5\xb9";  // and "global-pcd3d_sm6-pcd3d_sm6"
            if (io.lib.version >= 3) global |= !io.id.compare(0, 8, std::string(es31, 8)) || !io.id.compare(0, 8, std::string(five, 8)) || !io.id.compare(0, 8, std::string(six, 8));
            if (mobile && !io.id.compare(0, 8, std::string(five, 8))) { fprintf(report.f, "library of DirectX 11: not for this mode\n"); continue; }
            fprintf(report.f, "library: %zu shaders in %zu groups, shader model %d%s\n", io.lib.shaders.size(), io.lib.groups.size(), io.sm6 ? 6 : 5, global ? ", global" : "");
            if (ioSM6 && !io.sm6) { fprintf(report.f, "  not for this mode: the game uses shader model 6\n"); continue; }
            try { a.load(io.lib, global, where, file, keep, progress); } catch (std::runtime_error& x) { fprintf(report.f, "  %s\n", x.what()); }
            io.lib = IoLib();
        }
        if (counted) result.fromKeys = (unsigned)((a.all.size() - open) - (a.unread - openRead));
        if (inPieces && !mobile) fprintf(report.f, "put together: %u shaders, all with the signature they had; %u without it, left out%s%s\n", a.rebuilt, a.unlike, a.firstOdd.empty() ? "" : "; the first group that could not be read: ", a.firstOdd.c_str());
        if (a.recovered) fprintf(report.f, "%u shaders missing in one library were found in another\n", a.recovered);
        if (written) fprintf(report.f, "put aside: %.1f MB\n", written / 1048576.0);
    }
    if (search) try {
        const fs::path hidden = out / "library_everywhere.bin";
        std::error_code gone;
        fs::remove(hidden, gone);
        static const std::vector<aes::Key> no;
        std::vector<Toc*> every;
        for (auto* list : {&tocs, &others}) for (auto& t : *list) every.push_back(t.get());
        // And whatever is in the game's folder outside of its packages. A .ucas goes with its .utoc, and a .sig has only signatures.
        std::vector<fs::path> loose;
        
        const fs::path root = paksDir.parent_path().parent_path().parent_path();
        std::error_code ec;
        std::vector<std::string> unseen;
        for (fs::recursive_directory_iterator i(root, fs::directory_options::skip_permission_denied, ec), end; !ec && i != end; i.increment(ec)) {
            std::error_code e2;
            if (!i->is_regular_file(e2)) continue;
            const std::string kind = lower((const char*)i->path().extension().u8string().c_str());
            if (kind == ".pak" || kind == ".utoc" || kind == ".sig") continue;
            if (kind == ".ucas") {
                std::string stem = (const char*)i->path().stem().u8string().c_str();
                const size_t part = stem.rfind("_s");  // the second file and on: name_s1.ucas
                const bool more = part != std::string::npos && part + 2 < stem.size() && stem.find_first_not_of("0123456789", part + 2) == std::string::npos;
                const fs::path in = i->path().parent_path();
                if (!fs::exists(in / fs::u8path(stem + ".utoc"), e2) && !(more && fs::exists(in / fs::u8path(stem.substr(0, part) + ".utoc"), e2))) unseen.push_back(stem + ".ucas: without its .utoc");
            } else loose.push_back(i->path());
        }
        if (ec) unseen.push_back("the game's folder could not be gone through to the end: " + ec.message());
        const Everywhere x = everywhere(paks, every, loose, ring ? *ring : no, a.signatures, mobile, out, hidden, progress);
        fprintf(report.f, "\nLooking inside every file\n");
        for (int k = 0; k < 2; k++) {
            const Everywhere::Side& s = x.side[k];
            fprintf(report.f, "  %s: %zu files, %.1f GB, %zu not read (%zu of them with the mark of a shader). Shaders: %zu, of which %zu were already in the libraries, %zu are new and %zu of no use here. Unclear marks: %zu\n", k ? "opened with the keys" : "not locked", s.files,
                    s.bytes / 1073741824.0, s.unread, s.hints, s.seen, s.had, s.fresh, s.other, s.marks);
        }
        fprintf(report.f, "  groups in columns: %zu%s%s\n", x.odd, x.firstBad.empty() ? "" : "; the first file not read: ", x.firstBad.c_str());
        File list{openFile(out / "everywhere.txt", "wb")};
        if (list.f) for (const std::string& w : x.where) fprintf(list.f, "%s\n", w.c_str());
        size_t unread = x.huge + x.broken + x.side[0].unread + x.side[1].unread + unseen.size();
        const size_t total = paks.size() + (rules ? containers(paksDir).size() : 0);
        fprintf(report.f, "  packages: %zu read, %zu that say they have no shaders and were looked at too, %zu not read\n", total - std::min(total, closed.size()), others.size(), closed.size());
        fprintf(report.f, "  files outside of the packages: %zu, %zu not read\n", x.loose, x.looseUnread);
        fprintf(report.f, "  not looked at here: %zu pieces that are shaders (read above) and %zu under 64 bytes, where no shader fits\n", x.inLibraries, x.tiny);
        fprintf(report.f, "  could not be read: %zu, and %zu packages. All of them in not_read.txt\n", unread, closed.size());
        File gaps{openFile(out / "not_read.txt", "wb")};
        if (gaps.f) {
            fprintf(gaps.f, "Packages that are locked or could not be opened: %zu\n", closed.size());
            for (auto& s : closed) fprintf(gaps.f, "  %s\n", s.c_str());
            fprintf(gaps.f, "Files and pieces that could not be read: %zu\n", unread);
            for (auto& s : unseen) fprintf(gaps.f, "  %s\n", s.c_str());
            for (auto& s : x.notRead) fprintf(gaps.f, "  %s\n", s.c_str());
        }
        result.unreadPackages = (unsigned)closed.size();
        result.unreadFiles = (unsigned)unread;
        if (!x.found.codes.empty()) {
            cas.push_back(hidden);
            Pak none;
            Entry e;
            e.name = "Everywhere";
            e.method = 1;
            e.plain = fs::file_size(hidden);
            Library from(none, e, hidden);
            const size_t before = a.all.size();
            a.load(from, (uint16_t)(beforeCas + cas.size() - 1), progress);
            result.hidden = (unsigned)(a.all.size() - before);
        }
    } catch (std::runtime_error& x) { fprintf(report.f, "looking inside every file: %s\n", x.what()); }
    if (ring) fprintf(report.f, "\nKeys given: %zu. Locked .utoc files: %u open, %u still locked. Locked .pak files: %u open, %u still locked\nShaders read without keys: %zu. Only with them: %u more. In the lists but not in the files: %u\n\n",
                      ring->size(), openTocs, shutTocs, openPaks, shutPaks, a.all.size() - a.unread - result.fromKeys, result.fromKeys, a.unread);
    if (a.all.empty()) {
        result.error = locked ? "The game's files are encrypted and the key does not open them"
                     : unknown ? "This game's .pak files have an unknown format. See plan.txt" : "No readable shader library. See plan.txt";
        return result;
    }
    paks.insert(paks.end(), unpacked.begin(), unpacked.end());  // the worker reads from them too
    paks.insert(paks.end(), cas.begin(), cas.end());
    std::vector<Shader>& all = a.all;

    std::vector<PlanItem> items;
    std::unordered_map<uint64_t, uint32_t> done;  // shader number + root signature -> the item that covers it
    std::unordered_map<uint64_t, uint32_t> rootIds, further;
    std::map<std::pair<uint64_t, uint32_t>, uint32_t> forms;
    auto rootKey = [&](const PlanItem& t) {
        uint64_t k = 0, extra = 0;
        for (int i = 0; i < 5; i++) {
            if (t.s[i] == NOTHING) { k <<= 8; continue; }
            const PlanShader& p = all[t.s[i]].p;
            unsigned v = 1 + std::min<unsigned>(p.cbs, 16);
            // From 5.x on a stage only has the tables it needs. UAVs: see tablesOf.
            if (rules) v |= tablesOf(p, rules) << 5;
            if (rules) extra |= flagsOf(p, rules);
            k = k << 8 | v;
        }
        k = k << 8 | extra << 1 | (all[t.s[front(t)]].p.stage == SC);
        uint64_t id = rootIds.emplace(k, (uint32_t)rootIds.size()).first->second;
        if (a.square) for (int i = 0; i < 5; i++) {  // the exact number of samplers and the lists without end count too
            if (t.s[i] == NOTHING) continue;
            const PlanShader& p = all[t.s[i]].p;
            const uint64_t form = forms.emplace(std::make_pair(p.spaces, (uint32_t)p.samplers), (uint32_t)forms.size()).first->second;
            id = 1000000 + further.emplace(id << 32 | form << 3 | (uint64_t)i, (uint32_t)further.size()).first->second;
        }
        return id;
    };
    // Adds the pipeline if at least one of its stages is new with this root signature.
    auto add = [&](const PlanItem& t, bool always) {
        uint64_t root = rootKey(t);
        bool fresh = false;
        for (int i = 0; i < 5; i++) if (t.s[i] != NOTHING) fresh |= done.emplace((uint64_t)t.s[i] << 32 | root, (uint32_t)items.size()).second;
        if (fresh || always) { items.push_back(t); return fresh; }
        int lead = front(t);
        if (t.s[SP] == NOTHING || (lead == SV && t.s[SH] != NOTHING)) return false;
        PlanItem& had = items[done[(uint64_t)t.s[SP] << 32 | root]];  // not needed: keep it as a spare
        if (had.s[SP] != t.s[SP] || had.s[SG] != t.s[SG] || front(had) != lead || had.s[SD] != t.s[SD] || had.s[lead] == t.s[lead]) return false;
        for (uint32_t& x : had.spare) { if (x == t.s[lead]) break; if (x == NOTHING) { x = t.s[lead]; break; } }
        return false;
    };

    // 1. What the game already compiles. Used to check that our cache entries are the game's.
    auto none = [](const Hash& h) { return h.find_first_not_of('\0') == Hash::npos; };
    size_t missing = 0;
    for (const Hash& h : known.compute) {
        auto it = a.id.find(h);
        if (it == a.id.end() || !all[it->second].usable) { missing++; continue; }
        add({{it->second, NOTHING, NOTHING, NOTHING, NOTHING}}, true);
    }
    std::unordered_set<uint64_t> knownPairs;
    size_t vertexOnly = 0, special = 0;
    for (auto& g : known.graphics) {
        PlanItem t;
        bool ok = true;
        for (int i = 0; i < 5; i++) {
            t.s[i] = NOTHING;
            if (none(g[i])) continue;
            auto it = a.id.find(g[i]);
            if (it == a.id.end() || !all[it->second].usable || all[it->second].p.stage != i) { ok = false; break; }
            t.s[i] = it->second;
        }
        if (!ok || (t.s[SV] == NOTHING) != (rules && t.s[SH] != NOTHING)) { missing++; continue; }
        add(t, true);
        if (t.s[SH] != NOTHING || t.s[SG] != NOTHING) special++;
        else if (t.s[SP] == NOTHING) vertexOnly++;
        else knownPairs.insert((uint64_t)t.s[SV] << 32 | t.s[SP]);
    }
    size_t knownCount = items.size();

    // 2. Everything else. Pairs first; vertex shaders alone (depth, shadows) last.
    for (uint32_t i = 0; i < all.size(); i++)
        if (all[i].usable && all[i].p.stage == SC) add({{i, NOTHING, NOTHING, NOTHING, NOTHING}}, false);
    size_t computeCount = items.size() - knownCount;
    std::unordered_set<uint64_t> together, predicted;
    size_t tess = 0, geo = 0, mesh = 0;
    for (size_t g = 0; g < a.groups.size(); g++) {
        if (g % 200 == 0) progress((unsigned)g, (unsigned)a.groups.size());
        std::vector<uint32_t> by[5];
        std::set<uint32_t> once(a.groups[g].begin(), a.groups[g].end());
        for (uint32_t s : once) if (all[s].usable && all[s].p.stage <= SG) by[all[s].p.stage].push_back(s);
        for (uint32_t v : by[SV])
            for (uint32_t p : by[SP]) {
                uint64_t key = (uint64_t)v << 32 | p;
                bool ok = all[v].position && a.exact(all[v], all[p]), k = knownPairs.count(key) != 0;
                if (k) { together.insert(key); if (ok) predicted.insert(key); }
                if (ok) add({{v, NOTHING, NOTHING, p, NOTHING}}, false);
            }
        if (rules) {  // mesh shaders, with every amplification shader of the group if it has any
            std::vector<uint32_t> amps = by[SD];
            if (amps.empty()) amps.push_back(NOTHING);
            for (uint32_t h : by[SH]) for (uint32_t d : amps) {
                for (uint32_t p : by[SP]) if (a.meshFits(all[h], all[p]) && add({{NOTHING, h, d, p, NOTHING}}, false)) mesh++;
                if (add({{NOTHING, h, d, NOTHING, NOTHING}}, false)) mesh++;
            }
        } else for (uint32_t h : by[SH])
            for (uint32_t d : by[SD]) {
                if (!a.fits(all[h].out, all[d].in) || !a.fits(all[h].patch, all[d].patch)) continue;
                for (uint32_t v : by[SV]) {
                    if (!a.fits(all[v].out, all[h].in)) continue;
                    if (add({{v, h, d, NOTHING, NOTHING}}, false)) tess++;
                    for (uint32_t p : by[SP])
                        if (all[d].position && a.fits(all[d].out, all[p].in) && add({{v, h, d, p, NOTHING}}, false)) tess++;
                }
            }
        for (uint32_t e : by[SG])
            for (uint32_t v : by[SV]) {
                if (!a.fits(all[v].out, all[e].in)) continue;
                if (a.exact(all[v], all[e]) && add({{v, NOTHING, NOTHING, NOTHING, e}}, false)) geo++;  // depth only, no pixel shader
                for (uint32_t p : by[SP])
                    if (a.fits(all[e].out, all[p].in) && a.exact(all[v], all[e]) && a.exact(all[e], all[p]) && add({{v, NOTHING, NOTHING, p, e}}, false)) geo++;
            }
    }
    // Pixel shaders with no vertex shader in their own group: decals, light functions, interface... use one of the
    // engine's. Which one matters, because the root signature depends on both, so a few kinds are tried: first those that the
    // game's list pairs across groups, then the global ones, then the most common.
    size_t beforeApart = items.size();
    std::vector<bool> covered(all.size()), isGlobal(all.size());
    for (const PlanItem& t : items) if (t.s[SP] != NOTHING) covered[t.s[SP]] = true;
    for (size_t g : a.globals) for (uint32_t s : a.groups[g]) isGlobal[s] = true;
    struct Kind { uint32_t vertex = NOTHING; unsigned count = 0; bool global = false; };
    std::map<std::vector<uint32_t>, Kind> kinds;  // vertex shaders that give the same values and need the same resources
    std::map<std::vector<uint32_t>, std::map<int, unsigned>> seen;  // resources -> input of the pixel shader -> times, in the game's list
    auto needs = [&](uint32_t v) { const PlanShader& p = all[v].p; return std::vector<uint32_t>{std::min<uint32_t>(p.cbs, 16), rules ? tablesOf(p, rules) : 0, rules ? flagsOf(p, rules) : 0, a.square ? p.samplers : 0u, (uint32_t)p.spaces, (uint32_t)(p.spaces >> 32)}; };
    for (uint32_t v = 0; v < all.size(); v++) {
        if (!all[v].usable || all[v].p.stage != SV || !all[v].position) continue;
        std::vector<uint32_t> k = needs(v);
        k.push_back((uint32_t)all[v].out);
        k.push_back((uint32_t)all[v].outMore);
        Kind& x = kinds[k];
        if (x.vertex == NOTHING || (isGlobal[v] && !x.global)) x.vertex = v;
        x.global |= isGlobal[v];
        x.count++;
    }
    size_t apart = 0;
    for (uint64_t pair : knownPairs) if (!together.count(pair)) { seen[needs((uint32_t)(pair >> 32))][all[(uint32_t)pair].in]++; apart++; }
    const size_t KINDS = 4;
    // The vertex shaders to use with `p`, one per kind of root signature. `not_`: a pair of the list to leave out, for checking.
    auto partners = [&](uint32_t p, const std::vector<uint32_t>* not_) {
        std::map<std::vector<uint32_t>, std::pair<std::array<unsigned, 4>, uint32_t>> best;
        for (auto& x : kinds) {
            if (!a.exact(all[x.second.vertex], all[p])) continue;
            std::vector<uint32_t> n(x.first.begin(), x.first.end() - 2);
            std::array<unsigned, 4> score = {0, 0, x.second.global, x.second.count};
            auto s = seen.find(n);
            if (s != seen.end()) for (auto& y : s->second) { if (y.first == all[p].in) score[0] += y.second; score[1] += y.second; }
            if (not_ && n == *not_) { score[0] -= std::min(score[0], 1u); score[1] -= std::min(score[1], 1u); }
            auto& b = best[n];
            if (score >= b.first) b = {score, x.second.vertex};
        }
        std::vector<std::pair<std::array<unsigned, 4>, uint32_t>> order;
        for (auto& x : best) order.push_back(x.second);
        std::sort(order.begin(), order.end(), [](auto& x, auto& y) { return x.first > y.first; });
        if (order.size() > KINDS) order.resize(KINDS);
        return order;
    };
    size_t guessed = 0, alonePixels = 0, lonely = 0;
    for (uint64_t pair : knownPairs) {
        if (together.count(pair)) continue;
        std::vector<uint32_t> n = needs((uint32_t)(pair >> 32));
        for (auto& x : partners((uint32_t)pair, &n)) if (needs(x.second) == n) { guessed++; break; }
    }
    size_t sliced = 0;
    std::vector<std::pair<uint32_t, uint32_t>> slices;  // the engine's vertex and geometry shaders that go together
    for (uint32_t e = 0; e < all.size(); e++) {
        if (!isGlobal[e] || !all[e].usable || all[e].p.stage != SG) continue;
        for (uint32_t v = 0; v < all.size(); v++)
            if (isGlobal[v] && all[v].usable && all[v].p.stage == SV && a.exact(all[v], all[e])) slices.push_back({v, e});
    }
    for (uint32_t p = 0; p < all.size(); p++) {
        if (p % 1000 == 0) progress(p, (unsigned)all.size());
        if (!all[p].usable || all[p].p.stage != SP || covered[p]) continue;
        auto list = partners(p, nullptr);
        (list.empty() ? lonely : alonePixels)++;
        for (auto& x : list) add({{x.second, NOTHING, NOTHING, p, NOTHING}}, false);
        // Those that light a volume, slice by slice, go after a geometry shader of the engine's (The Ascent).
        for (auto& x : slices) if (a.exact(all[x.second], all[p]) && add({{x.first, NOTHING, NOTHING, p, x.second}}, false)) sliced++;
    }
    size_t beforeAlone = items.size(), crossed = beforeAlone - beforeApart;
    for (uint32_t i = 0; i < all.size(); i++)
        if (all[i].usable && all[i].p.stage == SV && all[i].position) add({{i, NOTHING, NOTHING, NOTHING, NOTHING}}, false);
    size_t alone = items.size() - beforeAlone;

    // Second chance for the pixel shaders that nothing fits exactly. The First Descendant uses 83 of them, with only two vertex
    // shaders and one mesh shader (interface and Nanite). The names have to be there; the rest is left to DirectX, which
    // turns down at once what does not go together. They come last, and those turned down are not errors (see loose.txt).
    const size_t beforeLoose = items.size();
    size_t loosePixels = 0;
    {
        std::vector<bool> planned(all.size());
        for (const PlanItem& t : items) for (uint32_t s : t.s) if (s != NOTHING) planned[s] = true;
        std::map<std::vector<uint32_t>, Kind> meshes;
        for (uint32_t m = 0; rules && m < all.size(); m++) {
            if (!all[m].usable || all[m].p.stage != SH) continue;
            std::vector<uint32_t> k = needs(m);
            k.push_back((uint32_t)all[m].outMore);
            k.push_back((uint32_t)all[m].inMore);
            Kind& x = meshes[k];
            if (x.vertex == NOTHING || (isGlobal[m] && !x.global)) x.vertex = m;
            x.global |= isGlobal[m];
            x.count++;
        }
        struct Try { unsigned bad; bool global; unsigned count; uint32_t shader; };
        // How far a shader is from giving what the pixel shader reads; -1 if a name is missing.
        auto distance = [&](const Shader& from, const Shader& p) {
            int bad = 0;
            if (a.square && from.p.stage == SH && !a.meshFits(from, p)) return -1;
            for (auto& x : a.details[p.inMore]) {
                int best = -1;
                for (int list : {from.outMore, from.p.stage == SH ? from.inMore : -1}) if (list >= 0)
                    for (auto& y : a.details[list]) {
                        if (std::get<0>(x.first) != std::get<0>(y.first) || std::get<1>(x.first) != std::get<1>(y.first)) continue;
                        const int d = (from.p.stage != SH && std::get<2>(x.first) != std::get<2>(y.first)) + (x.second.first != y.second.first) + ((x.second.second & ~y.second.second) != 0);
                        best = best < 0 ? d : std::min(best, d);
                    }
                if (best < 0) { if (std::get<0>(x.first).compare(0, 3, "sv_")) return -1; best = 1; }
                bad += best;
            }
            return bad;
        };
        std::map<int, std::vector<std::vector<Try>>> memory;  // by what the pixel shader reads: for each kind of root signature, whom to try
        auto whom = [&](uint32_t p) -> const std::vector<std::vector<Try>>& {
            auto made = memory.emplace(all[p].inMore, std::vector<std::vector<Try>>());
            if (!made.second) return made.first->second;
            for (auto* from : {&kinds, &meshes}) {
                std::map<std::vector<uint32_t>, std::vector<Try>> by;
                for (auto& x : *from) {
                    const int d = distance(all[x.second.vertex], all[p]);
                    if (d >= 0) by[std::vector<uint32_t>(x.first.begin(), x.first.end() - 2)].push_back({(unsigned)d, x.second.global, x.second.count, x.second.vertex});
                }
                auto better = [](const Try& x, const Try& y) { return std::make_tuple(x.bad, !x.global, ~x.count) < std::make_tuple(y.bad, !y.global, ~y.count); };
                std::vector<std::vector<Try>> order;
                for (auto& x : by) { std::sort(x.second.begin(), x.second.end(), better); if (x.second.size() > 4) x.second.resize(4); order.push_back(x.second); }
                std::sort(order.begin(), order.end(), [&](auto& x, auto& y) { return better(x[0], y[0]); });
                if (order.size() > 3) order.resize(3);
                made.first->second.insert(made.first->second.end(), order.begin(), order.end());
            }
            return made.first->second;
        };
        for (uint32_t p = 0; p < all.size(); p++) {
            if (!all[p].usable || all[p].p.stage != SP || planned[p]) continue;
            auto& list = whom(p);
            loosePixels += !list.empty();
            for (auto& same : list) {
                PlanItem t{{NOTHING, NOTHING, NOTHING, p, NOTHING}};
                t.s[all[same[0].shader].p.stage == SH ? SH : SV] = same[0].shader;
                for (size_t k = 1; k < same.size() && k < 4; k++) t.spare[k - 1] = same[k].shader;
                add(t, true);
            }
        }
    }
    const size_t loose = items.size() - beforeLoose;
    if (a.square) if (File sig{openFile(out / "signatures.txt", "wb")}; sig.f) {  // to check the rule above against what DirectX turned down
        for (auto& x : a.notes) fprintf(sig.f, "S %s\n", x.c_str());
        for (size_t i = 0; i < a.details.size(); i++) {
            fprintf(sig.f, "L %zu", i);
            for (auto& x : a.details[i]) fprintf(sig.f, " %s%u:%u:%x:%u", std::get<0>(x.first).c_str(), std::get<1>(x.first), std::get<2>(x.first), x.second.second, x.second.first);
            fputc('\n', sig.f);
        }
        for (size_t i = 0; i < all.size(); i++)
            if (all[i].p.stage == SH || all[i].p.stage == SP) fprintf(sig.f, "%c %zu %d %d\n", all[i].p.stage == SH ? 'M' : 'P', i, all[i].outMore, all[i].inMore);
    }
    if (File last{openFile(out / "loose.txt", "wb")}; last.f) fprintf(last.f, "%zu\n", beforeLoose);

    std::vector<bool> used(all.size());
    for (const PlanItem& t : items) for (uint32_t s : t.s) if (s != NOTHING) used[s] = true;
    unsigned stages[16] = {}, unused[16] = {};
    for (size_t i = 0; i < all.size(); i++) { stages[all[i].p.stage & 15]++; if (!used[i]) unused[all[i].p.stage & 15]++; }

    FILE* f = report.f;
    static const char* names[] = {"vertex", "hull", "domain", "pixel", "geometry", "compute"};
    fprintf(f, "\nDXIL %u, DXBC %u, not read %u, without resource counts %u, with NVIDIA extensions %u, with unknown ones %u\n"
               "Most used by one shader: %u constant buffers, %u samplers, %u textures, %u UAVs\n\nstage      shaders   left out of the plan\n",
            a.dxil, a.sm5, a.unread, a.noCounts, a.nvidia, a.vendor, a.most[0], a.most[1], a.most[2], a.most[3]);
    for (int i = 0; i < 16; i++) if (stages[i]) fprintf(f, "%-9s %8u %8u\n", rules && (i == 1 || i == 2) ? i == 1 ? "mesh" : "amplif." : i < 6 ? names[i] : "other", stages[i], unused[i]);
    fprintf(f, "\nGame's own list: %zu usable (%zu compute, %zu vertex+pixel, %zu vertex only, %zu tessellation or geometry), %zu not usable\n"
               "Check of the pairing method on its vertex+pixel pairs:\n  in the same group %zu (%.1f%%)\n  predicted         %zu (%.1f%%)\n",
            knownCount, known.compute.size(), knownPairs.size(), vertexOnly, special, missing + known.other,
            together.size(), pct(together.size(), knownPairs.size()), predicted.size(), pct(predicted.size(), knownPairs.size()));
    fprintf(f, "\nKinds of shaders (stage, flags: 1 diagnostic buffer, 2 and 4 bindless, 16 root constants; letters of their extra data):\n");
    for (auto& x : a.kinds) fprintf(f, "  %8u  %s\n", x.second, x.first.c_str());
    fprintf(f, "\nRoot signatures: %zu, with the rules of Unreal %s\n", a.square ? further.size() : rootIds.size(), a.square ? "5.1, as Square Enix changed them (some counted more than once)" : rulesName(rules));
    fprintf(f, "\nPlan: %zu new pipelines\n  compute %zu\n  vertex+pixel %zu\n  %s %zu\n  geometry %zu\n  vertex only %zu\n",
            items.size() - knownCount, computeCount, beforeApart - knownCount - computeCount - tess - geo - mesh, rules ? "mesh" : "tessellation", rules ? mesh : tess, geo, alone);

    fprintf(f, "  pixel shaders with a vertex shader of another group %zu (%zu shaders; %zu without any that fits)\n", crossed, alonePixels, lonely);
    fprintf(f, "  second chance for the rest %zu (%zu shaders)\n", loose, loosePixels);
    fprintf(f, "  pixel shaders after a geometry shader of the engine's %zu (%zu pairs to try)\n", sliced, slices.size());
    if (apart) fprintf(f, "\nPairs of the game's list across groups: %zu; their root signature is among those tried for %zu (%.1f%%)\n", apart, guessed, pct(guessed, apart));

    File bin{openFile(out / "plan.bin", "wb")};
    if (!bin.f) { result.error = "Cannot write to the work folder"; return result; }
    if (listOnly && knownCount >= 100) {
        fprintf(f, "\nOnly the game's own list, as chosen: %zu of %zu pipelines\n", knownCount, items.size());
        items.resize(knownCount);
        result.listed = true;
    }
    PlanHeader head = {PLAN_MAGIC, (uint32_t)paks.size(), (uint32_t)all.size(), (uint32_t)knownCount, (uint32_t)items.size(), (rawKey ? 1u : 0u) | (a.renumbered > a.all.size() / 10 && !a.square ? 2u : 0u), rules, {}};
    if (rawKey) memcpy(head.key, rawKey, 32);
    bool ok = fwrite(&head, sizeof head, 1, bin.f) == 1;
    for (auto& p : paks) {
        auto s = p.u8string();
        uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin.f) == 1 && fwrite(s.data(), 1, n, bin.f) == n;
    }
    for (const Shader& s : all) ok &= fwrite(&s.p, sizeof s.p, 1, bin.f) == 1;
    ok &= items.empty() || fwrite(items.data(), sizeof(PlanItem), items.size(), bin.f) == items.size();
    std::error_code gone;
    fs::remove(out / "rays.bin", gone);
    if (raysKnown(rules) && !a.square) {  // ray tracing shaders, for unreal_rays.h: first the engine's
        std::set<uint32_t> engine;
        for (size_t g : a.globals) engine.insert(a.groups[g].begin(), a.groups[g].end());
        std::vector<uint32_t> rays;
        for (int pass = 1; pass >= 0; pass--)
            for (uint32_t i = 0; i < all.size(); i++)
                if (all[i].usable && all[i].p.stage >= 6 && all[i].p.stage <= 9 && all[i].hash.size() >= 8 && (int)engine.count(i) == pass) {
                    uint32_t h[2];
                    memcpy(h, all[i].hash.data(), 8);
                    rays.insert(rays.end(), {i, (uint32_t)pass, h[0], h[1]});
                }
        uint32_t n = (uint32_t)(rays.size() / 4);
        File r{n ? openFile(out / "rays.bin", "wb") : nullptr};
        if (r.f) ok &= fwrite(&n, 4, 1, r.f) == 1 && fwrite(rays.data(), 16, n, r.f) == n;
        fprintf(f, "\nRay tracing shaders: %u, %zu of them the engine's\n", n, (size_t)std::count_if(rays.begin(), rays.end(), [&, k = 0u](uint32_t v) mutable { return k++ % 4 == 1 && v; }));
    }
    if (!ok) { result.error = "Disk full: cannot save the plan"; return result; }
    result.shaders = (unsigned)(ring ? all.size() - a.unread : all.size());
    result.known = (unsigned)knownCount;
    result.fresh = (unsigned)(items.size() - knownCount);
    return result;
}

// DirectX 11: every distinct shader of the game, as the pack worker.h compiles (repeated [u32 size][DXBC]).
// There is nothing to combine: that driver cache only looks at the shader.
inline Plan extract11(const fs::path& paksDir, const fs::path& pack, const Progress& progress, const uint8_t* rawKey = nullptr) {
    Plan result;
    aes::Key key;
    if (rawKey) key.load(rawKey);
    struct File { FILE* f; ~File() { if (f) fclose(f); } } out{openFile(pack, "wb")};
    if (!out.f) { result.error = "Cannot write to the work folder"; return result; }
    std::unordered_set<std::string> seen;
    bool dxil = false, ok = true;
    std::string unknown;
    auto take = [&](const Bytes& b) {
        Body d = body(b);
        if (!d.code) return;
        uint32_t size = dxbc::u32(d.code + 24);  // the container alone
        if (dxbc::stage(d.code, size) == dxbc::NONE) { dxil = true; return; }
        if (!dxbc::intact(d.code, size) || !seen.insert(std::string((const char*)d.code + 4, 16)).second) return;
        ok &= fwrite(&size, 4, 1, out.f) == 1 && fwrite(d.code, 1, size, out.f) == size;
    };
    const Newest newer(paksDir, rawKey ? &key : nullptr);
    for (const fs::path& x : pakFiles(paksDir)) {
        try {
            Pak p;
            p.key = rawKey ? &key : nullptr;
            p.open(x);
            for (const Entry& e : p.files) {
                if (!ends(lower(e.name), ".ushaderbytecode") || newer.old(x, p, e)) continue;
                if ((e.encrypted && !rawKey) || isSM6(e.name)) { dxil |= isSM6(e.name); continue; }
                Library from(p, e, pack.parent_path(), "library_0.bin", progress);
                ShaderLib lib;
                auto get = [&](uint64_t at, uint64_t n) { return from.get(at, n); };
                try { lib.open(from.size, get); } catch (std::runtime_error&) {
                    lib = ShaderLib();
                    if (!openOld(lib, from.size, get, [](const ShaderLib::Code& c, Bytes b) { return unpack(c.size, c.plain, b) && body(b).code; })) {
                        // Not known: its beginning is kept, to learn it.
                        File copy{openFile(pack.parent_path() / "library_unknown.bin", "wb")};
                        Bytes b = from.get(0, std::min<uint64_t>(from.size, 32u << 20));
                        if (copy.f) fwrite(b.data(), 1, b.size(), copy.f);
                        unknown = e.name;
                        continue;
                    }
                }
                for (size_t i = 0; i < lib.shaders.size(); i++) {
                    if (i % 500 == 0) progress((unsigned)i, (unsigned)lib.shaders.size());
                    const ShaderLib::Code& c = lib.shaders[i];
                    if (c.size > 64u << 20 || c.plain > 64u << 20) continue;
                    Bytes b = from.get(lib.codeAt + c.offset, c.size);
                    if (!unpack(c.size, c.plain, b)) continue;
                    take(b);
                }
            }
        } catch (std::runtime_error&) {}  // not readable: the others may be
    }
    if (seen.empty() && !dxil && unknown.empty() && containers(paksDir).empty()) try {  // every material has its own
        std::vector<fs::path> paks = pakFiles(paksDir);
        Loose loose;
        inlineShaders(paks, pack.parent_path(), 900, rawKey ? &key : nullptr, progress, loose);
        for (int k = 0; k < 2; k++) {
            if (loose.part[k].codes.empty()) continue;
            fs::path file = pack.parent_path() / ("library_" + std::to_string(900 + k) + ".bin");
            {
                Pak none;
                Entry e;
                e.method = 1;
                e.plain = fs::file_size(file);
                Library from(none, e, file);
                ShaderLib lib;
                auto get = [&](uint64_t at, uint64_t n) { return from.get(at, n); };
                lib.open(from.size, get);
                for (const ShaderLib::Code& c : lib.shaders) { Bytes b = get(lib.codeAt + c.offset, c.size); if (unpack(c.size, c.plain, b)) take(b); }
            }
            std::error_code ec;
            fs::remove(file, ec);
        }
    } catch (std::runtime_error& x) { result.error = x.what(); return result; }
    // Unreal 5 may keep them in .utoc and .ucas files. The groups of a library can be in another container.
    std::vector<std::unique_ptr<Toc>> tocs;
    std::unordered_map<std::string, std::pair<Toc*, const Toc::Chunk*>> chunks;
    for (const fs::path& x : containers(paksDir)) {
        auto t = std::make_unique<Toc>();
        try { t->key = rawKey ? &key : nullptr; t->open(x); } catch (std::runtime_error&) { continue; }
        for (const Toc::Chunk& c : t->chunks) if (c.id[11] == Toc::GROUP) chunks[c.id] = {t.get(), &c};
        tocs.push_back(std::move(t));
    }
    std::unordered_map<std::string, const Toc::Chunk*> newest;
    for (auto& t : tocs) for (const Toc::Chunk& c : t->chunks) if (c.id[11] == Toc::LIBRARY) newest[c.id] = &c;
    for (auto& t : tocs) for (const Toc::Chunk& c : t->chunks) {
        if (c.id[11] != Toc::LIBRARY || newest[c.id] != &c) continue;
        IoLib lib;
        try { lib.open(t->get(c)); } catch (std::runtime_error&) { continue; }
        for (size_t i = 0; i < lib.groups.size(); i++) {
            if (i % 100 == 0) progress((unsigned)i, (unsigned)lib.groups.size());
            const IoLib::Group& g = lib.groups[i];
            auto at = chunks.find(g.id);
            if (at == chunks.end() || g.size > 64u << 20 || g.plain > 64u << 20) continue;
            try {
                Bytes b = at->second.first->get(*at->second.second);
                if (b.size() != g.size || !unpack(g.size, g.plain, b)) continue;
                for (uint32_t k = 0; k < g.count; k++) {
                    const IoLib::Code& s = lib.shaders[lib.index[g.first + k]];
                    if (s.size) take(Bytes(b.begin() + s.at, b.begin() + s.at + s.size));
                }
            } catch (std::runtime_error&) {}
        }
    }
    result.shaders = result.fresh = (unsigned)seen.size();
    if (!ok) result.error = "Disk full: cannot save the shaders";
    else if (seen.empty()) result.error = dxil ? "This game only has DirectX 12 shaders: choose DirectX 12" : !unknown.empty() ? "Unknown shader library: send library_unknown.bin, in the work folder" : "No readable shader library";
    return result;
}
}  // namespace unreal
