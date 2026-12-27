// The plan of a game made with NetEase's Messiah engine (Where Winds Meet), DirectX 12. Its shaders are in
// LocalData\Cache\LocalShaders\dx12\<kind>.cache, which the game itself writes when it starts: a count; for each shader, 16
// bytes that name it and the size of its block; then the blocks: "ZZZ4", the size once unpacked, and LZ4.
// Nearly every pipeline uses one root signature (19,565 of the 19,574 of a recording), so any partner that fits will do.
// Its own list of pipelines is encrypted and is left alone. Only reads files.
#pragma once
#include "unity_plan.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace messiah {
namespace fs = std::filesystem;
static const unsigned RULES = 201;  // PlanHeader::rules
using namespace unityplan;  // Links, and Unreal's numbers for the stages
static const unsigned OURS = RULES;

// The same as for Unity, with what shader model 6 leaves without a register (made on the way) left out.
inline bool follows(const Links& from, const Links& to) {
    for (const Link& t : to) {
        if (t.reg == 0xffffffffu || t.name == "SV_ISFRONTFACE" || t.name == "SV_PRIMITIVEID" || t.name == "SV_SAMPLEINDEX" || t.name == "SV_COVERAGE") continue;
        bool found = false;
        for (const Link& f : from) if (f.name == t.name && f.index == t.index) { found = f.reg == t.reg && f.type == t.type && !(t.mask & ~f.mask); break; }
        if (!found) return false;
    }
    return true;
}

// What the game had to build itself because its packages do not bring it, in LocalShaders\compiled.dx11 and .dx12 (six in the
// DirectX 11 mode of 26 December 2026): names and settings, and for each one the size of its block and the block, as in the others.
inline std::vector<std::pair<uint64_t, uint32_t>> builtHere(const std::vector<uint8_t>& d) {
    std::vector<std::pair<uint64_t, uint32_t>> out;
    for (size_t i = 4; i + 12 <= d.size(); i++) {
        if (memcmp(&d[i], "ZZZ4", 4)) continue;
        const uint32_t size = dxbc::u32(&d[i - 4]);
        if (size < 16 || size > d.size() - i) continue;
        out.push_back({i, size});
        i += size - 1;
    }
    return out;
}
inline std::vector<uint8_t> whole(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// DirectX 11: the same files, in LocalShaders\dx11, with ordinary shaders of model 5.0. There every shader is compiled alone, so
// there is nothing to pair: all of them go one after another to `pack`, as [u32 size][DXBC].
inline unreal::Plan pack11(const fs::path& dir, const fs::path& pack, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto& x : fs::directory_iterator(dir, ec)) if (x.path().extension() == ".cache") files.push_back(x.path());
    if (files.empty()) { result.error = "Open the game once in DirectX 11, up to its menu, and try again"; return result; }
    std::vector<uint64_t> sizes(files.size());
    std::vector<size_t> order(files.size());
    for (size_t i = 0; i < files.size(); i++) { order[i] = i; sizes[i] = fs::file_size(files[i], ec); }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return sizes[a] > sizes[b]; });
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::mutex m;
    std::set<std::array<uint8_t, 16>> seen;
    unsigned total = 0, unread = 0, twice = 0, broken = 0, kinds[6] = {}, extra = 0;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    auto keep = [&](const uint8_t* b, uint32_t size, std::vector<uint8_t>& d) {
        const uint32_t plain = size > 8 && !memcmp(b, "ZZZ4", 4) ? dxbc::u32(b + 4) : 0;
        bool good = plain >= 32 && plain <= 64u << 20;
        if (good) { d.resize(plain); good = blob::lz4(b + 8, size - 8, d.data(), plain) && !memcmp(d.data(), "DXBC", 4) && dxbc::u32(&d[24]) <= plain; }
        const int s = good ? dxbc::stage(d.data(), plain) : -1;
        std::lock_guard<std::mutex> guard(m);
        total++;
        if (s < 0 || s > 5) { unread++; return false; }
        std::array<uint8_t, 16> digest;
        memcpy(digest.data(), &d[4], 16);
        if (!seen.insert(digest).second) { twice++; return false; }
        kinds[s]++;
        out.write((const char*)&plain, 4);
        out.write((const char*)d.data(), plain);
        return true;
    };
    auto work1 = [&] {
        std::vector<uint8_t> head, b, d;
        for (size_t k; !stop && (k = next++) < order.size(); done++) {
            const size_t n = order[k];
            std::ifstream f(files[n], std::ios::binary);
            uint32_t count = 0;
            if (!f.read((char*)&count, 4) || count > sizes[n] / 20) { std::lock_guard<std::mutex> guard(m); broken++; continue; }
            head.resize((size_t)count * 20);
            if (count && !f.read((char*)head.data(), (std::streamsize)head.size())) { std::lock_guard<std::mutex> guard(m); broken++; continue; }
            uint64_t left = sizes[n] - 4 - head.size();
            for (uint32_t i = 0; i < count && !stop; i++) {
                const uint32_t size = dxbc::u32(&head[20 * (size_t)i + 16]);
                if (size <= left) b.resize(size);
                if (size > left || (size && !f.read((char*)b.data(), size))) { std::lock_guard<std::mutex> guard(m); broken++; break; }
                left -= size;
                keep(b.data(), size, d);
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0, n = std::max(1u, std::min(8u, std::thread::hardware_concurrency() / 2)); i < n; i++) threads.emplace_back(work1);
    try {
        while (done < files.size()) { progress((unsigned)done, (unsigned)files.size()); std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    } catch (...) { stop = true; for (auto& t : threads) t.join(); throw; }
    for (auto& t : threads) t.join();
    {
        const std::vector<uint8_t> d = whole(dir.parent_path() / "compiled.dx11");
        std::vector<uint8_t> room;
        for (auto& x : builtHere(d)) extra += keep(&d[x.first], x.second, room);
    }
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }
    for (unsigned k : kinds) result.shaders += k;
    if (!result.shaders) { result.error = "No readable shaders in the game's cache"; return result; }
    std::ofstream r(work / "plan.txt", std::ios::binary);
    r << "Messiah, DirectX 11\n" << files.size() << " files, " << total << " shaders: " << result.shaders << " different (" << extra << " that the game built itself), " << twice << " repeated, "
      << unread << " not read, " << broken << " files cut short\n\npixel " << kinds[0] << "\nvertex " << kinds[1] << "\ngeometry " << kinds[2] << "\nhull " << kinds[3] << "\ndomain " << kinds[4] << "\ncompute " << kinds[5] << "\n";
    return result;
}

inline unreal::Plan plan(const fs::path& dir, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto& x : fs::directory_iterator(dir, ec)) if (x.path().extension() == ".cache") files.push_back(x.path());
    std::sort(files.begin(), files.end());
    if (files.empty()) { result.error = "Open the game once in DirectX 12, up to its menu, and try again"; return result; }
    struct One { PlanShader p; std::array<uint8_t, 16> digest; uint32_t in, out; };
    struct File { std::vector<One> all; unsigned count = 0, unread = 0, rays = 0; std::string error; };
    std::vector<File> read(files.size());
    std::vector<Links> kinds;
    std::map<std::string, uint32_t> known;
    std::mutex m;
    auto kind = [&](const Links& l) {
        std::string key;
        for (const Link& x : l) key += x.name + ":" + std::to_string(x.index) + ":" + std::to_string(x.reg) + ":" + std::to_string(x.mask) + ":" + std::to_string(x.type) + ";";
        std::lock_guard<std::mutex> guard(m);
        auto it = known.emplace(key, (uint32_t)kinds.size());
        if (it.second) kinds.push_back(l);
        return it.first->second;
    };
    const fs::path here = dir.parent_path() / "compiled.dx12";
    const std::vector<uint8_t> own = whole(here);
    const auto built = builtHere(own);
    if (!built.empty()) files.push_back(here);
    read.resize(files.size());
    // The biggest first, so that no thread is left alone with one at the end
    std::vector<size_t> order(files.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::vector<uint64_t> sizes(files.size());
    for (size_t i = 0; i < files.size(); i++) sizes[i] = fs::file_size(files[i], ec);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return sizes[a] > sizes[b]; });
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    auto work1 = [&] {
        for (size_t k; !stop && (k = next++) < order.size(); done++) {
            const size_t n = order[k];
            File& r = read[n];
            std::ifstream f(files[n], std::ios::binary);
            uint32_t count = 0;
            const bool apart = !built.empty() && n + 1 == files.size();  // compiled.dx12: the blocks are among other things
            if (apart) count = (uint32_t)built.size();
            else if (!f.read((char*)&count, 4) || count > sizes[n] / 20) { r.error = "unknown format"; continue; }
            std::vector<uint8_t> head((size_t)count * 20), b, d;
            if (!apart && count && !f.read((char*)head.data(), (std::streamsize)head.size())) { r.error = "truncated"; continue; }
            r.count = count;
            uint64_t at = 4 + head.size();
            for (uint32_t i = 0; i < count && !stop; i++) {
                if (apart) f.seekg((std::streamoff)(at = built[i].first));
                const uint32_t size = apart ? built[i].second : dxbc::u32(&head[20 * (size_t)i + 16]);
                if (size > sizes[n] - at) { r.error = "truncated"; break; }
                b.resize(size);
                if (size && !f.read((char*)b.data(), size)) { r.error = "truncated"; break; }
                const uint64_t here = at;
                at += size;
                const uint32_t plain = size > 8 && !memcmp(b.data(), "ZZZ4", 4) ? dxbc::u32(&b[4]) : 0;
                if (plain < 32 || plain > 64u << 20) { r.unread++; continue; }
                d.resize(plain);
                if (!blob::lz4(&b[8], size - 8, d.data(), plain) || memcmp(d.data(), "DXBC", 4) || dxbc::u32(&d[24]) > plain) { r.unread++; continue; }
                unreal::Body body;
                body.code = d.data();
                body.size = plain;
                int s = unreal::kindOf(body);
                if (s < 0) { const int old = dxbc::stage(d.data(), plain); static const uint8_t stages[6] = {SP, SV, SG, SH, SD, SC}; s = old >= 0 && old < 6 ? stages[old] : -1; }
                if (s == 100) { r.rays++; continue; }  // ray tracing: how the game joins them is not known
                if (s < 0) { r.unread++; continue; }
                One o = {};
                o.p.at = here + 8;
                o.p.size = size - 8;
                o.p.plain = plain;
                o.p.pak = (uint16_t)n;
                o.p.stage = (uint8_t)s;
                memcpy(o.digest.data(), &d[4], 16);
                o.in = kind(links(d.data(), plain, true));
                o.out = kind(links(d.data(), plain, false));
                r.all.push_back(o);
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0, n = std::max(1u, std::min(8u, std::thread::hardware_concurrency() / 2)); i < n; i++) threads.emplace_back(work1);
    try {
        while (done < files.size()) { progress((unsigned)done, (unsigned)files.size()); std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    } catch (...) { stop = true; for (auto& t : threads) t.join(); throw; }
    for (auto& t : threads) t.join();

    std::vector<PlanShader> shaders;
    std::vector<uint32_t> in, out, of[6];
    std::set<std::array<uint8_t, 16>> seen;
    unsigned total = 0, unread = 0, rays = 0, twice = 0;
    for (File& r : read) {
        total += r.count; unread += r.unread; rays += r.rays;
        for (One& o : r.all) {
            if (!seen.insert(o.digest).second) { twice++; continue; }
            of[o.p.stage].push_back((uint32_t)shaders.size());
            shaders.push_back(o.p);
            in.push_back(o.in);
            out.push_back(o.out);
        }
    }
    if (shaders.empty()) { result.error = "No readable shaders in the game's cache"; return result; }

    std::map<std::pair<uint32_t, uint32_t>, bool> memo;
    auto fit = [&](uint32_t from, uint32_t to) {  // kinds
        auto it = memo.emplace(std::make_pair(from, to), false);
        if (it.second) it.first->second = follows(kinds[from], kinds[to]);
        return it.first->second;
    };
    std::map<uint32_t, std::vector<uint32_t>> gives[6];  // by what they give, the shaders of a stage
    for (int s : {SV, SD, SG}) for (uint32_t i : of[s]) gives[s][out[i]].push_back(i);
    std::vector<bool> used(shaders.size());
    std::vector<PlanItem> items;
    auto add = [&](PlanItem t) { for (uint32_t s : t.s) if (s != NOTHING) used[s] = true; items.push_back(t); };
    auto none = [] { PlanItem t; for (uint32_t& x : t.s) x = NOTHING; return t; };
    for (uint32_t s : of[SC]) { PlanItem t = none(); t.s[0] = s; add(t); }
    // Whom each kind of pixel shader can follow, looked up once per kind; every partner in turn, so that all get their pipeline.
    std::map<uint32_t, std::vector<uint32_t>> before[6];
    std::map<std::pair<int, uint32_t>, size_t> turn;
    auto partner = [&](int stage, uint32_t what, PlanItem* spare) -> uint32_t {
        auto made = before[stage].emplace(what, std::vector<uint32_t>());
        std::vector<uint32_t>& v = made.first->second;
        if (made.second) for (auto& g : gives[stage]) if (fit(g.first, what)) v.insert(v.end(), g.second.begin(), g.second.end());
        if (v.empty()) return NOTHING;
        size_t& i = turn[{stage, what}];
        const uint32_t r = v[i++ % v.size()];
        if (spare) for (size_t k = 0; k < 3 && k + 1 < v.size(); k++) spare->spare[k] = v[(i + k * std::max<size_t>(1, v.size() / 4)) % v.size()];
        return r;
    };
    // Tessellation: a vertex, a hull and a domain shader that go together
    std::vector<PlanItem> chains;
    std::map<uint32_t, size_t> chainOf;  // domain -> chain
    for (uint32_t d : of[SD]) for (uint32_t h : of[SH]) {
        if (chainOf.count(d) || !fit(out[h], in[d])) continue;
        const uint32_t v = partner(SV, in[h], nullptr);
        if (v == NOTHING) continue;
        PlanItem t = none();
        t.s[SV] = v; t.s[SH] = h; t.s[SD] = d;
        chainOf[d] = chains.size();
        chains.push_back(t);
    }
    unsigned pairs = 0, tess = 0, geo = 0, lonely = 0, alone = 0;
    for (uint32_t p : of[SP]) {
        PlanItem t = none();
        uint32_t v = partner(SV, in[p], &t);
        if (v != NOTHING) { t.s[SV] = v; t.s[SP] = p; add(t); pairs++; continue; }
        const uint32_t g = partner(SG, in[p], nullptr), gv = g == NOTHING ? NOTHING : partner(SV, in[g], nullptr);
        if (gv != NOTHING) { t.s[SV] = gv; t.s[SG] = g; t.s[SP] = p; add(t); geo++; continue; }
        const uint32_t d = partner(SD, in[p], nullptr);
        if (d != NOTHING && chainOf.count(d)) { t = chains[chainOf[d]]; t.s[SP] = p; add(t); tess++; continue; }
        lonely++;
    }
    for (auto& c : chains) {  // the hull and domain shaders that no pixel shader needed
        if (used[c.s[SH]] && used[c.s[SD]]) continue;
        PlanItem t = c;
        for (uint32_t p : of[SP]) if (fit(out[t.s[SD]], in[p])) { t.s[SP] = p; break; }
        add(t);
        tess++;
    }
    for (uint32_t v : of[SV]) {  // and the vertex shaders: alone, as for the depth
        if (used[v]) continue;
        PlanItem t = none();
        t.s[SV] = v;
        add(t);
        alone++;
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
        fprintf(r, "Messiah, DirectX 12\n%zu files, %u shaders: %zu different, %u repeated, %u of ray tracing (not compiled), %u not read\n", files.size(), total, shaders.size(), twice, rays, unread);
        for (size_t i = 0; i < files.size(); i++) if (!read[i].error.empty()) fprintf(r, "%s: %s\n", (const char*)files[i].filename().u8string().c_str(), read[i].error.c_str());
        fprintf(r, "\nstage      shaders   left out of the plan\n");
        for (int s = 0; s < 6; s++) if (!of[s].empty()) fprintf(r, "%-9s %8zu %8zu\n", names[s], of[s].size(), (size_t)std::count_if(of[s].begin(), of[s].end(), [&](uint32_t i) { return !used[i]; }));
        fprintf(r, "\nPlan: %zu pipelines\n  compute %zu\n  vertex+pixel %u\n  geometry %u\n  tessellation %u\n  vertex only %u\nPixel shaders that nothing fits: %u\n", items.size(), of[SC].size(), pairs, geo, tess, alone, lonely);
        fclose(r);
    }
    FILE* bin = openFile("plan.bin");
    if (!bin) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {unreal::PLAN_MAGIC, (uint32_t)files.size(), (uint32_t)shaders.size(), 0, (uint32_t)items.size(), 0, OURS, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin) == 1;
    for (auto& x : files) {
        auto s = x.u8string();
        uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin) == 1 && fwrite(s.data(), 1, n, bin) == n;
    }
    ok &= fwrite(shaders.data(), sizeof(PlanShader), shaders.size(), bin) == shaders.size();
    ok &= items.empty() || fwrite(items.data(), sizeof(PlanItem), items.size(), bin) == items.size();
    ok = !fclose(bin) && ok;
    fs::remove(work / "rays.bin", ec);
    if (!ok) result.error = "Disk full: cannot save the plan";
    else if (items.empty()) result.error = "No pipelines could be planned";
    result.shaders = (unsigned)shaders.size();
    result.fresh = (unsigned)items.size();
    return result;
}
}  // namespace messiah
