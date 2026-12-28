// Halo Infinite (Slipspace engine, DirectX 12). Its shaders are DXIL in the tags of the group "shbc" of
// deploy\pc\globals\common-rtx-new.module: "mohd" version 53, a table of 0x58 bytes for each tag, blocks of 20 bytes,
// the data after them at a multiple of 4 KB, compressed with Kraken. Only read.
// Easy Anti-Cheat: no recorder and nothing of ours in its folder, ever. Its root signatures are not in its files (only the
// one of its few shaders in the executable), so they are found by trying them against what the game left in the cache.
#pragma once
#include "dxbc.h"
#include "oodle.h"
#include "stingray_plan.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace halo {
namespace fs = std::filesystem;
using namespace unityplan;
static const unsigned OURS = 402;  // PlanHeader::rules

// ---- root signatures as text, one per line, so that new ones can be tried without a new app:
//   v11 flags=1 | cbv b=0 sp=0 | table srv:65536:0:1 uav:65536:0:1 smp:256:0:1 | static b=0 sp=0 filter=21 u=3 v=3 w=3
// Parameters after "|": cbv, srv, uav (b= sp= vis=), const (b= sp= n=), table (type:count:first:space[:flags[:offset, a = append]]),
// static (b= sp= filter= u= v= w= aniso= cmp= border= minlod= maxlod= bias= vis=; minlod "min" is the smallest float, maxlod "max").
struct Range { int type = 0; uint32_t count = 0, first = 0, space = 0, flags = 0, offset = 0; };  // type: 0 srv, 1 uav, 2 cbv, 3 sampler
struct Param { int kind = 0; uint32_t reg = 0, space = 0, count = 0, flags = 0, vis = 0; std::vector<Range> ranges; };  // kind: 0 table, 1 const, 2 cbv, 3 srv, 4 uav
struct Fixed { uint32_t filter = 21, u = 3, v = 3, w = 3, aniso = 1, cmp = 1, border = 0, reg = 0, space = 0, vis = 0; float bias = 0, minlod = 0, maxlod = 3.402823466e+38f; };
struct Shape { int version = 11; uint32_t flags = 1; std::vector<Param> params; std::vector<Fixed> fixed; std::string text; bool ok = false; };

inline Shape parse(const std::string& line) {
    Shape s;
    s.text = line;
    size_t at = 0;
    int part = 0;
    while (at <= line.size()) {
        size_t end = line.find('|', at);
        if (end == std::string::npos) end = line.size();
        std::vector<std::string> w;
        for (size_t i = at; i < end;) {
            while (i < end && line[i] == ' ') i++;
            size_t j = i;
            while (j < end && line[j] != ' ') j++;
            if (j > i) w.push_back(line.substr(i, j - i));
            i = j;
        }
        at = end + 1;
        if (w.empty()) { if (end == line.size()) break; continue; }
        auto value = [&](const std::string& key, uint32_t def) -> uint32_t {
            for (auto& x : w) if (x.size() > key.size() && !x.compare(0, key.size() + 1, key + "=")) return (uint32_t)strtoul(x.c_str() + key.size() + 1, nullptr, 0);
            return def;
        };
        auto real = [&](const std::string& key, float def) -> float {
            for (auto& x : w) if (x.size() > key.size() && !x.compare(0, key.size() + 1, key + "=")) {
                const std::string v = x.substr(key.size() + 1);
                return v == "min" ? 1.175494351e-38f : v == "max" ? 3.402823466e+38f : (float)atof(v.c_str());
            }
            return def;
        };
        if (part++ == 0) { s.version = w[0] == "v10" ? 10 : 11; s.flags = value("flags", 1); if (end == line.size()) break; continue; }
        const std::string& k = w[0];
        if (k == "static") {
            Fixed f;
            f.reg = value("b", 0); f.space = value("sp", 0); f.filter = value("filter", 21); f.u = value("u", 3); f.v = value("v", f.u); f.w = value("w", f.u);
            f.aniso = value("aniso", 1); f.cmp = value("cmp", 1); f.border = value("border", 0); f.vis = value("vis", 0);
            f.minlod = real("minlod", 0); f.maxlod = real("maxlod", 3.402823466e+38f); f.bias = real("bias", 0);
            s.fixed.push_back(f);
        } else {
            Param p;
            p.vis = value("vis", 0);
            if (k == "table") {
                for (size_t i = 1; i < w.size(); i++) {
                    if (w[i].find(':') == std::string::npos) continue;
                    Range r;
                    const std::string t = w[i].substr(0, w[i].find(':'));
                    r.type = t == "srv" ? 0 : t == "uav" ? 1 : t == "cbv" ? 2 : t == "smp" ? 3 : -1;
                    if (r.type < 0) return s;
                    std::vector<std::string> f;
                    for (size_t a = 0, b; a <= w[i].size(); a = b + 1) { b = w[i].find(':', a); if (b == std::string::npos) b = w[i].size(); f.push_back(w[i].substr(a, b - a)); }
                    if (f.size() < 4) return s;
                    r.count = (uint32_t)strtoul(f[1].c_str(), nullptr, 0); r.first = (uint32_t)strtoul(f[2].c_str(), nullptr, 0); r.space = (uint32_t)strtoul(f[3].c_str(), nullptr, 0);
                    r.flags = f.size() > 4 ? (uint32_t)strtoul(f[4].c_str(), nullptr, 0) : 0;
                    r.offset = f.size() > 5 ? (f[5] == "a" ? 0xffffffffu : (uint32_t)strtoul(f[5].c_str(), nullptr, 0)) : 0;
                    p.ranges.push_back(r);
                }
                if (p.ranges.empty()) return s;
            } else {
                p.kind = k == "const" ? 1 : k == "cbv" ? 2 : k == "srv" ? 3 : k == "uav" ? 4 : -1;
                if (p.kind < 0) return s;
                p.reg = value("b", 0); p.space = value("sp", 0); p.count = value("n", 1); p.flags = value("f", 0);
            }
            s.params.push_back(p);
        }
        if (end == line.size()) break;
    }
    s.ok = !s.params.empty();
    return s;
}

// The one of the shaders in HaloInfinite.exe, as it is (version 1.1). The first to try.
static const char* const TRIES[] = {
    "v11 flags=1 | cbv b=0 | table srv:65536:0:1 srv:65536:0:2 uav:65536:0:1 uav:65536:0:2 srv:65536:0:9 srv:65536:0:10 uav:65536:0:9 uav:65536:0:10 | table smp:256:2:1"
    " | static b=0 filter=21 u=3 minlod=min | static b=1 filter=21 u=4 minlod=min",
    "v10 flags=1 | cbv b=0 | table srv:65536:0:1 srv:65536:0:2 uav:65536:0:1 uav:65536:0:2 srv:65536:0:9 srv:65536:0:10 uav:65536:0:9 uav:65536:0:10 | table smp:256:2:1"
    " | static b=0 filter=21 u=3 minlod=min | static b=1 filter=21 u=4 minlod=min",
};

// Which root signature to use: the first line of "halo_roots.txt" in the work folder (the one Check found), else the first above.
inline std::vector<std::string> tries(const std::wstring& folder) {
    std::vector<std::string> out;
    if (FILE* f = _wfopen((folder + L"halo_roots.txt").c_str(), L"rb")) {
        char line[8192];
        while (fgets(line, sizeof line, f)) {
            std::string l(line);
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
            if (!l.empty() && l[0] != '#') out.push_back(l);
        }
        fclose(f);
    }
    if (out.empty()) for (auto t : TRIES) out.push_back(t);
    return out;
}

// ---- the shaders
inline uint64_t u64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
inline unreal::Plan plan(const fs::path& game, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    std::vector<fs::path> modules;
    std::error_code ec;
    const fs::path main = game / "deploy" / "pc" / "globals" / "common-rtx-new.module";
    if (fs::exists(main, ec)) modules.push_back(main);
    else for (fs::recursive_directory_iterator it(game / "deploy" / "pc", fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".module") modules.push_back(it->path());
    if (modules.empty()) { result.error = "Its .module files were not found"; return result; }
    const fs::path pack = work / "shaders.bin";
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::vector<PlanShader> shaders;
    std::vector<stingray::Links> takes, gives;
    std::vector<std::string> patches;
    std::set<std::array<uint8_t, 16>> seen;
    std::vector<uint32_t> of[6];
    uint64_t at = 0;
    unsigned tags = 0, unread = 0, copies = 0, strange = 0;
    for (size_t mi = 0; mi < modules.size(); mi++) {
        FILE* f = _wfopen(modules[mi].c_str(), L"rb");
        if (!f) { unread++; continue; }
        _fseeki64(f, 0, SEEK_END);
        const uint64_t fileSize = _ftelli64(f);
        std::vector<uint8_t> h(0x50);
        _fseeki64(f, 0, SEEK_SET);
        if (fread(h.data(), 1, 0x50, f) != 0x50 || memcmp(h.data(), "mohd", 4)) { fclose(f); unread++; continue; }
        const uint32_t files = dxbc::u32(&h[0x10]), strings = dxbc::u32(&h[0x24]), resources = dxbc::u32(&h[0x28]), blocks = dxbc::u32(&h[0x2c]);
        const uint64_t tableSize = 0x50 + 0x58ull * files + strings + 4ull * resources + 20ull * blocks;
        if (tableSize > (256u << 20)) { fclose(f); unread++; continue; }
        std::vector<uint8_t> t((size_t)tableSize);
        _fseeki64(f, 0, SEEK_SET);
        if (fread(t.data(), 1, t.size(), f) != t.size()) { fclose(f); unread++; continue; }
        const uint8_t* B = &t[0x50 + 0x58ull * files + strings + 4ull * resources];
        const uint64_t data = (tableSize + 0xfff) & ~0xfffull;
        for (uint32_t i = 0; i < files; i++) {
            if (i % 256 == 0) progress((unsigned)(mi * 1000 / modules.size() + i * 1000ull / files / modules.size()), 1000);
            const uint8_t* e = &t[0x50 + 0x58ull * i];
            if (memcmp(e + 12, "cbhs", 4)) continue;  // "shbc", backwards
            tags++;
            const uint16_t n = e[2] | e[3] << 8;
            const int32_t first = (int32_t)dxbc::u32(e + 4);
            const uint64_t off = u64(e + 16) & 0xffffffffffffull;
            const uint32_t cs = dxbc::u32(e + 24), ps = dxbc::u32(e + 28);
            if (!ps || ps > (256u << 20)) continue;
            std::vector<uint8_t> plain;
            bool ok = true;
            auto take = [&](uint64_t from, uint32_t csz, uint32_t dsz, bool comp) {
                if (!ok) return;
                if (from + csz > fileSize) { ok = false; return; }
                std::vector<uint8_t> in(csz);
                _fseeki64(f, from, SEEK_SET);
                if (fread(in.data(), 1, csz, f) != csz) { ok = false; return; }
                const size_t was = plain.size();
                plain.resize(was + dsz);
                if (!comp) { memcpy(&plain[was], in.data(), std::min(csz, dsz)); return; }
                try { ok = oodle::unpack(in.data(), csz, &plain[was], dsz); } catch (...) { ok = false; }
            };
            if (n == 0) take(data + off, cs, ps, cs != ps);
            else for (uint32_t k = 0; k < n && first >= 0 && (uint64_t)first + k < blocks; k++) {
                const uint8_t* b = B + 20ull * (first + k);
                take(data + off + dxbc::u32(b), dxbc::u32(b + 4), dxbc::u32(b + 12), dxbc::u32(b + 16) != 0);
            }
            if (!ok) { unread++; continue; }
            for (size_t p = 0; p + 36 <= plain.size();) {
                const uint8_t* q = (const uint8_t*)memchr(&plain[p], 'D', plain.size() - 35 - p);
                if (!q) break;
                p = q - plain.data();
                const uint32_t size = !memcmp(q, "DXBC", 4) && dxbc::u32(q + 20) == 1 ? dxbc::u32(q + 24) : 0;
                if (size < 32 || size > plain.size() - p || dxbc::u32(q + 28) > 64) { p++; continue; }
                p += size;
                copies++;
                std::array<uint8_t, 16> digest;
                memcpy(digest.data(), q + 4, 16);
                if (seen.count(digest)) continue;
                uint32_t il = 0;
                const uint8_t* code = dxbc::chunk(q, size, "DXIL", &il);
                const int kind = code && il >= 4 ? (int)(dxbc::u32(code) >> 16) : -1;  // 0 pixel, 1 vertex, 2 geometry, 3 hull, 4 domain, 5 compute
                if (kind < 0 || kind > 5) { strange++; continue; }
                seen.insert(digest);
                static const uint8_t stages[6] = {SP, SV, SG, SH, SD, SC};
                PlanShader s = {};
                s.at = at + 4;
                s.size = s.plain = size;
                s.stage = stages[kind];
                of[s.stage].push_back((uint32_t)shaders.size());
                shaders.push_back(s);
                takes.push_back(stingray::joints(q, size, true));
                gives.push_back(stingray::joints(q, size, false));
                patches.push_back(stingray::patch(q, size));
                out.write((const char*)&size, 4);
                out.write((const char*)q, size);
                at += 4 + (uint64_t)size;
            }
        }
        fclose(f);
    }
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }
    if (shaders.empty()) { result.error = "No shaders in its files"; return result; }
    char intro[512];
    snprintf(intro, sizeof intro, "Halo Infinite, DirectX 12\n%zu module(s), %u shader tags (%u not read)\n%u shaders: %zu different, %.0f MB; %u of another kind\n\nstage      shaders   left out of the plan\n",
             modules.size(), tags, unread, copies, shaders.size(), at / 1048576.0, strange);
    return stingray::finish(work, pack, game / "game" / "HaloInfinite.exe", OURS, intro, shaders, takes, gives, patches, of, seen);
}
}  // namespace halo
