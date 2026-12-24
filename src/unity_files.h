// Reads the shaders of any Unity game whose files are not encrypted (Unity 5.3 to 6), without other programs: the
// plain asset files and the UnityFS bundles. Files are only read.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "dxbc.h"
#include "unity_blob.h"

namespace unity {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

// LZMA with its 5 bytes of properties in front and a known size, as bundles have it. False if the data is damaged.
inline bool lzma(const uint8_t* in, size_t size, uint8_t* out, size_t plain) {
    if (size < 10 || in[0] >= 225) return false;
    unsigned lc = in[0] % 9, lp = in[0] / 9 % 5, pb = in[0] / 45;
    if (lc + lp > 8) return false;
    const uint8_t *p = in + 5, *end = in + size;
    if (*p++) return false;
    uint32_t range = 0xffffffff, code = 0;
    for (int i = 0; i < 4; i++) code = code << 8 | *p++;
    std::vector<uint16_t> probs(1846 + ((size_t)768 << (lc + lp)) + 1024, 1024);
    // Where each table starts.
    enum { MATCH = 0, REP = 192, REP0 = 204, REP1 = 216, REP2 = 228, REP0L = 240, SLOT = 432, SPECIAL = 688, ALIGN = 816, LEN = 832, REPLEN = 1346, LIT = 1860 };
    bool bad = false;
    auto normal = [&] { if (range < 1u << 24) { if (p >= end) { bad = true; return; } range <<= 8; code = code << 8 | *p++; } };
    auto bit = [&](size_t at) -> unsigned {
        uint16_t& v = probs[at];
        uint32_t bound = (range >> 11) * v;
        unsigned b;
        if (code < bound) { range = bound; v += (2048 - v) >> 5; b = 0; }
        else { range -= bound; code -= bound; v -= v >> 5; b = 1; }
        normal();
        return b;
    };
    auto tree = [&](size_t at, int bits) { unsigned m = 1; for (int i = 0; i < bits; i++) m = m * 2 + bit(at + m); return m - (1u << bits); };
    auto back = [&](size_t at, int bits) { unsigned m = 1, v = 0; for (int i = 0; i < bits; i++) { unsigned b = bit(at + m); m = m * 2 + b; v |= b << i; } return v; };
    auto length = [&](size_t at, unsigned pos) -> unsigned {
        if (!bit(at)) return tree(at + 2 + pos * 8, 3);
        if (!bit(at + 1)) return 8 + tree(at + 130 + pos * 8, 3);
        return 16 + tree(at + 258, 8);
    };
    size_t o = 0;
    unsigned state = 0;
    uint32_t rep[4] = {0, 0, 0, 0};
    while (o < plain && !bad) {
        unsigned pos = (unsigned)o & ((1u << pb) - 1);
        if (!bit(MATCH + state * 16 + pos)) {
            unsigned before = o ? out[o - 1] : 0, m = 1;
            size_t base = LIT + (size_t)768 * ((((unsigned)o & ((1u << lp) - 1)) << lc) + (before >> (8 - lc)));
            if (state >= 7) {
                if (rep[0] >= o) return false;
                unsigned match = out[o - rep[0] - 1];
                do {
                    unsigned mb = match >> 7 & 1, b = bit(base + ((1 + mb) << 8) + m);
                    match <<= 1;
                    m = m * 2 + b;
                    if (mb != b) break;
                } while (m < 256);
            }
            while (m < 256) m = m * 2 + bit(base + m);
            out[o++] = (uint8_t)m;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned len;
        if (bit(REP + state)) {
            if (!o) return false;
            if (!bit(REP0 + state)) {
                if (!bit(REP0L + state * 16 + pos)) {
                    if (rep[0] >= o) return false;
                    out[o] = out[o - rep[0] - 1];
                    o++;
                    state = state < 7 ? 9 : 11;
                    continue;
                }
            } else {
                uint32_t d;
                if (!bit(REP1 + state)) d = rep[1];
                else {
                    if (!bit(REP2 + state)) d = rep[2];
                    else { d = rep[3]; rep[3] = rep[2]; }
                    rep[2] = rep[1];
                }
                rep[1] = rep[0];
                rep[0] = d;
            }
            len = length(REPLEN, pos);
            state = state < 7 ? 8 : 11;
        } else {
            rep[3] = rep[2]; rep[2] = rep[1]; rep[1] = rep[0];
            len = length(LEN, pos);
            state = state < 7 ? 7 : 10;
            unsigned slot = tree(SLOT + (len < 4 ? len : 3) * 64, 6);
            if (slot < 4) rep[0] = slot;
            else {
                int direct = (int)(slot >> 1) - 1;
                uint32_t d = (2 | (slot & 1)) << direct;
                if (slot < 14) d += back(SPECIAL + d - slot, direct);
                else {
                    uint32_t v = 0;
                    for (int i = 0; i < direct - 4; i++) {
                        range >>= 1;
                        uint32_t t = code >= range;
                        if (t) code -= range;
                        normal();
                        v = v << 1 | t;
                    }
                    d += (v << 4) + back(ALIGN, 4);
                }
                rep[0] = d;
                if (d == 0xffffffff) return false;  // end mark before the end
            }
        }
        len += 2;
        if (rep[0] >= o || len > plain - o) return false;
        for (; len--; o++) out[o] = out[o - rep[0] - 1];
    }
    return !bad && o == plain;
}

// A file, or one of the files inside a bundle.
struct Source {
    virtual ~Source() {}
    uint64_t size = 0;
    virtual void read(uint64_t at, uint8_t* to, size_t n) = 0;
    Bytes get(uint64_t at, uint64_t n) {
        if (at > size || n > size - at || n > 1u << 30) throw std::runtime_error("truncated file");
        Bytes b((size_t)n);
        if (n) read(at, b.data(), b.size());
        return b;
    }
};
struct Plain : Source {
    std::ifstream f;
    explicit Plain(const fs::path& p) : f(p, std::ios::binary) {
        if (!f) throw std::runtime_error("cannot open");
        size = fs::file_size(p);
    }
    void read(uint64_t at, uint8_t* to, size_t n) override {
        f.seekg((std::streamoff)at);
        if (!f.read((char*)to, (std::streamsize)n)) { f.clear(); throw std::runtime_error("read error"); }
    }
};

struct Reader {
    const uint8_t* d; size_t n, at = 0; bool big;
    Reader(const Bytes& b, bool be) : d(b.data()), n(b.size()), big(be) {}
    void need(uint64_t k) const { if (k > n - at) throw std::runtime_error("truncated index"); }
    uint64_t num(int k) { need(k); uint64_t v = 0; for (int i = 0; i < k; i++) v |= (uint64_t)d[at + i] << 8 * (big ? k - 1 - i : i); at += k; return v; }
    uint32_t u32() { return (uint32_t)num(4); }
    void skip(uint64_t k) { need(k); at += (size_t)k; }
    std::string text() { std::string s; while (char c = (char)num(1)) s += c; return s; }
    void align(size_t k) { size_t to = (at + k - 1) / k * k; skip(to - at); }
};

struct Bundle {
    struct Block { uint64_t at, from; uint32_t size, plain; int method; };  // `from`: position once unpacked
    struct Node { std::string name; uint64_t at, size; };
    Plain file;
    std::vector<Block> blocks;
    std::vector<Node> nodes;
    size_t cached = ~(size_t)0;
    Bytes cache;

    static void unpack(int method, const Bytes& in, Bytes& out) {
        bool ok = method == 0 ? in.size() == out.size() : method == 1 ? lzma(in.data(), in.size(), out.data(), out.size())
                : method == 2 || method == 3 ? blob::lz4(in.data(), in.size(), out.data(), out.size()) : false;
        if (!ok) throw std::runtime_error(method > 3 ? "unknown compression" : "damaged or encrypted block");
        if (!method) out = in;
    }
    explicit Bundle(const fs::path& p) : file(p) {
        Bytes h = file.get(0, std::min<uint64_t>(file.size, 512));
        Reader r(h, true);
        if (r.text() != "UnityFS") throw std::runtime_error("unknown bundle");
        uint32_t version = r.u32();
        r.text(); r.text();
        r.skip(8);
        uint32_t packed = r.u32(), plain = r.u32(), flags = r.u32();
        if (version >= 7) r.align(16);
        if (packed > 256u << 20 || plain > 256u << 20) throw std::runtime_error("damaged bundle");
        uint64_t data = r.at;
        Bytes info = file.get(flags & 0x80 ? file.size - std::min<uint64_t>(file.size, packed) : data, packed), list(plain);
        if (!(flags & 0x80)) data += packed;
        if (flags & 0x200) data = (data + 15) & ~15ull;
        unpack(flags & 0x3f, info, list);
        Reader i(list, true);
        i.skip(16);
        uint64_t from = 0;
        for (uint32_t n = i.u32(); n--;) {
            Block b;
            b.plain = i.u32(); b.size = i.u32(); b.method = (int)(i.num(2) & 0x3f);
            b.at = data; b.from = from;
            if (b.plain > 2000u << 20) throw std::runtime_error("block too big");
            data += b.size; from += b.plain;
            blocks.push_back(b);
        }
        for (uint32_t n = i.u32(); n--;) {
            Node d;
            d.at = i.num(8); d.size = i.num(8);
            i.skip(4);
            d.name = i.text();
            if (d.at > from || d.size > from - d.at) throw std::runtime_error("damaged bundle");
            nodes.push_back(d);
        }
    }
    void read(uint64_t at, uint8_t* to, size_t n) {
        auto it = std::upper_bound(blocks.begin(), blocks.end(), at, [](uint64_t v, const Block& b) { return v < b.from; });
        for (size_t i = it - blocks.begin(); n; i++) {
            if (!i || i > blocks.size()) throw std::runtime_error("truncated bundle");
            const Block& b = blocks[i - 1];
            if (cached != i) {
                cached = ~(size_t)0;
                Bytes out(b.plain);
                unpack(b.method, file.get(b.at, b.size), out);
                cache.swap(out);
                cached = i;
            }
            size_t skip = (size_t)(at - b.from), k = std::min(n, cache.size() - skip);
            memcpy(to, cache.data() + skip, k);
            to += k; at += k; n -= k;
        }
    }
};
struct Inside : Source {
    std::shared_ptr<Bundle> bundle;
    uint64_t start;
    Inside(std::shared_ptr<Bundle> b, const Bundle::Node& n) : bundle(std::move(b)), start(n.at) { size = n.size; }
    void read(uint64_t at, uint8_t* to, size_t n) override { bundle->read(start + at, to, n); }
};

struct Object { uint64_t at; uint32_t size; int type; };
enum { SHADER = 48, COMPUTE = 72 };

// The shaders listed in the index of an asset file, or the objects of another type. False if it is another kind of file.
inline bool list(Source& s, std::vector<Object>& out, std::string* unityVersion = nullptr, int wanted = -1) {
    if (s.size < 64) return false;
    Bytes h = s.get(0, 48);
    Reader r(h, true);
    uint64_t meta = r.u32(), total = r.u32(), data;
    uint32_t version = r.u32();
    data = r.u32();
    bool big = r.num(1) != 0;
    size_t start = 20;
    if (version >= 22) { r.at = 20; meta = r.u32(); total = r.num(8); data = r.num(8); start = 48; }
    if (version < 15 || version > 30 || total != s.size || meta > s.size - start || data > s.size || meta > 512u << 20) return false;
    Bytes b = s.get(start, meta);
    Reader i(b, big);
    std::string name = i.text();
    if (unityVersion && unityVersion->empty()) *unityVersion = name;
    i.skip(4);
    bool trees = i.num(1) != 0;
    std::vector<int> types;
    for (uint32_t n = i.u32(); n--;) {
        int type = (int)i.u32();
        if (version >= 16) i.skip(version >= 17 ? 3 : 1);
        i.skip((version >= 16 ? type == 114 : type < 0) ? 32 : 16);
        if (trees) {
            uint64_t nodes = i.u32(), text = i.u32();
            i.skip(nodes * (version >= 19 ? 32 : 24) + text);
            if (version >= 21) i.skip(4ull * i.u32());
        }
        types.push_back(type);
    }
    for (uint32_t n = i.u32(); n--;) {
        i.align(4);
        i.skip(8);
        Object o;
        o.at = data + i.num(version >= 22 ? 8 : 4);
        o.size = i.u32();
        uint32_t t = i.u32();
        if (version < 16) { o.type = (int)i.num(2); i.skip(3); }  // Unity 5.3 and 5.4 write the type itself
        else {
            if (t >= types.size()) throw std::runtime_error("damaged index");
            o.type = types[t];
            if (version == 16) i.skip(3);
        }
        if (wanted >= 0 ? o.type == wanted : o.type == SHADER || o.type == COMPUTE) out.push_back(o);
    }
    return true;
}

// Before 2019.3 each platform has one compressed block: lists of platforms, offsets and both lengths, and the bytes.
template <class F> inline unsigned unpackOld(const uint8_t* d, size_t size, F out) {
    auto u32 = [&](size_t at) { uint32_t v; memcpy(&v, d + at, 4); return v; };
    for (size_t p = 0; p + 24 <= size; p += 4) {
        uint32_t n = u32(p);
        if (n < 1 || n > 8 || p + 20 * (size_t)n + 20 > size) continue;
        size_t w = 4 + 4 * (size_t)n;
        bool ok = u32(p + w) == n && u32(p + 2 * w) == n && u32(p + 3 * w) == n;
        for (uint32_t i = 0; i < n && ok; i++) ok = u32(p + 4 + 4 * i) < 32;
        size_t q = p + 4 * w;
        uint32_t length = u32(q);
        q += 4;
        if (!ok || length > size - q) continue;
        unsigned blocks = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = u32(p + w + 4 + 4 * i), packed = u32(p + 2 * w + 4 + 4 * i), plain = u32(p + 3 * w + 4 + 4 * i);
            if (!packed || !plain || plain > 1u << 30 || (uint64_t)at + packed > length) continue;
            std::vector<uint8_t> b(plain);
            if (!blob::lz4(d + q + at, packed, b.data(), plain)) continue;
            out(b.data(), b.size());
            blocks++;
        }
        if (blocks) return blocks;
    }
    return 0;
}

// Unity 5.3 and 5.4: three texts (the second is the shader's own source, without its programs), both lengths, and one
// compressed block with the programs of every platform.
template <class F> inline bool unpack53(const uint8_t* d, size_t size, F out) {
    auto u32 = [&](size_t at) { uint32_t v; memcpy(&v, d + at, 4); return v; };
    size_t p = 0;
    for (int i = 0; i < 3; i++) {
        if (p + 12 > size || u32(p) > size - p - 12) return false;
        p = (p + 4 + u32(p) + 3) & ~(size_t)3;
    }
    if (p + 8 > size) return false;
    uint32_t plain = u32(p), packed = u32(p + 4);
    if (!plain || !packed || plain > 1u << 30 || packed > size - p - 8) return false;
    std::vector<uint8_t> b(plain);
    if (!blob::lz4(d + p + 8, packed, b.data(), plain)) return false;
    out(b.data(), b.size());
    return true;
}

// The graphics modes that a Unity 5 game was built with, best first: 1 is DirectX 9, 2 is DirectX 11. Empty if not known.
inline std::vector<int> graphics(const fs::path& data) {
    std::vector<int> r;
    try {
        Plain f(data / "globalgamemanagers");
        std::vector<Object> found;
        std::string version;
        if (!list(f, found, &version, 141) || found.size() != 1 || version.compare(0, 2, "5.") || found[0].size < 16) return r;
        Bytes b = f.get(found[0].at, found[0].size);
        for (uint32_t n = 1; n <= 8 && 4 * (n + 1) <= b.size(); n++) {  // they are the last thing in it: how many, and each one
            uint32_t v[9];
            memcpy(v, &b[b.size() - 4 * (n + 1)], 4 * (n + 1));
            if (v[0] != n || !std::all_of(v + 1, v + 1 + n, [](uint32_t x) { return x < 32; })) continue;
            r.assign(v + 1, v + 1 + n);
            return r;
        }
    } catch (std::exception&) {}
    return r;
}
// Every block of shader programs of an asset file, to look for DirectX 9 ones
template <class F> inline void blocks(const fs::path& file, F out) {
    Plain f(file);
    std::vector<Object> found;
    if (!list(f, found)) return;
    for (const Object& o : found) {
        if (o.type != SHADER) continue;
        Bytes b = f.get(o.at, o.size);
        if (!unpack53(b.data(), b.size(), out)) unpackOld(b.data(), b.size(), out);
    }
}

struct Result { unsigned shaders = 0, files = 0, unreadable = 0; bool dxil = false; std::string error, version; };
using Progress = std::function<void(unsigned done, unsigned total, unsigned shaders)>;

// Writes every different DirectX 11 shader of the game to `pack` (each one after its length), and a report.
// `groups`, if asked for: the shaders of each Shader or ComputeShader object, as numbers in the pack.
inline Result extract(const fs::path& game, const fs::path& pack, const fs::path& report, const std::atomic<bool>& cancel, const Progress& progress,
                      std::vector<std::vector<uint32_t>>* groups = nullptr) {
    Result result;
    auto openFile = [](const fs::path& p) {
#ifdef _WIN32
        return _wfopen(p.c_str(), L"wb");
#else
        return fopen(p.c_str(), "wb");
#endif
    };
    struct File { FILE* f; ~File() { if (f) fclose(f); } } out{openFile(pack)}, log{openFile(report)};
    if (!out.f || !log.f) { result.error = "Cannot write to the work folder"; return result; }

    // First the list of what to read.
    struct Part { std::unique_ptr<Source> source; std::string name; std::vector<Object> objects; unsigned found = 0, bad = 0; };
    std::vector<fs::path> files;
    fs::path player;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(game, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::string x = it->path().extension().string();
        for (char& c : x) c = (char)tolower((unsigned char)c);
        std::string n = it->path().filename().string();
        for (char& c : n) c = (char)tolower((unsigned char)c);
        if (n == "unityplayer.dll") player = it->path();  // the engine has a few shaders of its own inside
        if (x == ".ress" || x == ".resource" || x == ".dll" || x == ".exe" || x == ".bank" || x == ".json" || x == ".txt" || x == ".mp4" || x == ".nvph") continue;
        std::error_code e2;
        if (it->is_regular_file(e2)) files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    std::vector<std::unique_ptr<Part>> parts;
    auto label = [&](const fs::path& p) { auto u = p.lexically_relative(game).u8string(); return std::string(u.begin(), u.end()); };
    for (size_t i = 0; i < files.size() && !cancel; i++) {
        if (i % 20 == 0) progress(0, 0, 0);
        try {
            auto plain = std::make_unique<Plain>(files[i]);
            char mark[8] = "";
            if (plain->size >= 64) plain->read(0, (uint8_t*)mark, 8);
            if (!memcmp(mark, "UnityFS", 8)) {
                plain.reset();
                auto bundle = std::make_shared<Bundle>(files[i]);
                result.files++;
                for (const Bundle::Node& n : bundle->nodes) {
                    auto p = std::make_unique<Part>();
                    p->source = std::make_unique<Inside>(bundle, n);
                    p->name = label(files[i]) + " > " + n.name;
                    if (list(*p->source, p->objects, &result.version) && !p->objects.empty()) parts.push_back(std::move(p));
                }
            } else {
                auto p = std::make_unique<Part>();
                p->source = std::move(plain);
                p->name = label(files[i]);
                if (!list(*p->source, p->objects, &result.version)) continue;
                result.files++;
                if (!p->objects.empty()) parts.push_back(std::move(p));
            }
        } catch (std::exception& e) { result.unreadable++; fprintf(log.f, "%s: %s\n", label(files[i]).c_str(), e.what()); }
    }
    if (!player.empty()) try {
        auto p = std::make_unique<Part>();
        p->source = std::make_unique<Plain>(player);
        p->name = label(player);
        if (p->source->size < 1u << 30) {
            p->objects.push_back({0, (uint32_t)p->source->size, COMPUTE});
            parts.push_back(std::move(p));
        }
    } catch (std::exception&) {}
    std::vector<std::pair<Part*, Object>> todo;
    for (auto& p : parts) for (const Object& o : p->objects) todo.push_back({p.get(), o});

    // Then the shaders: one thread reads at a time, all of them unpack.
    std::mutex reading, writing;
    std::unordered_map<std::string, uint32_t> seen;  // and their place in the pack
    if (groups) groups->assign(todo.size(), {});
    std::atomic<unsigned> next{0}, done{0};
    std::atomic<bool> dxil{false}, full{false};
    unsigned counts[7] = {};
    auto work = [&] {
        for (unsigned i; !cancel && !full && (i = next++) < todo.size(); done++) {
            Part& part = *todo[i].first;
            const Object& o = todo[i].second;
            unsigned found = 0;
            std::vector<uint32_t> mine;
            auto scan = [&](const uint8_t* b, size_t n) {
                for (size_t p = 0; p + 32 <= n;) {
                    const uint8_t* q = (const uint8_t*)memchr(b + p, 'D', n - p - 31);
                    if (!q) break;
                    p = q - b;
                    uint32_t size = 0;
                    if (memcmp(q, "DXBC", 4)) { p++; continue; }
                    memcpy(&size, q + 24, 4);
                    if (size < 32 || size > n - p || !dxbc::intact(q, size)) { p += 4; continue; }
                    found++;
                    int stage = dxbc::stage(q, size);
                    if (stage == dxbc::NONE) dxil = true;
                    else {
                        std::lock_guard<std::mutex> hold(writing);
                        auto made = seen.emplace(std::string((const char*)q + 4, 16), (uint32_t)seen.size());
                        mine.push_back(made.first->second);
                        if (made.second) {
                            if (fwrite(&size, 4, 1, out.f) != 1 || fwrite(q, 1, size, out.f) != size) full = true;
                            if (stage >= 0 && stage < 6) counts[stage]++;
                        }
                    }
                    p += size;
                }
            };
            bool bad = false;
            try {
                Bytes b;
                {
                    std::lock_guard<std::mutex> hold(reading);
                    b = part.source->get(o.at, o.size);
                }
                if (o.type == SHADER && !unpack53(b.data(), b.size(), scan) && !blob::unpack(b.data(), b.size(), scan)) unpackOld(b.data(), b.size(), scan);
                if (o.type == COMPUTE || !found) scan(b.data(), b.size());
            } catch (std::exception&) { bad = true; }
            std::lock_guard<std::mutex> hold(writing);
            part.found += found;
            if (groups) {
                std::sort(mine.begin(), mine.end());
                mine.erase(std::unique(mine.begin(), mine.end()), mine.end());
                (*groups)[i] = std::move(mine);
            }
            part.bad += bad;
            if (i % 8 == 0) progress(done, (unsigned)todo.size(), (unsigned)seen.size());
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = std::max(1u, std::min(16u, std::thread::hardware_concurrency())); i--;) threads.emplace_back(work);
    for (auto& t : threads) t.join();
    progress(done, (unsigned)todo.size(), (unsigned)seen.size());

    fprintf(log.f, "Unity %s: %u files, %u that could not be read, %zu shader objects\n\n", result.version.c_str(), result.files, result.unreadable, todo.size());
    for (auto& p : parts) fprintf(log.f, "%6zu objects %8u programs%s  %s\n", p->objects.size(), p->found, p->bad ? (", " + std::to_string(p->bad) + " unreadable").c_str() : "", p->name.c_str());
    static const char* names[] = {"pixel", "vertex", "geometry", "hull", "domain", "compute"};
    fprintf(log.f, "\nDifferent: %zu\n", seen.size());
    for (int i = 0; i < 6; i++) fprintf(log.f, "  %-9s %u\n", names[i], counts[i]);
    result.shaders = (unsigned)seen.size();
    result.dxil = dxil;
    if (full) result.error = "Disk full: cannot save the shaders";
    else if (seen.empty() && !cancel) result.error = dxil ? "This game only has DirectX 12 shaders: not supported yet" : result.unreadable ? "The game's files cannot be read: they may be encrypted" : "No DirectX 11 shaders found";
    return result;
}
}  // namespace unity
