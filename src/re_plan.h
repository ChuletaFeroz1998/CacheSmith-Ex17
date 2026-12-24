// RE Engine (Resident Evil 4), DirectX 12. The game's .pak files keep their list of files encrypted, and it is left alone:
// what is inside is compressed with Zstandard, so every block is found by how it starts. Those that begin with "SDF" have
// the shaders, and say by themselves which ones go together:
//   "SDF\0" [u16 versions] [u16 count] [u64], then `versions` tables of `count` pipelines, 0x108 bytes each (0x110 in Monster Hunter Wilds): [u64 name]
//   [7 x u64 position of a shader, 0 = none] and the rest of its state. The second version is the one a recent card uses. Wilds
//   has files with three, four and five: a recording asked only for what is in the fifth of those with five (6,447 shaders, not
// one that is only elsewhere), so the others are from versions before the last patches, and are left out.
// Its flag 128: the root signatures of Wilds, with room for more UAVs; flag 16: those of Resident Evil 2 (2022), with 8 open
// tables of textures in spaces 1-8 and without the newer flags (set on all shaders if any uses those spaces). `skip` says where a shader was: 1 = second table of a
// file with five, 2 = fifth, 4 = second table of the others, 8 = a pixel shader
// that does nothing, which the game leaves out.
//   Resident Evil Requiem: "SDF\0" [u16 versions] [u16 count, once for each version] [padding to 8] [u64], so 0x18 bytes with
//   four; the rest as in Wilds (0x110 each), and the second version is the one the game uses.
//   "PSOP" [u32 count] [1024] [22], then `count` records of eight u32: [hash of the pipeline's name] [a number for the file]
//   [its state]: what the game prepares when it starts. How the number of a file is made is not known, but a file is
//   recognised by having all the names that go with that number.
// The root signatures follow one model: see `Gpu::reRoot` in worker12.h.
#pragma once
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <emmintrin.h>
#include "unreal_plan.h"
#include "zstd.h"
#include "inflate.h"

namespace reengine {
using namespace unreal;
// MurmurHash3 of 32 bits, as the engine uses it for names.
inline uint32_t nameHash(const uint8_t* d, size_t n) {
    uint32_t h = 0xFFFFFFFF;
    auto turn = [](uint32_t x, int r) { return x << r | x >> (32 - r); };
    for (; n >= 4; d += 4, n -= 4) h = turn(h ^ turn(dxbc::u32(d) * 0xCC9E2D51, 15) * 0x1B873593, 13) * 5 + 0xE6546B64;
    return h;  // finished by `nameOf`, which knows the whole length
}
inline uint32_t nameOf(const uint8_t* d, size_t n) {
    uint32_t h = nameHash(d, n & ~(size_t)3), k = 0;
    for (size_t i = n; i > (n & ~(size_t)3); i--) k = k << 8 | d[i - 1];
    k *= 0xCC9E2D51; k = k << 15 | k >> 17; h ^= k * 0x1B873593;
    h ^= (uint32_t)n; h ^= h >> 16; h *= 0x85EBCA6B; h ^= h >> 13; h *= 0xC2B2AE35;
    return h ^ h >> 16;
}
struct File { FILE* f; ~File() { if (f) fclose(f); } };
static const unsigned RULES = 300;  // in PlanHeader::rules

// A whole file, seen as memory.
struct View {
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
    const uint8_t* d = nullptr;
    uint64_t size = 0;
    explicit View(const fs::path& p) {
        file = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        LARGE_INTEGER n = {};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &n) || !n.QuadPart) return;
        map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        d = map ? (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : nullptr;
        size = d ? (uint64_t)n.QuadPart : 0;
    }
    View(const View&) = delete;
    ~View() { if (d) UnmapViewOfFile(d); if (map) CloseHandle(map); if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
};

inline std::vector<fs::path> pakFiles(const fs::path& game) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator i(game, fs::directory_options::skip_permission_denied, ec), end; !ec && i != end; i.increment(ec)) {
        if (i.depth() >= 2) i.disable_recursion_pending();
        std::ifstream f;
        char head[4] = {};
        if (i->path().extension() == ".pak" && (f.open(i->path(), std::ios::binary), f.read(head, 4)) && !memcmp(head, "KPKA", 4)) out.push_back(i->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// What a shader uses, from its PSV0 part: how many registers of each kind in space 0.
inline bool resources(const uint8_t* c, uint32_t size, PlanShader& s) {
    uint32_t n = 0;
    const uint8_t* p = dxbc::chunk(c, size, "PSV0", &n);
    if (!p || n < 8) return false;
    const uint32_t info = dxbc::u32(p);
    if (info > n - 8) return false;
    const uint32_t count = dxbc::u32(p + 4 + info);
    if (!count) return true;
    if (n < info + 12) return false;
    const uint32_t width = dxbc::u32(p + 8 + info);
    if (width < 16 || count > (n - info - 12) / width) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* r = p + 12 + info + (size_t)i * width;
        const uint32_t type = dxbc::u32(r), space = dxbc::u32(r + 4), last = dxbc::u32(r + 12);
        if (space >= 1 && space <= 8 && type >= 3 && type <= 5) s.flags |= 16;  // textures in spaces 1-8: Resident Evil 2 (2022) and its kind
        if (space) continue;
        uint8_t* to = type == 1 ? &s.samplers : type == 2 ? &s.cbs : type >= 3 && type <= 5 ? &s.srvs : type >= 6 && type <= 9 ? &s.uavs : nullptr;
        if (to) *to = (uint8_t)std::max<uint32_t>(*to, std::min<uint32_t>(last, 254) + 1);
    }
    return true;
}

// The next place in [p, end) where these 4 bytes are, or null.
inline const uint8_t* find4(const uint8_t* p, const uint8_t* end, const char* what) {
    for (; p + 4 <= end && (p = (const uint8_t*)memchr(p, what[0], (size_t)(end - p - 3))); p++)
        if (!memcmp(p, what, 4)) return p;
    return nullptr;
}

// The same for Shader Model 5, from its RDEF part (the layout is in Microsoft's public d3d12shader.h; 5.1 adds space and id).
inline bool resources5(const uint8_t* c, uint32_t size, PlanShader& s) {
    uint32_t n = 0;
    const uint8_t* r = dxbc::chunk(c, size, "RDEF", &n);
    if (!r || n < 28) return false;
    const uint32_t count = dxbc::u32(r + 8), at = dxbc::u32(r + 12);
    // Shader Model 5.0 and 5.1 put a header after it ("RD11", or 0x25441313 in 5.1) that says how long each binding is.
    const uint32_t width = n >= 44 && dxbc::u32(r + 32) == 60 ? dxbc::u32(r + 40) : 32;
    if (width < 32 || at > n || count > (n - at) / width) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* b = r + at + (size_t)i * width;
        const uint32_t type = dxbc::u32(b + 4), point = dxbc::u32(b + 20), many = dxbc::u32(b + 24), space = width >= 40 ? dxbc::u32(b + 32) : 0;
        // D3D_SHADER_INPUT_TYPE: 0 constant buffer, 3 sampler, 1 2 5 7 read only, 4 6 8 9 10 11 read and write
        const bool read = type == 1 || type == 2 || type == 5 || type == 7;
        if (space >= 1 && space <= 8 && read) s.flags |= 16;
        if (space) continue;
        uint8_t* to = type == 3 ? &s.samplers : type == 0 ? &s.cbs : read ? &s.srvs : type == 4 || (type >= 6 && type <= 11) ? &s.uavs : nullptr;
        const uint32_t last = point + (many && many < 255 ? many - 1 : 0);
        if (to) *to = (uint8_t)std::max<uint32_t>(*to, std::min<uint32_t>(last, 254) + 1);
    }
    return true;
}

// A pixel shader that writes nothing and reads nothing. Wilds creates those pipelines without it.
inline bool idle(const uint8_t* c, uint32_t size) {
    uint32_t n = 0, m = 0;
    const uint8_t *p = dxbc::chunk(c, size, "PSV0", &n), *o = dxbc::chunk(c, size, "OSG1", &m);
    if (!p || !o || n < 8 || m < 4 || dxbc::u32(o)) return false;
    const uint32_t info = dxbc::u32(p);
    return info <= n - 8 && !dxbc::u32(p + 4 + info);
}

// pack11: instead of a plan, write every Shader Model 5.0 shader (the DirectX 11 ones of Resident Evil 2, 3 and 7 without ray
// tracing) to that file as [u32 size][DXBC], as `unreal::extract11` does, for the DirectX 11 compiler.
inline Plan plan(const fs::path& game, const fs::path& out, const Progress& progress, bool older = false, const fs::path& pack11 = {}) {  // older: also the versions from before the last patches
    Plan result;
    File p11{pack11.empty() ? nullptr : openFile(pack11, "wb")};
    if (!pack11.empty() && !p11.f) { result.error = "Cannot write to the work folder"; return result; }
    std::unordered_set<std::string> seen11;
    unsigned count11 = 0, other11 = 0;
    std::vector<fs::path> paks = pakFiles(game);
    if (paks.empty()) { result.error = "No .pak files of the RE Engine in that folder"; return result; }
    std::vector<std::unique_ptr<View>> views;
    uint64_t total = 0;
    for (auto& p : paks) {
        views.emplace_back(new View(p));
        if (!views.back()->d) { result.error = "Cannot read " + p.filename().string(); return result; }
        total += views.back()->size;
    }
    const fs::path library = out / "library_0.bin";
    File store{openFile(library, "wb")};
    if (!store.f) { result.error = "Cannot write to the work folder"; return result; }

    std::mutex m;  // everything below
    std::vector<PlanShader> all;
    std::unordered_map<std::string, uint32_t> known;  // digest and size -> number
    std::map<std::array<uint32_t, 5>, uint32_t> seen;  // pipeline -> number
    std::vector<uint8_t> last;                         // of each pipeline: it is in a fifth table
    struct Named { uint32_t name, item; };
    std::vector<std::vector<Named>> inFiles;  // of every file: its pipelines by name
    std::vector<PlanItem> items;
    std::map<std::string, unsigned> kinds, versions;  // the first letters of every block; versions and tables of the SDF
    std::map<std::string, std::string> samples;       // of some that are not SDF: how many shaders they have
    std::map<size_t, unsigned> widths;
    uint64_t stored = 0;
    unsigned looseShaders = 0, storedFiles = 0;  // outside zstd blocks
    unsigned files = 0, heads = 0, shortTables = 0, odd = 0, entries = 0, empty = 0, unread = 0, two = 0, alone = 0, other = 0, stages[16] = {};
    bool full = false;
    std::map<uint32_t, std::vector<Bytes>> kept;  // some of each kind, to study them if they are not understood
    Bytes list;                                   // the longest PSOP: what the game prepares when it starts
    std::set<std::pair<uint32_t, uint32_t>> asked;  // of all of them: number of file, name

    bool late = false, wide = false;  // looking at the fifth version; a game like Wilds
    uint32_t where = 4;
    auto shader = [&](const Bytes& b, uint64_t at, unsigned& kind) -> uint32_t {  // under the lock
        if (at < 8 || at > b.size() - 36 || memcmp(&b[(size_t)at], "DXBC", 4)) return NOTHING;
        const uint8_t* c = &b[(size_t)at];
        const uint32_t size = dxbc::u32(c + 24);
        uint32_t len = 0;
        if (size < 36 || size > b.size() - at) return NOTHING;
        const uint8_t* code = dxbc::chunk(c, size, "DXIL", &len);
        const bool old = !code;  // Shader Model 5 (Resident Evil 2 keeps some compute and tessellation shaders that way)
        if (old && !(code = dxbc::chunk(c, size, "SHEX", &len))) code = dxbc::chunk(c, size, "SHDR", &len);
        if (!code || len < 8) return NOTHING;
        kind = std::min<uint32_t>(dxbc::u32(code) >> 16, 15);  // the version token has the same program type
        if (old && kind > 5) return NOTHING;
        static const uint8_t stageOf[6] = {SP, SV, SG, SH, SD, SC};
        auto it = known.emplace(std::string((const char*)c + 4, 16) + std::to_string(size), (uint32_t)all.size());
        if (!it.second) { PlanShader& s = all[it.first->second]; s.skip |= where; return it.first->second; }
        PlanShader s = {};
        s.flags = wide ? 128 : 0;
        s.skip = where | (wide && kind == 0 && idle(c, size) ? 8 : 0);
        s.at = stored; s.size = s.plain = size; s.stage = kind < 6 ? stageOf[kind] : kind == 13 ? SH : kind == 14 ? SD : SC;
        if (!(old ? resources5(c, size, s) : resources(c, size, s))) unread++;
        stages[kind]++;
        full |= fwrite(c, 1, size, store.f) != size;
        stored += size;
        all.push_back(s);
        return it.first->second;
    };
    auto read = [&](const Bytes& b) {
        const uint32_t tables = b.size() >= 16 ? b[4] | b[5] << 8 : 0, count = b.size() >= 16 ? b[6] | b[7] << 8 : 0;
        std::lock_guard<std::mutex> guard(m);
        files++;
        versions[std::to_string(tables)]++;
        if (b.size() < 6u << 20 && count >= 3) {  // three small ones and the one with the most pipelines
            auto& k = kept[tables];
            auto many = [](const Bytes& x) { return x[6] | x[7] << 8; };
            if (k.size() < 4) k.push_back(b);
            else if (many(b) > many(k[3])) k[3] = b;
            else if (b.size() < k[files % 3].size() && b.size() > 20000) k[files % 3] = b;
        }
        if (p11.f) {  // DirectX 11: the shaders alone, wherever they are in the file (Resident Evil 7 without ray tracing has an
            // older layout, one table with other rows), those of Shader Models 4 and 5.0 (5.1 is for DirectX 12)
            for (const uint8_t* c = b.data() + 8; (c = find4(c, b.data() + b.size(), "DXBC")); c += 4) {
                const size_t at = (size_t)(c - b.data());
                if (at + 36 > b.size()) break;
                const uint32_t size = dxbc::u32(c + 24);
                uint32_t len = 0;
                if (size < 36 || size > b.size() - at) continue;
                const uint8_t* code = dxbc::chunk(c, size, "SHEX", &len);
                if (!code) code = dxbc::chunk(c, size, "SHDR", &len);
                if (!code || len < 8 || ((dxbc::u32(code) & 0xFF) != 0x50 && (dxbc::u32(code) & 0xF0) != 0x40)) { other11++; continue; }  // 4.x and 5.0
                if (!seen11.insert(std::string((const char*)c + 4, 16)).second) continue;
                full |= fwrite(&size, 4, 1, p11.f) != 1 || fwrite(c, 1, size, p11.f) != size;
                count11++;
                c += size - 4;
            }
            return;
        }
        // How long each pipeline is: the size with which every position is empty or a shader.
        // Where the first one starts: after 16 bytes, or (Resident Evil Requiem) after a count for every table and the u64.
        size_t width = 0, base = 16;
        uint32_t usable = tables;  // tables of shaders; Resident Evil 2 (2022) has five, and the last one is something else
        bool same = tables > 1;  // every table says it has the same number
        for (uint32_t t = 1; same && t < tables && 8u + 2 * t <= b.size(); t++) same = (b[6 + 2 * t] | b[7 + 2 * t] << 8) == count;
        for (size_t from : {(size_t)16, same ? ((6 + 2 * (size_t)tables + 7) & ~(size_t)7) + 8 : (size_t)0}) {
            if (!from || width) continue;
            for (uint32_t use : {tables, tables >= 5 ? tables - 1 : 0u, tables >= 5 ? 2u : 0u}) {  // RE2: at least the first two, the one it reads
                if (!use || width) continue;
                for (size_t w : {0x108, 0x110, 0x118, 0x120}) {
                    bool fits = tables && tables <= 8 && count && from + (uint64_t)w * tables * count <= b.size();
                    for (size_t i = 0; fits && i < (size_t)use * count; i++) for (int k = 1; fits && k <= 7; k++) {
                        uint64_t at;
                        memcpy(&at, &b[from + w * i + 8 * k], 8);
                        fits = !at || (at >= 8 && at <= b.size() - 36 && !memcmp(&b[(size_t)at], "DXBC", 4));
                    }
                    if (fits) { width = w; base = from; usable = use; break; }
                }
            }
        }
        if (!width) { odd++; return; }
        if (base != 16) heads++;
        widths[width]++;
        wide = width > 0x108;
        std::vector<Named> named;
        auto add = [&](const std::array<uint32_t, 5>& one, uint32_t name) {
            auto it = seen.emplace(one, (uint32_t)items.size());
            if (it.second) { items.push_back({{one[0], one[1], one[2], one[3], one[4]}}); last.push_back(0); }
            last[it.first->second] |= late;
            named.push_back({name, it.first->second});
        };
        if (usable != tables) shortTables++;
        for (uint32_t row = 0; row < (older && usable >= 5 ? 2 * count : count); row++) {
            late = usable >= 5 && row < count;
            where = late ? 2 : usable >= 5 ? 1 : 4;
            const uint8_t* e = &b[base + width * ((late ? 4 * (size_t)count : tables > 1 ? count : 0) + (size_t)(row % count))];
            uint64_t called;
            memcpy(&called, e, 8);
            uint32_t name = 0;
            if (called && called < b.size()) if (auto* z = (const uint8_t*)memchr(&b[(size_t)called], 0, b.size() - (size_t)called)) name = nameOf(&b[(size_t)called], z - &b[(size_t)called]);
            std::vector<uint32_t> vertex;
            std::array<uint32_t, 5> one = {NOTHING, NOTHING, NOTHING, NOTHING, NOTHING};
            uint32_t compute = NOTHING, mesh = NOTHING, before = NOTHING;
            bool strange = false;
            for (int k = 1; k <= 7; k++) {
                uint64_t at;
                memcpy(&at, e + 8 * k, 8);
                if (!at) continue;
                unsigned kind = 15;
                const uint32_t n = shader(b, at, kind);
                if (n == NOTHING) { strange = true; continue; }
                if (kind == 1) { if (std::find(vertex.begin(), vertex.end(), n) == vertex.end()) vertex.push_back(n); }
                else if (kind == 5) compute = n;
                else if (kind == 0) one[SP] = n;
                else if (kind == 2) one[SG] = n;
                else if (kind == 3) one[SH] = n;
                else if (kind == 4) one[SD] = n;
                else if (kind == 13) mesh = n;
                else if (kind == 14) before = n;
                else strange = true;
            }
            if (one[SP] != NOTHING && all[one[SP]].skip & 8) { one[SP] = NOTHING; alone++; }
            entries++;
            other += strange;
            two += vertex.size() > 1;
            if (compute != NOTHING) { one = {compute, NOTHING, NOTHING, NOTHING, NOTHING}; add(one, name); }
            else if (mesh != NOTHING) { one = {NOTHING, mesh, before, one[SP], NOTHING}; add(one, name); }
            else if (vertex.empty()) { empty += !strange; continue; }
            else for (uint32_t v : vertex) {
                one[SV] = v;
                add(one, name);
            }
        }
        if (!named.empty()) inFiles.push_back(std::move(named));
    };

    // Pieces of 64 MB, each with the blocks that start in it.
    struct Piece { size_t pak; uint64_t at; };
    std::vector<Piece> pieces;
    const uint64_t step = 64ull << 20;
    for (size_t i = 0; i < views.size(); i++) for (uint64_t at = 0; at < views[i]->size; at += step) pieces.push_back({i, at});
    std::atomic<size_t> next{0}, finished{0};
    std::atomic<bool> stop{false};
    std::string trouble;
    auto work = [&] {
        Bytes head, whole;
        for (size_t k; !stop && (k = next++) < pieces.size(); finished++) {
            const View& v = *views[pieces[k].pak];
            const uint64_t from = pieces[k].at, until = std::min(v.size, from + step);
            const __m128i a = _mm_set1_epi8(0x28), z = _mm_set1_epi8((char)0xFD);
            for (uint64_t i = from; i < until && i + 24 <= v.size; i += 16) {
                unsigned hits = (unsigned)_mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(v.d + i)), a),
                                                                          _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(v.d + i + 3)), z)));
                for (; hits; hits &= hits - 1) {
                    const uint64_t at = i + __builtin_ctz(hits);
                    if (at >= until || dxbc::u32(v.d + at) != 0xFD2FB528) continue;
                    try {
                        head.clear();
                        zstd::frame(v.d + at, (size_t)std::min<uint64_t>(v.size - at, 1u << 31), head, 1);
                        if (head.size() < 4) continue;
                        std::string name;
                        for (int c = 0; c < 4; c++) name += head[c] > 32 && head[c] < 127 ? (char)head[c] : '.';
                        const bool shaders = !memcmp(head.data(), "SDF\0", 4);
                        unsigned turn;
                        { std::lock_guard<std::mutex> guard(m); turn = kinds[name]++; }
                        const bool wanted = name == "PSOP";
                        if (!shaders && !wanted && (turn >= 2 || name == "....")) continue;
                        whole.clear();
                        zstd::frame(v.d + at, (size_t)std::min<uint64_t>(v.size - at, 1u << 31), whole);
                        if (shaders) { read(whole); continue; }
                        if (wanted) { std::lock_guard<std::mutex> guard(m); if (whole.size() > list.size()) list = whole;
                            for (uint32_t q = 0, n = whole.size() >= 16 ? dxbc::u32(&whole[4]) : 0; q < n && 16 + 32ull * (q + 1) <= whole.size(); q++) asked.insert({dxbc::u32(&whole[20 + 32 * (size_t)q]), dxbc::u32(&whole[16 + 32 * (size_t)q])}); }
                        unsigned n = 0;
                        for (size_t q = 0; q + 4 <= whole.size(); q++) n += whole[q] == 'D' && !memcmp(&whole[q], "DXBC", 4);
                        if (n) { std::lock_guard<std::mutex> guard(m); samples[name] += " " + std::to_string(n) + " in " + std::to_string(whole.size()) + " bytes;"; }
                    } catch (std::exception&) {}  // four bytes that only look like a block
                }
            }
            // Not compressed with zstd: files of shaders stored as they are, and loose shaders (counted, to know if any are
            // kept some other way). Files compressed with deflate cannot be found without the encrypted table.
            Bytes raw;
            unsigned loose = 0, plainFiles = 0;
            for (const uint8_t* q = v.d + from; (q = find4(q, v.d + until, "DXBC")); q += 4) loose++;
            for (const uint8_t* q = v.d + from; (q = find4(q, v.d + until, "SDF\0")); q += 4) {
                const uint64_t at = (uint64_t)(q - v.d), room = std::min<uint64_t>(v.size - at, 64ull << 20);
                if (room < 16 || !q[4] || q[4] > 8 || !(q[6] | q[7] << 8)) continue;
                raw.assign(q, q + room);
                const unsigned before = files;
                { std::lock_guard<std::mutex> guard(m); kinds["SDF. (stored)"]++; }
                read(raw);
                if (files > before) plainFiles++;
            }
            if (loose || plainFiles) { std::lock_guard<std::mutex> guard(m); looseShaders += loose; storedFiles += plainFiles; }
        }
    };
    std::vector<std::thread> threads;
    for (int t = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 12)); t--;) threads.emplace_back(work);
    try {
        while (finished < pieces.size()) { progress((unsigned)finished, (unsigned)pieces.size()); Sleep(150); }
    } catch (...) {
        stop = true;
        for (auto& t : threads) t.join();
        throw;
    }
    for (auto& t : threads) t.join();
    threads.clear();

    // Files compressed with deflate (Resident Evil 2 and 3 keep almost everything that way): they have no mark to be found
    // by, so they come from the table of the .pak, only where it is not encrypted (flag 8 clear). Table: 16 bytes of header,
    // then 48 per file: [u32 u32 name hashes][u64 where][u64 compressed][u64 size][u64 attributes, low 4 bits = method][u64].
    struct Packed { size_t pak; uint64_t at, n, size; };
    std::vector<Packed> packed;
    for (size_t i = 0; i < views.size(); i++) {
        const View& v = *views[i];
        if (v.size < 16 || memcmp(v.d, "KPKA", 4) || v.d[4] != 4 || (v.d[6] | v.d[7] << 8) & 8) continue;
        const uint32_t n = dxbc::u32(v.d + 8);
        if (16 + 48ull * n > v.size) continue;
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t* e = v.d + 16 + 48ull * k;
            uint64_t at, c, u, how;
            memcpy(&at, e + 8, 8); memcpy(&c, e + 16, 8); memcpy(&u, e + 24, 8); memcpy(&how, e + 32, 8);
            if ((how & 15) == 1 && c && at <= v.size && c <= v.size - at && u >= 16 && u < (1ull << 31)) packed.push_back({i, at, c, u});
        }
    }
    std::atomic<size_t> nextPacked{0};
    std::atomic<unsigned> deflated{0}, deflatedShaders{0};
    auto unpackAll = [&] {
        Bytes whole;
        uint8_t head[4];
        for (size_t k; !stop && (k = nextPacked++) < packed.size();) {
            const Packed& p = packed[k];
            const uint8_t* in = views[p.pak]->d + p.at;
            deflated++;
            if (!zlib::raw(in, (size_t)p.n, head, 4, true)) continue;
            std::string name;
            for (int c = 0; c < 4; c++) name += head[c] > 32 && head[c] < 127 ? (char)head[c] : '.';
            { std::lock_guard<std::mutex> guard(m); kinds[name + " (deflate)"]++; }
            if (memcmp(head, "SDF\0", 4)) continue;
            whole.resize((size_t)p.size);
            if (!zlib::raw(in, (size_t)p.n, whole.data(), whole.size())) continue;
            deflatedShaders++;
            read(whole);
        }
    };
    for (int t = std::max(1, std::min((int)std::thread::hardware_concurrency() - 2, 12)); t--;) threads.emplace_back(unpackAll);
    for (auto& t : threads) t.join();
    full |= fflush(store.f) != 0;
    if (full) { result.error = "Disk full: cannot save the shaders"; return result; }

    // Not as in Resident Evil 4: samples to find out how they are.
    auto save = [&](const std::string& name, const Bytes& b) { if (File f{openFile(out / name, "wb")}; f.f) fwrite(b.data(), 1, b.size(), f.f); };
    if (other > entries / 10 + 5 || odd > files / 10) {
        for (auto& k : kept) for (size_t i = 0; i < k.second.size(); i++) save("sdf_" + std::to_string(k.first) + "_" + std::to_string(i) + ".bin", k.second[i]);
        if (!list.empty()) save("psop.bin", list);
    }
    // Only the last version of the files, if there are several.
    const size_t before = items.size(), shadersBefore = all.size();
    if (!older && std::count(last.begin(), last.end(), 1)) {
        std::vector<uint32_t> itemTo(items.size(), NOTHING), shaderTo(all.size(), NOTHING);
        std::vector<PlanItem> kept;
        std::vector<PlanShader> used;
        for (size_t i = 0; i < items.size(); i++) if (last[i]) {
            itemTo[i] = (uint32_t)kept.size();
            kept.push_back(items[i]);
            for (uint32_t& s : kept.back().s) if (s != NOTHING) { if (shaderTo[s] == NOTHING) { shaderTo[s] = (uint32_t)used.size(); used.push_back(all[s]); } s = shaderTo[s]; }
        }
        for (auto& f : inFiles) {
            std::vector<Named> left;
            for (auto& n : f) if (itemTo[n.item] != NOTHING) left.push_back({n.name, itemTo[n.item]});
            f.swap(left);
        }
        items.swap(kept);
        all.swap(used);
    }
    // The game's own list: its pipelines go first in the plan.
    std::vector<uint8_t> listed(items.size());
    unsigned numbers = 0, whole = 0, loose = 0, vague = 0;
    uint64_t chosen = 0;
    if (File f{openFile(out / "list.txt", "wb")}; f.f && !asked.empty()) {
        std::unordered_map<uint32_t, std::vector<uint32_t>> filesOf;  // name -> files that have it
        for (auto& x : asked) filesOf[x.second];
        for (uint32_t i = 0; i < inFiles.size(); i++) for (auto& n : inFiles[i]) { auto it = filesOf.find(n.name); if (it != filesOf.end() && (it->second.empty() || it->second.back() != i)) it->second.push_back(i); }
        fprintf(f.f, "file number, names, names found in the best file, files as good as it, pipelines taken\n");
        for (auto a = asked.begin(); a != asked.end();) {
            auto z = a;
            std::set<uint32_t> names;
            std::unordered_map<uint32_t, unsigned> has;
            for (; z != asked.end() && z->first == a->first; ++z) { names.insert(z->second); for (uint32_t i : filesOf[z->second]) has[i]++; }
            unsigned best = 0, ties = 0, taken = 0;
            for (auto& h : has) best = std::max(best, h.second);
            for (auto& h : has) ties += h.second == best;
            numbers++;
            whole += best == names.size();
            const bool clear = best && best * 2 >= names.size() && ties <= 64;
            if (!best || best * 2 < names.size()) loose++; else if (!clear) vague++;
            if (clear) { chosen += ties; for (auto& h : has) if (h.second == best) for (auto& n : inFiles[h.first]) if (names.count(n.name) && !listed[n.item]) { listed[n.item] = 1; taken++; } }
            fprintf(f.f, "%08X %5zu %5u %5u %6u\n", a->first, names.size(), best, ties, taken);
            a = z;
        }
    }
    std::vector<PlanItem> ordered;
    const bool mixed = last.size() == items.size();  // nothing was left out: the last versions go before the others
    for (int pass = 0; pass < 3; pass++) for (size_t i = 0; i < items.size(); i++) if ((listed[i] ? 0 : !mixed || last[i] ? 1 : 2) == pass) ordered.push_back(items[i]);
    items.swap(ordered);
    const size_t ahead = std::count(listed.begin(), listed.end(), 1), everything = items.size();
    unsigned shapes[7] = {};
    for (auto& t : items) shapes[all[t.s[front(t)]].stage == SC ? 0 : t.s[SV] == NOTHING ? 5 : t.s[SH] != NOTHING ? 4 : t.s[SG] != NOTHING ? 3 : t.s[SP] == NOTHING ? 2 : 1]++;
    if (File f{openFile(out / "plan.txt", "wb")}; f.f) {
        fprintf(f.f, "RE Engine: %zu .pak files, %.1f GB\n\n", paks.size(), total / 1073741824.0);
        for (size_t i = 0; i < paks.size(); i++) fprintf(f.f, "  %s, %.1f MB, version %u.%u\n", (const char*)paks[i].filename().u8string().c_str(), views[i]->size / 1048576.0, views[i]->d[4], views[i]->d[5]);
        fprintf(f.f, "\nFiles of shaders: %u (%u not as expected, %u with a count for every table, %u whose last table is not shaders), tables in each:", files, odd, heads, shortTables);
        for (auto& v : versions) fprintf(f.f, " %s (%u)", v.first.c_str(), v.second);
        fprintf(f.f, ", bytes for each pipeline:");
        for (auto& w : widths) fprintf(f.f, " %zu (%u)", w.first, w.second);
        fprintf(f.f, "\nPipelines in them: %u (%u without shaders, %u with something else, %u with two vertex shaders)\nDifferent shaders: %zu, %.1f MB\n"
                     "  vertex %u, pixel %u, compute %u, geometry %u, hull %u, domain %u, ray tracing %u, mesh %u, amplification %u\n  without a list of resources: %u\n\n"
                     "Plan: %zu pipelines\n  compute      %u\n  vertex+pixel %u\n  vertex only  %u\n  geometry     %u\n  tessellation %u\n  mesh         %u\n  before leaving out older versions: %zu, with %zu shaders\n  left without their pixel shader, that does nothing: %u\n\n",
                entries, empty, other, two, shadersBefore, stored / 1048576.0, stages[1], stages[0], stages[5], stages[2], stages[3], stages[4], stages[6], stages[13], stages[14], unread,
                items.size(), shapes[0], shapes[1], shapes[2], shapes[3], shapes[4], shapes[5], before, shadersBefore, alone);
        if (numbers) fprintf(f.f, "The game's own list: %zu names in %u files; %zu pipelines of the %zu here\n    files with every name %u, without a file that fits %u, with too many that fit %u; taken %llu\n\n",
                             asked.size(), numbers, ahead, everything, whole, loose, vague, (unsigned long long)chosen);
        unsigned spacedShaders = 0;
        for (const PlanShader& x : all) spacedShaders += (x.flags & 16) != 0;
        fprintf(f.f, "Outside zstd blocks: %u shaders as they are, %u files of shaders stored as they are\n", looseShaders, storedFiles);
        fprintf(f.f, "Compressed with deflate (from the tables that are not encrypted): %u files, %u of them files of shaders\n", (unsigned)deflated, (unsigned)deflatedShaders);
        fprintf(f.f, "Shaders with textures in spaces 1-8 (Resident Evil 2's root signatures): %u\n\n", spacedShaders);
        fprintf(f.f, "Blocks by their first letters:\n");
        for (auto& k : kinds) fprintf(f.f, "  %s %u%s%s\n", k.first.c_str(), k.second, samples.count(k.first) ? ", with shaders:" : "", samples.count(k.first) ? samples[k.first].c_str() : "");
    }
    if (p11.f) {
        if (File f{openFile(out / "plan.txt", "ab")}; f.f) fprintf(f.f, "\nDirectX 11: %u different Shader Model 4 and 5.0 shaders written to shaders.bin (%u others left out)\n", count11, other11);
        if (full) { result.error = "Disk full: cannot save the shaders"; return result; }
        if (!count11) { result.error = "No DirectX 11 shaders found in its .pak files"; return result; }
        result.shaders = count11;
        return result;
    }
    if (items.empty()) { result.error = "No shaders found in its .pak files: this game of the RE Engine is not supported yet"; return result; }
    // Root signatures with 8 open tables of textures (spaces 1-8) for every pipeline, if the game's shaders use them anywhere.
    bool spaced = false;
    for (const PlanShader& x : all) spaced |= (x.flags & 16) != 0;
    if (spaced) for (PlanShader& x : all) x.flags |= 16;

    File bin{openFile(out / "plan.bin", "wb")};
    if (!bin.f) { result.error = "Cannot write to the work folder"; return result; }
    PlanHeader head = {PLAN_MAGIC, 2, (uint32_t)all.size(), (uint32_t)ahead, (uint32_t)items.size(), 0, RULES, {}};
    bool ok = fwrite(&head, sizeof head, 1, bin.f) == 1;
    for (const fs::path& p : {library, game / "re_chunk_000.pak"}) {  // the second only says where the game is
        auto s = p.u8string();
        uint32_t n = (uint32_t)s.size();
        ok &= fwrite(&n, 4, 1, bin.f) == 1 && fwrite(s.data(), 1, n, bin.f) == n;
    }
    ok &= fwrite(all.data(), sizeof(PlanShader), all.size(), bin.f) == all.size();
    ok &= fwrite(items.data(), sizeof(PlanItem), items.size(), bin.f) == items.size();
    if (!ok) { result.error = "Disk full: cannot save the plan"; return result; }
    result.shaders = (unsigned)all.size();
    result.fresh = (unsigned)items.size();
    result.known = (unsigned)ahead;
    return result;
}
}  // namespace reengine
