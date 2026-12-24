// DirectX 9 games of any engine: every compiled shader (vs_1_0 to vs_3_0, ps_1_0 to ps_3_0) that is in the game's files, as it is
// or inside the compressed containers that the engines of those years use. No engine needs its own reader: the containers are
// found by their own headers, anywhere in a file. Ported from SCSKiller's PR #425 (GPL-3.0), written by the same author.
#pragma once
#include <windows.h>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "dx9.h"
#include "inflate.h"
#include "source.h"
#include "xnb.h"
namespace dx9any {
namespace fs = std::filesystem;
using dx9::Bytes;
using dx9::u32;

// NVIDIA's Vulkan cache holds 4 GB of a file, and what is past that is lost. At 27 KB each, the most that was measured (Garry's
// Mod: 28,045 in 720 MB), this is about 3 GB, and leaves room for what the game adds.
const size_t MOST = 110000;

// ---- one shader ----
// The length in bytes of the shader that starts at b, or 0 if what is there is not one. It has to be right down to its last
// token, so what is not a shader does not pass: only known instructions, each one with its exact number of parameters.
inline size_t parse(const uint8_t* b, size_t n) {
    static const int8_t params[] = {
        0, 2, 3, 3, 4, 3, 2, 2, 3, 3,  3, 3, 3, 3, 2, 2, 2, 3, 4, 2,  3, 3, 3, 3, 3, 1, 2, 2, 0, 0,  1, 2, 3, 3, 4, 2, 2, 4, 1, 0,
        1, 2, 0, 0, 0, 2, 2, 2, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  -1, -1, -1, -1, 1, 1, 1, 2, 2, 2,  2, 2, 2, 2, 2, -1, 3, 2, 2, 2,
        4, 5, 2, 2, 2, 2, 2, 1, 4, 3,  4, 2, 2, 5, 3, 3, 1};
    enum { VS1 = 1, PS1 = 2, ONLY1 = 4, ONLYPS = 8 };  // which instructions the first models have, and which only they or only pixel shaders have
    static const std::vector<uint8_t> kinds = [] {
        std::vector<uint8_t> k(97, 0);
        for (int i : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 19, 20, 21, 22, 23, 24, 31, 78, 79, 81}) k[i] |= VS1;
        for (int i : {0, 1, 2, 3, 4, 5, 8, 9, 18, 80, 81, 88, 89, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 82, 83, 84, 85, 86, 87}) k[i] |= PS1;
        for (int i : {64, 67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 82, 83, 84, 85, 86, 87, 89}) k[i] |= ONLY1;
        for (int i : {65, 66, 80, 88, 90, 91, 92, 93}) k[i] |= ONLYPS;
        return k;
    }();
    if (n < 12) return 0;
    const uint32_t version = u32(b);
    const unsigned major = version >> 8 & 0xFF, minor = version & 0xFF;
    const bool pixel = version >> 16 == 0xFFFF;
    if ((!pixel && version >> 16 != 0xFFFE) || major < 1 || major > 3 || minor > (major == 1 ? pixel ? 4u : 1u : major == 2 ? 1u : 0u)) return 0;
    auto kind = [](uint32_t t) { return (t >> 28 & 7) | (t >> 8 & 0x18); };
    const size_t limit = std::min<size_t>(n, 4u << 20) & ~(size_t)3;
    size_t at = 4, real = 0;
    while (at + 4 <= limit) {
        const uint32_t t = u32(b + at), op = t & 0xFFFF, stated = t >> 24 & 15;
        at += 4;
        if (t == 0xFFFF) return real ? at : 0;  // only NOPs: a few loose bytes, not a shader
        if (t & 0xA0000000) return 0;
        if (op == 0xFFFE) {  // a comment
            const size_t k = 4 * (size_t)(t >> 16 & 0x7FFF);
            if (k > limit - at) return 0;
            at += k;
            continue;
        }
        const bool phase = op == 0xFFFD;
        if (phase ? !(major == 1 && pixel) : op >= sizeof params || params[op] < 0) return 0;
        if (!phase) {
            if (major == 1 ? !(kinds[op] & (pixel ? PS1 : VS1)) : (kinds[op] & ONLY1) || (!pixel && kinds[op] & ONLYPS)) return 0;
        }
        const bool predicated = major >= 2 && t & 0x10000000;
        if (t & (major >= 2 ? 0x40000000u : 0x10000000u)) return 0;
        if (op == 81 || op == 48 || op == 47) {  // constants, with their values
            const uint32_t k = op == 47 ? 2 : 5;
            if ((major >= 2 && stated != k) || 4 * k > limit - at) return 0;
            const uint32_t to = u32(b + at);
            if (!(to & 0x80000000) || kind(to) != (op == 81 ? 2u : op == 48 ? 7u : 14u)) return 0;
            at += 4 * k;
            continue;
        }
        if (op == 31) {  // what a register is
            if ((major >= 2 && stated != 2) || limit - at < 8 || !(u32(b + at) & 0x80000000) || !(u32(b + at + 4) & 0x80000000) || kind(u32(b + at + 4)) > 19) return 0;
            at += 8;
            continue;
        }
        if (op && !phase) real++;
        if (major == 1) {
            const uint32_t k = pixel && minor == 4 && (op == 64 || op == 66) ? 2 : phase ? 0 : params[op];
            if ((stated && stated != k) || 4 * k > limit - at) return 0;
            for (uint32_t i = 0; i < k; i++) if (!(u32(b + at + 4 * i) & 0x80000000) || kind(u32(b + at + 4 * i)) > 19) return 0;
            at += 4 * k;
            continue;
        }
        if (4 * stated > limit - at) return 0;
        const size_t end = at + 4 * stated;
        int given = predicated ? -1 : 0;
        for (size_t p = at; p < end; p += 4) {
            const uint32_t v = u32(b + p);
            if (!(v & 0x80000000) || kind(v) > 19) return 0;
            given++;
            if (!(v & 0x2000)) continue;
            p += 4;  // relative: the address register comes after
            if (p >= end || !(u32(b + p) & 0x80000000)) return 0;
        }
        if (!(op == 66 ? given == 3 : op == 37 || op == 34 ? given == 2 || given == 4 : given == params[op])) return 0;
        at = end;
    }
    return 0;
}
// Every shader that starts in the first `starts` bytes of p; never one inside another
template <class F> inline void carve(const uint8_t* p, size_t n, size_t starts, F found) {
    for (size_t k = 3; k < n;) {
        const uint8_t* q = (const uint8_t*)memchr(p + k, 0xFF, n - k);  // the last byte of a version
        if (!q) return;
        k = q - p;
        if (k - 3 >= starts) return;
        if (q[-1] >= 0xFE && q[-2] >= 1 && q[-2] <= 3 && q[-3] <= 4)
            if (size_t l = parse(q - 3, n - (k - 3))) { found(q - 3, l); k += l; continue; }
        k++;
    }
}

// ---- the different shaders found, each one once: [size][shader], and the place of each one in <pack>.idx ----
struct Pack {
    FILE *f = nullptr, *g = nullptr;
    std::mutex m;
    std::set<std::pair<uint64_t, uint64_t>> seen;
    size_t pixel = 0, vertex = 0, most = MOST;
    std::map<std::string, size_t> models;
    uint64_t bytes = 0;
    bool good = true;
    bool open(const fs::path& pack) {
        f = _wfopen(pack.c_str(), L"wb");
        g = _wfopen((pack.wstring() + L".idx").c_str(), L"wb");
        if (f) setvbuf(f, nullptr, _IOFBF, 4 << 20);
        return f && g;
    }
    void close() { if (f) good = !fclose(f) && good; if (g) good = !fclose(g) && good; f = g = nullptr; }
    ~Pack() { close(); }
    size_t count() { std::lock_guard<std::mutex> lock(m); return seen.size(); }
    bool full() { return count() >= most; }
    bool add(const uint8_t* p, size_t l) {
        uint64_t a = 14695981039346656037ull, b = 7 + l;
        for (size_t k = 0; k + 4 <= l; k += 4) { uint32_t v = u32(p + k); a = (a ^ v) * 1099511628211ull; b = (b + v) * 0x9E3779B97F4A7C15ull; b ^= b >> 29; }
        std::lock_guard<std::mutex> lock(m);
        if (seen.size() >= most || !seen.insert({a, b}).second) return false;
        const uint32_t z = (uint32_t)l;
        good = good && (!g || fwrite(&bytes, 8, 1, g) == 1) && (!f || (fwrite(&z, 4, 1, f) == 1 && fwrite(p, 1, l, f) == l));
        bytes += 4 + l;
        const bool ps = p[2] == 0xFF;
        ps ? pixel++ : vertex++;
        char name[16];
        if (p[1] == 2 && p[0] == 1) snprintf(name, sizeof name, "%s_2_x", ps ? "ps" : "vs"); else snprintf(name, sizeof name, "%s_%d_%d", ps ? "ps" : "vs", p[1], p[0]);
        models[name]++;
        return true;
    }
};

// ---- a file, without reading it into memory ----
struct Mapped {
    HANDLE file = INVALID_HANDLE_VALUE, map = nullptr;
    const uint8_t* p = nullptr;
    size_t n = 0;
    explicit Mapped(const fs::path& path) {
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size = {};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart <= 0) return;
        map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (map && (p = (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0))) n = (size_t)size.QuadPart;
    }
    ~Mapped() { if (p) UnmapViewOfFile(p); if (map) CloseHandle(map); if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    Mapped(const Mapped&) = delete;
};

// ---- containers ----
const size_t BIGGEST = 256u << 20;            // what one may hold (those of Unreal Engine 3, more: they come in parts)
const long long BUDGET = 4ll << 30;           // what those of one file may hold in all
struct State {  // what is known of one file while it is read
    std::atomic<long long> budget{BUDGET};
    std::mutex m;
    std::map<std::string, size_t> unread;
    void miss(const char* why) { std::lock_guard<std::mutex> lock(m); unread[why]++; }
};
inline bool endsWith(const std::string& s, const char* t) { const size_t l = strlen(t); return s.size() >= l && !s.compare(s.size() - l, l, t); }
inline std::string extension(const std::string& name) { const size_t dot = name.find_last_of("./\\"); return dot == std::string::npos || name[dot] != '.' ? "" : name.substr(dot); }
inline std::string low(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; }
inline const std::set<std::string>& media() {
    static const std::set<std::string> s = {".dds", ".tga", ".png", ".jpg", ".jpeg", ".bmp", ".gif", ".tif", ".tiff", ".psd", ".ktx", ".wav", ".ogg", ".mp3", ".wma", ".xma", ".bik", ".bk2",
        ".avi", ".wmv", ".mp4", ".ttf", ".otf", ".fsb", ".bnk", ".wem", ".xwb", ".xsb", ".flac", ".txt", ".lua", ".xml"};
    return s;
}
// A chunk of Unreal Engine 3: the tag, the size of its blocks, both sizes, both sizes of each block, and the blocks (LZO or zlib).
// False if it is not one. `end`: where it ends.
template <class F> inline bool chunk(const uint8_t* p, size_t n, State& s, size_t& end, F out) {
    if (n < 24) return false;
    const uint64_t block = u32(p + 4), packed = u32(p + 8), size = u32(p + 12);
    if (block < 0x4000 || block > 0x400000 || block & (block - 1) || !size || !packed || packed > n) return false;
    const uint64_t count = (size + block - 1) / block, table = 16 + 8 * count;
    if (table + packed > n) return false;
    uint64_t a = 0, z = 0;
    for (uint64_t k = 0; k < count; k++) {
        const uint64_t c = u32(p + 16 + 8 * k), u = u32(p + 20 + 8 * k);
        if (!c || !u || u > block) return false;
        a += c;
        z += u;
    }
    if (a != packed || z != size) return false;
    end = (size_t)(table + packed);
    const size_t part = 64u << 20, keep = 4u << 20;  // a shader may go on from one part into the next
    Bytes b;
    const uint8_t* q = p + table;
    for (uint64_t k = 0; k < count; k++) {
        const size_t c = u32(p + 16 + 8 * k), u = u32(p + 20 + 8 * k), at = b.size();
        b.resize(at + u);
        if (!zlib::unpack(q, c, &b[at], u) && !dx9::lzo(q, c, &b[at], u)) { s.miss("Unreal Engine 3 chunks compressed in a format that is not known"); b.resize(at); break; }
        q += c;
        if (b.size() >= part + keep) {
            out(b.data(), b.size(), part);
            b.erase(b.begin(), b.begin() + part);
            if ((s.budget -= part) <= 0) return true;
        }
    }
    s.budget -= (long long)b.size();
    if (!b.empty()) out(b.data(), b.size(), b.size());
    return true;
}
// Every container that starts between `from` and `to` of a file. `out` gets what is inside, and how much of it to look at.
template <class F> inline void containers(const uint8_t* p, size_t n, size_t from, size_t to, State& s, const std::atomic<bool>& stop, F out) {
    static const std::vector<bool> leads = [] { std::vector<bool> l(256); l['P'] = l[0xC1] = l['L'] = l[0x78] = true; return l; }();
    static const std::vector<uint8_t> lead(leads.begin(), leads.end());
    Bytes b;
    size_t covered = 0;
    for (size_t i = from; i < to && i + 8 <= n && s.budget > 0; i++) {
        if (!lead[p[i]]) continue;
        if (!(i & 0xFFF) && stop) return;
        const uint8_t* q = p + i;
        const size_t left = n - i;
        if (*q == 0x78) {  // zlib
            if (i < covered || (q[1] != 0x01 && q[1] != 0x5E && q[1] != 0x9C && q[1] != 0xDA)) continue;
            const int type = q[2] >> 1 & 3;
            if (type == 3 || (type == 0 && (uint16_t)(q[3] | q[4] << 8) != (uint16_t)~(q[5] | q[6] << 8))) continue;
            size_t end = 0;
            const bool good = zlib::open(q + 2, left - 2, b, BIGGEST, end);
            if (b.size() < 64) continue;
            s.budget -= (long long)b.size();
            if (good) covered = i + 2 + end;
            out(b.data(), b.size(), b.size());
            continue;
        }
        const uint32_t tag = u32(q);
        if (tag == 0x9E2A83C1) {
            size_t end = 0;
            if (chunk(q, left, s, end, out)) covered = std::max(covered, i + end);
        } else if (tag == 0x04034B50 && left > 30) {  // zip: the entries packed with deflate
            const unsigned flags = q[6] | q[7] << 8, method = q[8] | q[9] << 8, name = q[26] | q[27] << 8, extra = q[28] | q[29] << 8;
            size_t packed = u32(q + 18), size = u32(q + 22), data = 30 + (size_t)name + extra, end = 0;
            if (method != 8 || flags & 1 || packed == 0xFFFFFFFF || size == 0xFFFFFFFF || size > BIGGEST || data >= left) continue;
            if (media().count(extension(low(std::string((const char*)q + 30, name))))) continue;
            const bool sized = packed || !(flags & 8);
            if (!sized) packed = std::min(left - data, BIGGEST);
            if (!packed || packed > left - data) continue;
            const bool good = zlib::open(q + data, packed, b, sized && size ? size : BIGGEST, end);
            if (b.size() < 64) continue;
            s.budget -= (long long)b.size();
            if (good) covered = std::max(covered, i + data + (sized ? packed : end));
            out(b.data(), b.size(), b.size());
        } else if (tag == 0x414D5A4C && left > 22) {  // Valve's LZMA
            const size_t packed = u32(q + 8);
            if (packed > left - 17 || !source::lzma(q, 17 + packed, b) || b.size() < 64) continue;
            s.budget -= (long long)b.size();
            covered = std::max(covered, i + 17 + packed);
            out(b.data(), b.size(), b.size());
        }
    }
}
// ---- the packs of the Evolution Engine (The Darkness II): <name>.cache, and what is in it in <name>.toc ----
inline bool lzf(const uint8_t* s, size_t n, uint8_t* d, size_t size) {
    size_t i = 0, o = 0;
    while (i < n) {
        const unsigned c = s[i++];
        if (c < 32) {
            const size_t k = c + 1;
            if (k > size - o || k > n - i) return false;
            memcpy(d + o, s + i, k);
            i += k;
            o += k;
            continue;
        }
        size_t l = c >> 5, back = (c & 31) << 8;
        if (i >= n) return false;
        if (l == 7) { l += s[i++]; if (i >= n) return false; }
        back += s[i++] + 1;
        l += 2;
        if (l > size - o || back > o) return false;
        for (; l; l--, o++) d[o] = d[o - back];
    }
    return o == size;
}
inline bool evolution(const fs::path& cache, Bytes& toc) {
    if (low(extension(cache.filename().string())) != ".cache") return false;
    toc = dx9::read(fs::path(cache).replace_extension(L".toc"));
    return toc.size() >= 8 && toc.size() <= 64u << 20 && u32(&toc[0]) == 0x1867C64E && (u32(&toc[4]) == 16 || u32(&toc[4]) == 20);
}
template <class F> inline void evolve(const uint8_t* p, size_t n, const Bytes& toc, State& s, const std::atomic<bool>& stop, F out) {
    Bytes b;
    for (size_t at = 8; at + 96 <= toc.size() && !stop && s.budget > 0; at += 96) {
        const uint8_t* e = &toc[at];
        int64_t place, date;
        memcpy(&place, e, 8);
        memcpy(&date, e + 8, 8);
        const int64_t stored = (int32_t)u32(e + 16), size = (int32_t)u32(e + 20);
        if (place < 0 || !date || stored <= 0 || size <= 0 || stored > size || size > (int64_t)BIGGEST || place + stored > (int64_t)n) continue;
        const std::string kind = extension(low(std::string((const char*)e + 32, strnlen((const char*)e + 32, 64))));
        if (media().count(kind)) continue;
        const uint8_t* q = p + place;
        if (stored == size) { out(q, (size_t)size, (size_t)size); continue; }
        b.assign((size_t)size, 0);
        size_t i = 0, o = 0;
        while (o < b.size() && i + 8 <= (size_t)stored) {
            const bool other = q[i] > 0x7F;  // Oodle, which is not read
            auto be = [&](size_t x) { return (uint32_t)q[x] << 24 | q[x + 1] << 16 | q[x + 2] << 8 | q[x + 3]; };
            const size_t in = other ? be(i) >> 2 & 0xFFFFFF : q[i] << 8 | q[i + 1], whole = other ? be(i + 4) >> 5 & 0xFFFFFF : q[i + 2] << 8 | q[i + 3];
            i += other ? 8 : 4;
            if (!in || !whole || in > 0x40000 || in > (size_t)stored - i || whole > b.size() - o) break;
            if (other) s.miss("blocks of the Evolution Engine packed with Oodle");
            else if (in == whole) memcpy(&b[o], q + i, in);
            else if (!lzf(q + i, in, &b[o], whole)) break;
            i += in;
            o += whole;
        }
        s.budget -= (long long)o;
        if (o) out(b.data(), o, o);
    }
}

// ---- which files ----
struct File { fs::path path; uint64_t size; std::string rel; int order; };  // order: 0 shaders by their name, 1 programs, 2 the rest
inline bool notGameDll(const std::string& name) {  // runtimes and helpers: their shaders are not the game's
    for (const char* k : {"d3dx9", "d3dx10", "d3dx11", "d3dcompiler", "d3d8", "d3d9", "d3d10", "d3d11", "d3d12", "dxgi", "xinput", "x3daudio", "xaudio", "xapofx", "physx", "nvcuda", "cudart", "binkw", "bink2",
                          "fmod", "openal", "steam_api", "steamclient", "galaxy", "msvc", "vcruntime", "mfc", "ucrtbase", "api-ms-", "libcef", "chrome_elf", "libegl", "libglesv2", "dbghelp", "nvapi", "atiadl",
                          "awesomium", "icu", "mono", "reshade", "enb", "dinput", "opengl32", "vulkan-1", "sdl", "dsound", "winmm", "version", "discord", "gameoverlay", "eossdk", "eos"})
        if (!name.compare(0, strlen(k), k)) return true;
    return false;
}
inline bool installers(const std::string& folder) {
    for (const char* k : {"_commonredist", "redist", "redistributables", "directx", "dxsetup", "vcredist", "__installer", "installers"}) if (folder == k) return true;
    return false;
}
inline std::string narrow(const std::wstring& w) { std::string s; for (wchar_t c : w) s += c < 128 ? (char)c : '?'; return s; }
inline std::vector<File> files(const fs::path& game, int deep = 8) {
    static const std::set<std::string> never = {".pdb", ".bk2", ".bik", ".usm", ".mp4", ".webm", ".wem", ".bnk", ".ogg", ".wav", ".mp3", ".fsb", ".xwm", ".awc", ".mkv", ".avi", ".wmv", ".flac", ".opus", ".png", ".jpg",
        ".jpeg", ".dds", ".tga", ".bmp", ".ttf", ".otf", ".tfc", ".wma", ".xwb", ".mov", ".ogv", ".txt", ".log", ".ini", ".cfg", ".xml", ".html", ".htm", ".json", ".url", ".ico", ".chm", ".pdf", ".rtf", ".dxvk-cache"};
    static const std::set<std::string> shaders = {".fxo", ".fxc", ".cso", ".vcs", ".sdp", ".vso", ".pso", ".vsh", ".psh", ".xnb", ".fxb", ".sha", ".shd"};
    std::vector<File> r;
    std::error_code e;
    const size_t skip = game.wstring().size() + 1;
    for (fs::recursive_directory_iterator i(game, fs::directory_options::skip_permission_denied, e), end; !e && i != end; i.increment(e)) {
        std::error_code x;
        const std::string name = low(narrow(i->path().filename().wstring()));
        if (i->is_directory(x)) { if (i.depth() >= deep || installers(name)) i.disable_recursion_pending(); continue; }
        if (!i->is_regular_file(x)) continue;
        const uint64_t size = i->file_size(x);
        const std::string kind = extension(name);
        const bool dll = kind == ".dll";
        if (x || size < 64 || never.count(kind) || (dll && notGameDll(name))) continue;
        const std::string rel = low(narrow(i->path().wstring().substr(skip)));
        r.push_back({i->path(), size, rel, shaders.count(kind) || rel.find("shader") != std::string::npos ? 0 : dll || kind == ".exe" ? 1 : 2});
    }
    std::sort(r.begin(), r.end(), [](const File& a, const File& b) { return a.order != b.order ? a.order < b.order : a.order == 2 && a.size != b.size ? a.size < b.size : a.rel < b.rel; });
    return r;
}

// The engine, by a file that only it has. It is only a name: all of them are read in the same way.
inline std::string engine(const fs::path& game, const fs::path& exe) {
    std::set<std::string> kinds, names, folders, beside;
    const std::string bin = low(narrow(exe.parent_path().wstring()));
    std::error_code e;
    bool cooked = false, arc = false, sdp = false, upk = false, bundle = false, vcs = false;
    const size_t skip = game.wstring().size() + 1;
    for (fs::recursive_directory_iterator i(game, fs::directory_options::skip_permission_denied, e), end; !e && i != end; i.increment(e)) {
        std::error_code x;
        const std::string name = low(narrow(i->path().filename().wstring()));
        const bool top = i.depth() == 0;
        if (i->is_directory(x)) {
            if (i.depth() >= 3) i.disable_recursion_pending();
            if (top) folders.insert(name);
            cooked |= i.depth() <= 1 && !name.compare(0, 8, "cookedpc");
            continue;
        }
        const std::string kind = extension(name);
        kinds.insert(kind);
        names.insert(name);
        if (low(narrow(i->path().parent_path().wstring())) == bin) beside.insert(name);
        upk |= kind == ".upk";
        vcs |= kind == ".vcs" || endsWith(name, "_dir.vpk");
        sdp |= !name.compare(0, 13, "shaderpackage");
        bundle |= kind == ".bundle" && !name.compare(0, 4, "all_");
        cooked |= low(narrow(i->path().wstring().substr(skip))) == "engine\\config\\baseengine.ini";
        if (kind == ".arc" && !arc) if (FILE* f = _wfopen(i->path().c_str(), L"rb")) { char h[4] = {}; arc = fread(h, 1, 4, f) == 4 && !memcmp(h, "ARC", 4); fclose(f); }
    }
    auto has = [&](const char* k) { return kinds.count(k) > 0; };
    auto starts = [](const std::set<std::string>& s, const std::string& p) { auto i = s.lower_bound(p); return i != s.end() && !i->compare(0, p.size(), p); };
    if (upk || cooked) return "Unreal Engine 3";
    if (starts(folders, "contentbaked") && (has(".blk") || has(".bsm"))) return "Unreal Engine 2.5";
    if (has(".ukx") || (has(".utx") && has(".u"))) return "Unreal Engine 2";
    if (vcs || names.count("shaderapidx9.dll")) return "Source";
    if (has(".sdp") || sdp || has(".bsa") || starts(names, "nidx9renderer")) return "Gamebryo";
    if (arc) return "MT Framework";
    if (names.count("cryrenderd3d9.dll") || names.count("crysystem.dll")) return "CryEngine 2";
    if (starts(beside, "microsoft.xna.framework") || has(".xnb")) return "XNA";
    if (beside.count("data.win")) return "GameMaker";
    if (starts(beside, "ogremain")) return "Ogre";
    if (has(".ttarch") || has(".ttarch2")) return "Telltale Tool";
    if (has(".arch00") || has(".arch01")) return "LithTech Jupiter EX";
    if (has(".rez")) return "LithTech";
    if (has(".forge")) return "Anvil";
    if (has(".fbrb")) return "Frostbite 1";
    if (has(".rpf")) return "RAGE";
    if (has(".iwd") || (has(".ff") && has(".iwi"))) return "IW engine";
    if (has(".gro")) return "Serious Engine";
    if (bundle) return "Diesel";
    if (has(".rpack")) return "Chrome Engine";
    if (folders.count("cache.windows") && has(".toc")) return "Evolution Engine";
    if (beside.count("acsetup.cfg") || has(".ags")) return "Adventure Game Studio";
    if (beside.count("mmfs2.dll")) return "Clickteam Fusion";
    if (folders.count("adobe air") || (has(".swf") && folders.count("meta-inf"))) return "Adobe AIR";
    if (folders.count("renpy")) return "Ren'Py";
    if (has(".vshaders") || has(".vtex")) return "Vision";
    return "DirectX 9";
}

// ---- which program ----
struct Imports { int bits = 0; std::set<std::string> dlls; };
inline Imports imports(const fs::path& path) {
    Imports r;
    Mapped m(path);
    const uint8_t* b = m.p;
    if (!b || m.n < 0x200 || b[0] != 'M' || b[1] != 'Z') return r;
    const size_t pe = u32(b + 60);
    if (pe > m.n - 0x100 || memcmp(b + pe, "PE\0", 4)) return r;
    const unsigned machine = b[pe + 4] | b[pe + 5] << 8, parts = b[pe + 6] | b[pe + 7] << 8, header = b[pe + 20] | b[pe + 21] << 8;
    r.bits = machine == 0x14C ? 32 : machine == 0x8664 ? 64 : 0;
    if (!r.bits) return r;
    const size_t folders = pe + 24 + (r.bits == 64 ? 112 : 96), table = pe + 24 + header;
    if (table + 40ull * parts > m.n || folders + 14 * 8 > m.n) return r;
    auto place = [&](uint32_t at) -> size_t {
        for (unsigned i = 0; i < parts; i++) {
            const uint8_t* s = b + table + 40 * i;
            const uint32_t va = u32(s + 12), size = u32(s + 16);
            if (at >= va && at - va < size) return (size_t)u32(s + 20) + (at - va);
        }
        return m.n;
    };
    auto list = [&](int which, size_t step, size_t name) {  // the DLLs it asks for, now or when it first uses them
        const uint32_t at = u32(b + folders + 8 * which);
        if (!at) return;
        for (size_t p = place(at), k = 0; k < 2000 && p < m.n && m.n - p > step; p += step, k++) {
            const uint32_t n = u32(b + p + name);
            if (!n) return;
            const size_t q = place(n);
            if (q >= m.n) return;
            r.dlls.insert(low(std::string((const char*)b + q, strnlen((const char*)b + q, std::min<size_t>(m.n - q, 260)))));
        }
    };
    list(1, 20, 12);
    list(13, 32, 4);
    return r;
}
// `newer`: it also has a mode of a later DirectX. `bin`: where Source keeps the DLL that draws, if it is that engine.
struct Found { std::wstring exe, bin; int bits = 0; std::string newer; };
inline bool notTheGame(const std::string& n) {
    for (const char* k : {"crash", "unins", "redist", "setup", "vc_", "easyanticheat", "beservice", "report", "install", "update", "patch", "helper", "cefprocess", "dotnet", "prereq", "7za", "srcds", "dedicated", "server",
                          "touchup", "cleanup", "activation", "vconsole", "benchmarktool"})
        if (n.find(k) != std::string::npos) return true;
    return false;
}
inline bool secondary(const std::string& n) {  // only if there is no other
    for (const char* k : {"launcher", "launch", "config", "settings", "editor", "tool", "viewer", "test", "sdk", "hammer", "compiler"}) if (n.find(k) != std::string::npos) return true;
    return false;
}
// The program of a game that draws with DirectX 9: it, or one of the game's own DLLs next to it, asks for d3d9.dll. One of 64 bits
// that also has DirectX 10 or later is left out, as that is what it uses; one of 32 bits is taken for its DirectX 9 mode.
inline bool find(const fs::path& game, Found& best) {
    std::error_code e;
    std::map<std::wstring, std::vector<std::pair<std::wstring, uint64_t>>> exes;  // by folder
    std::map<std::wstring, std::vector<std::wstring>> dlls;
    for (fs::recursive_directory_iterator i(game, fs::directory_options::skip_permission_denied, e), end; !e && i != end; i.increment(e)) {
        std::error_code x;
        const std::string name = low(narrow(i->path().filename().wstring()));
        if (i->is_directory(x)) { if (i.depth() >= 3 || installers(name)) i.disable_recursion_pending(); continue; }
        const std::string kind = extension(name);
        const std::wstring in = i->path().parent_path().wstring();
        if (kind == ".exe" && !notTheGame(name)) exes[in].push_back({i->path().filename().wstring(), i->file_size(x)});
        else if (kind == ".dll" && !notGameDll(name)) dlls[in].push_back(i->path().wstring());
    }
    const size_t skip = game.wstring().size() + 1;
    unsigned long long score = 0;
    for (auto& folder : exes) {
        // Source: the DLL that draws is in a folder of its own
        std::wstring bin;
        int bits = 0;
        for (const wchar_t* b : {L"bin\\win64", L"bin\\x64", L"bin"}) {
            const fs::path dll = fs::path(folder.first) / b / L"shaderapidx9.dll";
            std::error_code x;
            if (fs::exists(dll, x)) { bin = b; bits = imports(dll).bits; break; }
        }
        std::set<std::string> around;
        if (bin.empty()) for (auto& d : dlls[folder.first]) { const Imports m = imports(d); around.insert(m.dlls.begin(), m.dlls.end()); }
        for (auto& x : folder.second) {
            const fs::path path = fs::path(folder.first) / x.first;
            Imports m = imports(path);
            if (!m.bits) continue;
            Found f;
            f.bits = m.bits;
            f.exe = path.wstring().substr(skip);
            if (!bin.empty()) {
                if (m.bits != bits) continue;
                f.bin = bin;
            } else {
                const bool own = m.dlls.count("d3d9.dll") > 0;
                m.dlls.insert(around.begin(), around.end());
                const bool twelve = m.dlls.count("d3d12.dll") > 0, eleven = m.dlls.count("d3d11.dll") > 0, ten = m.dlls.count("d3d10.dll") || m.dlls.count("d3d10_1.dll");
                bool nine = m.dlls.count("d3d9.dll") > 0;
                if (twelve || ((eleven || ten) && m.bits == 64)) continue;
                f.newer = eleven ? "DirectX 11" : ten ? "DirectX 10" : "";
                if (f.newer.empty() && (own || !nine) && x.second < 400u << 20) {  // those it may ask for by their name while it runs
                    const dx9::Program p = dx9::look(path);
                    if (!nine && p.newer) continue;
                    nine |= p.nine;
                    if (p.newer) { if (m.bits == 64) continue; f.newer = "DirectX 10 or 11"; }
                }
                if (!nine) continue;
            }
            const unsigned long long points = std::min<unsigned long long>(x.second, 1ull << 40) + 1 + (secondary(low(narrow(x.first))) ? 0 : 1ull << 41);
            if (points > score) { score = points; best = f; }
        }
    }
    return score > 0;
}

// ---- reading a game ----
struct Report { std::vector<std::string> log; size_t files = 0, unread = 0; uint64_t bytes = 0; };
// Every file, or, for a quick look, only those most likely to have shaders, until there are `enough`.
inline Report read(const std::vector<File>& list, Pack& pack, const std::atomic<bool>& cancel, const std::function<void(size_t)>& tell, uint64_t quick = 0, size_t enough = 0) {
    Report r;
    std::mutex m;
    struct Job { size_t file; size_t from, to; };
    struct One { std::unique_ptr<Mapped> data; State state; std::atomic<size_t> left{0}, found{0}; Bytes toc; bool opened = false; std::mutex m; };
    std::vector<std::unique_ptr<One>> all;
    std::vector<Job> jobs;
    const size_t part = 64u << 20;
    uint64_t total = 0;
    for (size_t i = 0; i < list.size(); i++) {
        if (quick && (total > quick || (list[i].order == 2))) break;
        total += list[i].size;
        all.push_back(std::make_unique<One>());
        const bool whole = endsWith(list[i].rel, ".cache") || endsWith(list[i].rel, ".xnb");
        size_t n = 0;
        for (uint64_t at = 0; at < list[i].size; at += part, n++) { jobs.push_back({i, (size_t)at, whole ? (size_t)list[i].size : (size_t)std::min<uint64_t>(list[i].size, at + part)}); if (whole) { n = 1; break; } }
        all[i]->left = n;
    }
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    auto work = [&] {
        for (size_t j; !stop && (j = next++) < jobs.size();) {
            if (cancel || pack.full() || (enough && pack.count() >= enough)) { stop = true; break; }
            const Job& job = jobs[j];
            One& one = *all[job.file];
            const File& file = list[job.file];
            {
                std::lock_guard<std::mutex> lock(one.m);
                if (!one.opened) { one.opened = true; one.data = std::make_unique<Mapped>(file.path); if (!one.data->p) one.state.miss("the file could not be opened"); }
            }
            auto take = [&](const uint8_t* p, size_t n, size_t starts) { carve(p, n, starts, [&](const uint8_t* q, size_t l) { if (pack.add(q, l)) one.found++; }); };
            const uint8_t* p = one.data->p;
            const size_t n = one.data->n;
            if (p) try {
                bool read = false;
                if (evolution(file.path, one.toc)) {
                    if (narrow(file.path.stem().wstring()).find("Texture") == std::string::npos) evolve(p, n, one.toc, one.state, stop, take);
                    read = true;
                } else if (endsWith(file.rel, ".xnb")) {
                    Bytes b;
                    try { b = xnb::effect(Bytes(p, p + n)); } catch (std::runtime_error&) { one.state.miss("an XNA effect that could not be unpacked"); read = true; }
                    if (!b.empty()) { take(b.data(), b.size(), b.size()); read = true; }
                }
                if (!read) {
                    const size_t to = std::min(n, job.to);
                    if (job.from < to) { take(p + job.from, n - job.from, to - job.from); containers(p, n, job.from, to, one.state, stop, take); }
                }
            } catch (std::bad_alloc&) { one.state.miss("not enough memory"); }
            if (--one.left) continue;
            one.data.reset();
            if (one.state.budget <= 0) one.state.miss("more than 4 GB to unpack: the rest was not read");
            {
                std::lock_guard<std::mutex> lock(m);
                r.files++;
                r.bytes += file.size;
                if (one.found) r.log.push_back(std::to_string(one.found) + " from " + file.rel);
                r.unread += !one.state.unread.empty();
                for (auto& x : one.state.unread) r.log.push_back("Not read whole: " + file.rel + " (" + std::to_string(x.second) + " " + x.first + ")");
            }
            tell(++done);
        }
    };
    std::vector<std::thread> t;
    for (unsigned i = 0; i < std::min(8u, std::max(1u, std::thread::hardware_concurrency())); i++) t.emplace_back(work);
    for (auto& x : t) x.join();
    return r;
}
}  // namespace dx9any
