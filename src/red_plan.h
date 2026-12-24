// REDengine 4 (Cyberpunk 2077), DirectX 12. The game keeps its shaders unpacked in two files of its `engine` folder:
//   shader_final.cache        the materials: [u64 id][u64][u32 size][DXBC] ..., then a table of techniques
//   staticshader_final.cache  everything else: a table, then [u64 id][u32 size][DXBC] ...
// The tables say which vertex and pixel shaders go together: the two ids are next to each other (0 = no pixel shader).
// They are looked for by value instead of reading every field, so that an update that adds fields changes nothing here.
// The whole game uses one root signature for graphics and another for compute: see `Gpu::redRoot` in worker12.h.
#pragma once
#include <fstream>
#include <set>
#include <unordered_map>
#include "unreal_plan.h"

namespace redengine {
using namespace unreal;
struct File { FILE* f; ~File() { if (f) fclose(f); } };
static const unsigned RULES = 100;  // in PlanHeader::rules, instead of one of Unreal's

inline Plan plan(const fs::path& engine, const fs::path& out, const Progress& progress) {
    Plan result;
    static const struct { const char* name; unsigned lead; } files[] = {{"shader_final.cache", 20}, {"staticshader_final.cache", 12}};
    std::vector<fs::path> paks;
    std::vector<PlanShader> all;
    std::vector<PlanItem> items;
    unsigned stages[7] = {}, odd = 0, pairs = 0, alone = 0, compute = 0, unused[7] = {};
    for (unsigned k = 0; k < 2; k++) {
        progress(k, 2);
        fs::path file = engine / files[k].name;
        std::error_code ec;
        uint64_t size = fs::file_size(file, ec);
        std::ifstream f(file, std::ios::binary);
        if (ec || !f || size > 2000000000ull) { result.error = std::string("Cannot read ") + files[k].name; return result; }
        Bytes d((size_t)size);
        if (size && !f.read((char*)d.data(), (std::streamsize)size)) { result.error = std::string("Cannot read ") + files[k].name; return result; }
        paks.push_back(file);

        // The shaders. What is between them is the tables (and, in the second file, ray tracing shaders).
        std::unordered_map<uint64_t, uint32_t> vertex, pixel;
        std::vector<std::pair<size_t, size_t>> tables;
        size_t end = 0, first = all.size();
        for (size_t i = 0; i + 32 <= d.size();) {
            const uint8_t* at = (const uint8_t*)memchr(&d[i], 'D', d.size() - 31 - i);
            if (!at) break;
            i = at - d.data();
            uint32_t n = i + 32 <= d.size() ? dxbc::u32(at + 24) : 0;
            if (memcmp(at, "DXBC", 4) || i < files[k].lead || dxbc::u32(at + 20) != 1 || n < 32 || n > d.size() - i) { i++; continue; }
            if (dxbc::u32(at - 4) != n) {  // ray tracing shaders come inside something else
                uint32_t size = 0;
                const uint8_t* c = dxbc::chunk(at, n, "DXIL", &size);
                if (c && size >= 4 && dxbc::u32(c) >> 16 == 6) { stages[6]++; i += n; } else i++;
                continue;
            }
            if (i - files[k].lead > end) tables.push_back({end, i - files[k].lead});
            uint32_t len = 0;
            const uint8_t* code = dxbc::chunk(at, n, "DXIL", &len);
            static const uint8_t stageOf[6] = {SP, SV, SG, SH, SD, SC};
            uint32_t kind = code && len >= 4 ? dxbc::u32(code) >> 16 : 99;
            stages[std::min<uint32_t>(kind, 6)]++;
            uint64_t id;
            memcpy(&id, at - files[k].lead, 8);
            if (kind == 0 || kind == 1 || kind == 5) {
                PlanShader s = {};
                s.at = i; s.size = s.plain = n; s.pak = (uint8_t)k; s.stage = stageOf[kind];
                if (kind == 0) pixel.emplace(id, (uint32_t)all.size());
                if (kind == 1) vertex.emplace(id, (uint32_t)all.size());
                all.push_back(s);
            } else if (kind != 6) odd++;
            i = end = i + n;
        }
        if (end < d.size()) tables.push_back({end, d.size()});
        if (all.size() == first) { result.error = std::string(files[k].name) + " is not as expected: the game may have changed it"; return result; }

        std::set<std::pair<uint32_t, uint32_t>> seen;
        std::vector<bool> used(all.size());
        for (auto& t : tables)
            for (size_t i = t.first; i + 16 <= t.second; i++) {
                uint64_t a, b;
                memcpy(&a, &d[i], 8);
                auto v = vertex.find(a);
                if (v == vertex.end()) continue;
                memcpy(&b, &d[i + 8], 8);
                auto p = pixel.find(b);
                if (b && p == pixel.end()) continue;
                uint32_t second = b ? p->second : NOTHING;
                if (!seen.insert({v->second, second}).second) continue;
                PlanItem x = {{v->second, NOTHING, NOTHING, second, NOTHING}};
                items.push_back(x);
                used[v->second] = true;
                if (b) { used[second] = true; pairs++; } else alone++;
            }
        for (uint32_t i = (uint32_t)first; i < all.size(); i++)
            if (all[i].stage == SC) { PlanItem x = {{i, NOTHING, NOTHING, NOTHING, NOTHING}}; items.push_back(x); compute++; used[i] = true; }
        for (size_t i = first; i < all.size(); i++) if (!used[i]) unused[all[i].stage]++;
    }
    progress(2, 2);
    if (items.empty()) { result.error = "No pipelines found: the game may have changed its files"; return result; }

    if (File f{openFile(out / "plan.txt", "wb")}; f.f) {
        fprintf(f.f, "REDengine 4\n\nShaders\n  vertex      %u (%u without a technique)\n  pixel       %u (%u without a technique)\n  compute     %u\n"
                     "  ray tracing %u (not compiled)\n  other       %u\n\nPlan: %zu pipelines\n  vertex+pixel %u\n  vertex only  %u\n  compute      %u\n",
                stages[1], unused[SV], stages[0], unused[SP], stages[5], stages[6] - std::min(odd, stages[6]), odd, items.size(), pairs, alone, compute);
    }
    File bin{openFile(out / "plan.bin", "wb")};
    if (!bin.f) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {PLAN_MAGIC, (uint32_t)paks.size(), (uint32_t)all.size(), 0, (uint32_t)items.size(), 0, RULES, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin.f) == 1;
    for (auto& p : paks) {
        auto s = p.u8string();
        uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin.f) == 1 && fwrite(s.data(), 1, n, bin.f) == n;
    }
    ok &= fwrite(all.data(), sizeof(PlanShader), all.size(), bin.f) == all.size();
    ok &= fwrite(items.data(), sizeof(PlanItem), items.size(), bin.f) == items.size();
    if (!ok) { result.error = "Disk full: cannot save the plan"; return result; }
    result.shaders = (unsigned)all.size();
    result.fresh = (unsigned)items.size();
    return result;
}
}  // namespace redengine
