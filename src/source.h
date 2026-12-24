// Games of Valve's Source engine in DirectX 9: their compiled shaders are .vcs files (version 6) inside .vpk archives. Each
// .vcs has every combination of one shader's options, in blocks packed with LZMA.
#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include "dx9.h"
namespace source {
namespace fs = std::filesystem;
using dx9::u32;
using dx9::Bytes;

// LZMA, as Valve packs it: "LZMA", size, packed size, 5 bytes of properties and the data. Empty if it is not right.
inline bool lzma(const uint8_t* in, size_t n, Bytes& out) {
    if (n < 17 + 5 || memcmp(in, "LZMA", 4)) return false;
    const size_t size = u32(in + 4), packed = u32(in + 8);
    unsigned d = in[12];
    if (d >= 225 || packed < 5 || packed > n - 17 || size > 64u << 20) return false;
    const unsigned lc = d % 9, lp = d / 9 % 5, pb = d / 45;
    if (lc + lp > 8) return false;
    const uint8_t *p = in + 17, *end = p + packed;
    out.resize(size);
    std::vector<uint16_t> probs(1984 + (768u << (lc + lp)), 1024);
    enum { MATCH = 0, REP = 192, REP0 = 204, REP1 = 216, REP2 = 228, LONG0 = 240, SLOT = 432, SPEC = 688, ALIGN = 802, LEN = 818, REPLEN = 1332, LIT = 1846 };
    uint32_t range = 0xFFFFFFFF, code = 0;
    bool bad = false;
    for (int i = 0; i < 5; i++) code = code << 8 | *p++;
    auto fill = [&] { if (range < 1u << 24) { range <<= 8; code = code << 8 | (p < end ? *p : 0); bad |= p > end; p++; } };
    auto bit = [&](uint16_t& m) -> unsigned {
        fill();
        uint32_t bound = (range >> 11) * m;
        if (code < bound) { range = bound; m += (2048 - m) >> 5; return 0; }
        range -= bound; code -= bound; m -= m >> 5; return 1;
    };
    auto tree = [&](uint16_t* m, int bits) { unsigned s = 1; for (int i = 0; i < bits; i++) s = s << 1 | bit(m[s]); return s - (1u << bits); };
    auto reverse = [&](uint16_t* m, int bits) { unsigned s = 1, v = 0; for (int i = 0; i < bits; i++) { unsigned b = bit(m[s]); s = s << 1 | b; v |= b << i; } return v; };
    auto length = [&](uint16_t* m, unsigned pos) -> unsigned {
        if (!bit(m[0])) return tree(m + 2 + (pos << 3), 3);
        if (!bit(m[1])) return 8 + tree(m + 130 + (pos << 3), 3);
        return 16 + tree(m + 258, 8);
    };
    unsigned state = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    size_t at = 0;
    while (at < size && !bad) {
        const unsigned pos = at & ((1u << pb) - 1);
        if (!bit(probs[MATCH + (state << 4) + pos])) {
            uint16_t* m = &probs[LIT + 768 * (((at & ((1u << lp) - 1)) << lc) + (at ? out[at - 1] >> (8 - lc) : 0))];
            unsigned s = 1;
            if (state >= 7) {
                unsigned b = out[at - rep0 - 1];
                while (s < 0x100) { unsigned mb = b >> 7 & 1; b <<= 1; unsigned x = bit(m[((1 + mb) << 8) + s]); s = s << 1 | x; if (mb != x) break; }
            }
            while (s < 0x100) s = s << 1 | bit(m[s]);
            out[at++] = (uint8_t)s;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned len;
        if (bit(probs[REP + state])) {
            if (!at) return false;
            if (!bit(probs[REP0 + state])) {
                if (!bit(probs[LONG0 + (state << 4) + pos])) { state = state < 7 ? 9 : 11; if (rep0 >= at) return false; out[at] = out[at - rep0 - 1]; at++; continue; }
            } else {
                unsigned x;
                if (!bit(probs[REP1 + state])) x = rep1;
                else { if (!bit(probs[REP2 + state])) x = rep2; else { x = rep3; rep3 = rep2; } rep2 = rep1; }
                rep1 = rep0;
                rep0 = x;
            }
            len = length(&probs[REPLEN], pos);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            len = length(&probs[LEN], pos);
            state = state < 7 ? 7 : 10;
            unsigned slot = tree(&probs[SLOT + (std::min(len, 3u) << 6)], 6);
            rep0 = slot;
            if (slot >= 4) {
                int bits = (int)(slot >> 1) - 1;
                rep0 = (2 | (slot & 1)) << bits;
                if (slot < 14) rep0 += reverse(&probs[SPEC + rep0 - slot], bits);
                else {
                    unsigned v = 0;
                    for (int i = 0; i < bits - 4; i++) { fill(); range >>= 1; code -= range; uint32_t t = 0u - (code >> 31); code += range & t; v = (v << 1) + t + 1; }
                    rep0 += v << 4;
                    rep0 += reverse(&probs[ALIGN], 4);
                }
            }
            if (rep0 == 0xFFFFFFFF) break;
        }
        len += 2;
        if (rep0 >= at || len > size - at) return false;
        for (; len; len--, at++) out[at] = out[at - rep0 - 1];
    }
    return !bad && at == size;
}

struct Entry { std::string name; fs::path file; uint64_t at; uint32_t size; };
// The .vcs files of an archive, by its ..._dir.vpk
inline void list(const fs::path& dir, std::vector<Entry>& out) {
    Bytes b = dx9::read(dir);
    if (b.size() < 28 || u32(&b[0]) != 0x55AA1234) return;
    size_t o = u32(&b[4]) == 1 ? 12 : 28;
    const size_t data = o + u32(&b[8]);
    auto text = [&] { std::string s; while (o < b.size() && b[o]) s += (char)b[o++]; o++; return s; };
    std::wstring base = dir.wstring();
    base.resize(base.size() - 7);  // dir.vpk
    for (;;) {
        std::string kind = text();
        if (kind.empty() || o >= b.size()) return;
        for (;;) {
            std::string path = text();
            if (path.empty() || o >= b.size()) break;
            for (;;) {
                std::string name = text();
                if (name.empty() || o + 18 > b.size()) break;
                unsigned early = b[o + 4] | b[o + 5] << 8, part = b[o + 6] | b[o + 7] << 8;
                uint32_t at = u32(&b[o + 8]), size = u32(&b[o + 12]);
                o += 18 + early;
                if (kind != "vcs" || early || !size) continue;
                wchar_t n[16];
                swprintf(n, 16, L"%03u.vpk", part);
                if (part == 0x7FFF) out.push_back({name, dir, data + at, size});
                else out.push_back({name, base + n, at, size});
            }
        }
    }
}
// Those of a game, as it looks for them: loose ones (<mod>\\shaders), its own archives, Half-Life 2's and the platform's. Of each name, the first.
inline std::vector<Entry> all(const fs::path& game) {
    std::vector<Entry> r;
    std::vector<std::pair<int, fs::path>> dirs;
    std::error_code e;
    auto low = [](std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; };
    auto archives = [&](const fs::path& in) {
        std::error_code x;
        for (fs::directory_iterator i(in, x), end; !x && i != end; i.increment(x)) {
            const std::wstring n = low(i->path().filename().wstring());
            if (n.size() > 8 && !n.compare(n.size() - 8, 8, L"_dir.vpk")) dirs.push_back({!n.compare(0, 8, L"platform") ? 2 : !n.compare(0, 3, L"hl2") ? 1 : 0, i->path()});
        }
    };
    archives(game);
    for (fs::directory_iterator i(game, e), end; !e && i != end; i.increment(e)) {
        std::error_code x;
        if (!i->is_directory(x)) continue;
        archives(i->path());
        for (fs::recursive_directory_iterator k(i->path() / L"shaders", fs::directory_options::skip_permission_denied, x), last; !x && k != last; k.increment(x)) {
            std::error_code y;
            const uint64_t size = k->is_regular_file(y) ? k->file_size(y) : 0;
            if (size > 28 && size < 256u << 20 && low(k->path().extension().wstring()) == L".vcs") { std::string n; for (wchar_t c : k->path().stem().wstring()) n += c < 128 ? (char)c : '?'; r.push_back({n, k->path(), 0, (uint32_t)size}); }
        }
    }
    std::sort(dirs.begin(), dirs.end());
    for (auto& d : dirs) try { list(d.second, r); } catch (std::exception&) {}
    std::set<std::string> had;
    r.erase(std::remove_if(r.begin(), r.end(), [&](const Entry& x) { std::string n = x.name; for (char& c : n) c = (char)tolower((unsigned char)c); return !had.insert(n).second; }), r.end());
    return r;
}
// Leaves out the ones for other systems, for the developers, and the old ones that have a newer form for the same card
inline void useful(std::vector<Entry>& e) {
    std::set<std::string> names;
    for (auto& x : e) names.insert(x.name);
    auto has = [](const std::string& s, const char* t) { return s.find(t) != std::string::npos; };
    e.erase(std::remove_if(e.begin(), e.end(), [&](const Entry& x) {
        const std::string& n = x.name;
        if (has(n, "_togl") || has(n, "_linux") || has(n, "debug")) return true;
        if (n.size() < 5 || n.compare(n.size() - 5, 5, "_ps20")) return false;
        return names.count(n + "b") || names.count(n.substr(0, n.size() - 2) + "30");
    }), e.end());
}

// MD5. DXVK names a shader with the one of its code and 3 bytes of settings.
typedef std::array<uint8_t, 16> Name;
inline Name md5(const uint8_t* p, size_t n, const uint8_t* more, size_t m) {
    static const uint8_t turn[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    static const std::array<uint32_t, 64> k = [] { std::array<uint32_t, 64> t; for (int i = 0; i < 64; i++) t[i] = (uint32_t)(int64_t)std::floor(std::fabs(std::sin(i + 1.0)) * 4294967296.0); return t; }();
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    auto block = [&](const uint8_t* b) {
        uint32_t a = h[0], x = h[1], c = h[2], d = h[3], w[16];
        memcpy(w, b, 64);
        for (int i = 0; i < 64; i++) {
            uint32_t f = i < 16 ? (x & c) | (~x & d) : i < 32 ? (d & x) | (~d & c) : i < 48 ? x ^ c ^ d : c ^ (x | ~d);
            int g = i < 16 ? i : i < 32 ? (5 * i + 1) & 15 : i < 48 ? (3 * i + 5) & 15 : (7 * i) & 15, r = turn[(i >> 4) * 4 + (i & 3)];
            f += a + k[i] + w[g];
            a = d; d = c; c = x; x += f << r | f >> (32 - r);
        }
        h[0] += a; h[1] += x; h[2] += c; h[3] += d;
    };
    size_t whole = n / 64 * 64;
    for (size_t i = 0; i < whole; i += 64) block(p + i);
    uint8_t last[192] = {};
    size_t l = n - whole;  // what is left, with `more` (a few bytes) after it
    memcpy(last, p + whole, l);
    memcpy(last + l, more, m);
    l += m;
    last[l] = 0x80;
    size_t end = (l + 9 + 63) / 64 * 64;
    uint64_t bits = (uint64_t)(n + m) * 8;
    memcpy(last + end - 8, &bits, 8);
    for (size_t i = 0; i < end; i += 64) block(last + i);
    Name r;
    memcpy(r.data(), h, 16);
    return r;
}
// The shaders in DXVK's own cache (its .lut), from a place on: the ones that the game asked for after that
inline std::set<Name> asked(const Bytes& lut, size_t from) {
    std::set<Name> r;
    for (size_t i = from; i + 35 <= lut.size(); i++) {
        if ((lut[i] != 'f' && lut[i] != 'v') || lut[i + 1] != 's' || lut[i + 2] != '.') continue;
        Name n;
        bool ok = true;
        for (int k = 0; k < 32 && ok; k++) {
            uint8_t c = lut[i + 3 + k];
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            ok = v >= 0;
            n[k / 2] = (uint8_t)(k & 1 ? n[k / 2] << 4 | v : v);
        }
        if (ok) { r.insert(n); i += 34; }
    }
    return r;
}
// The combinations of a shader's fixed options that the game uses: "<shader> 12,34,..." in each line
typedef std::map<std::string, std::set<uint32_t>> Combos;
inline void readCombos(const std::string& t, Combos& out) {
    size_t o = 0;
    while (o < t.size()) {
        size_t e = std::min(t.find('\n', o), t.size()), s = t.find(' ', o);
        if (t[o] != '#' && s < e) {
            auto& x = out[t.substr(o, s - o)];
            for (const char *p = t.c_str() + s + 1, *end = t.c_str() + e; p < end;) { char* q; unsigned long v = strtoul(p, &q, 10); if (q == p) break; x.insert((uint32_t)v); p = q + 1; }
        }
        o = e + 1;
    }
}
inline std::string writeCombos(const Combos& c) {
    std::string t;
    for (auto& x : c) { if (x.second.empty()) continue; t += x.first; char sep = ' '; for (uint32_t v : x.second) { t += sep + std::to_string(v); sep = ','; } t += "\n"; }
    return t;
}
// A few shaders have thousands of combinations, a million programs in all, and a game uses some dozens. Of those only the known
// ones are taken, and the ones whose every program the game asked for: it loads a whole combination at a time.
const size_t MANY = 1000;

struct Result { size_t pixel = 0, vertex = 0, bad = 0; uint64_t bytes = 0; bool wrote = true; std::vector<std::string> log; Combos found; size_t combos = 0, all = 0;
    size_t sure = 0;       // the first ones of the pack: without those that only the shaders of many combinations have
    bool over = false; };  // those did not fit: there are as many as `most`
// Writes each different program once, [size][program], and the place of each one in `index`.
inline Result extract(std::vector<Entry> files, const fs::path& pack, const fs::path& index, const Combos& known, const std::set<Name>& game,
                      std::atomic<bool>& cancel, const std::function<void(size_t, size_t)>& tell, size_t most) {
    Result r;
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.size > b.size; });  // the long ones first
    struct Shard { std::mutex m; std::set<std::pair<uint64_t, uint64_t>> seen; };
    std::vector<Shard> shards(256);
    std::mutex writing;
    FILE *f = _wfopen(pack.c_str(), L"wb"), *g = _wfopen(index.c_str(), L"wb");
    if (!f || !g) { if (f) fclose(f); if (g) fclose(g); r.wrote = false; return r; }
    setvbuf(f, nullptr, _IOFBF, 4 << 20);
    std::atomic<size_t> next{0}, done{0}, total{0};
    auto put = [&](const uint8_t* c, size_t l) {  // true if it is new
        uint64_t x = 14695981039346656037ull, y = 7 + l;
        for (size_t z = 0; z < l; z += 4) { uint32_t v = u32(c + z); x = (x ^ v) * 1099511628211ull; y = (y + v) * 0x9E3779B97F4A7C15ull; y ^= y >> 29; }
        Shard& s = shards[y >> 56];
        std::lock_guard<std::mutex> own(s.m);
        if (s.seen.count({x, y})) return false;
        const uint32_t z = (uint32_t)l;
        std::lock_guard<std::mutex> lock(writing);
        if (r.pixel + r.vertex >= most) return false;
        s.seen.insert({x, y});
        const uint64_t place = r.bytes;
        r.wrote = r.wrote && fwrite(&place, 8, 1, g) == 1 && fwrite(&z, 4, 1, f) == 1 && fwrite(c, 1, l, f) == l;
        r.bytes += 4 + l;
        c[2] == 0xFF ? r.pixel++ : r.vertex++;
        return true;
    };
    // Every program of one combination of the fixed options, one block after another; `each` says if to go on. False if it is damaged.
    auto combination = [](const Bytes& b, size_t at, Bytes& out, const std::function<bool(const uint8_t*, size_t)>& each) {
        for (;;) {
            if (at + 4 > b.size()) return false;
            const uint32_t head = u32(&b[at]), size = head & 0x3FFFFFFF;
            at += 4;
            if (head == 0xFFFFFFFF) return true;
            if (size > b.size() - at || head >> 30 != 1 || !lzma(&b[at], size, out)) return false;
            at += size;
            for (size_t q = 0; q + 8 <= out.size();) {
                const size_t l = u32(&out[q + 4]);
                const uint8_t* c = &out[q] + 8;
                if (l > out.size() - q - 8) return false;
                q += 8 + l;
                if (l < 12 || l % 4 || c[2] < 0xFE || c[3] != 0xFF || c[1] < 1 || c[1] > 3 || u32(c + l - 4) != 0xFFFF) continue;
                if (!each(c, l)) return true;
            }
        }
    };
    struct Large { Bytes b; size_t many; std::set<size_t> had; };
    std::vector<std::unique_ptr<Large>> large;
    auto work = [&] {
        for (size_t i; !cancel && (i = next++) < files.size();) {
            const Entry& e = files[i];
            Bytes b(e.size), out;
            FILE* h = _wfopen(e.file.c_str(), L"rb");
            bool ok = h && !_fseeki64(h, (long long)e.at, SEEK_SET) && fread(b.data(), 1, b.size(), h) == b.size();
            if (h) fclose(h);
            size_t fresh = 0;
            if (ok && b.size() > 28 && u32(&b[0]) != 6) { done++; continue; }  // version 4 and the like: shaders of model 1
            const size_t many = ok && b.size() > 28 ? u32(&b[20]) : 0;
            ok = ok && many && many < (b.size() - 28) / 8;
            const bool choose = many > MANY;
            const auto mine = known.find(e.name);
            size_t taken = 0, there = 0;
            std::set<size_t> had;
            for (size_t k = 0; ok && k < many && !cancel; k++) {
                size_t at = u32(&b[32 + 8 * k]);
                const uint32_t combo = u32(&b[28 + 8 * k]);
                if (combo == 0xFFFFFFFF) continue;
                there++;
                const bool sure = !choose || (mine != known.end() && mine->second.count(combo));
                if (!sure && game.empty()) continue;
                bool all = true;
                std::vector<std::pair<size_t, size_t>> found;  // place in `code` and size
                Bytes code;
                ok = combination(b, at, out, [&](const uint8_t* c, size_t l) {
                    static const uint8_t way[3] = {0, 2, 0};  // no software vertices, exact floats, no forced samplers
                    if (!sure && !game.count(md5(c, l, way, 3))) return all = false;
                    found.push_back({code.size(), l});
                    code.insert(code.end(), c, c + l);
                    return true;
                });
                if (!ok || !all || found.empty()) continue;
                taken++;
                had.insert(k);
                if (!sure) { std::lock_guard<std::mutex> lock(writing); r.found[e.name].insert(combo); }
                for (auto& x : found) fresh += put(&code[x.first], x.second);
            }
            total += fresh;
            {
                std::lock_guard<std::mutex> lock(writing);
                if (!ok) r.bad++;
                r.log.push_back(std::to_string(fresh) + " from " + e.name + (choose ? ", " + std::to_string(taken) + " of its " + std::to_string(there) + " combinations" : "") + (ok ? "" : "  (not read whole)"));
                if (choose) { r.combos += taken; r.all += there; if (ok) { large.push_back(std::make_unique<Large>()); large.back()->b.swap(b); large.back()->many = many; large.back()->had.swap(had); } }
            }
            tell(++done, total);
        }
    };
    auto together = [](const std::function<void()>& what) {
        std::vector<std::thread> t;
        for (unsigned i = 0; i < std::min(16u, std::max(1u, std::thread::hardware_concurrency())); i++) t.emplace_back(what);
        for (auto& x : t) x.join();
    };
    together(work);
    r.sure = r.pixel + r.vertex;
    // And then the rest of those with many combinations, one of each at a time, until it is full
    std::vector<std::pair<size_t, size_t>> rest;
    size_t longest = 0;
    for (auto& x : large) longest = std::max(longest, x->many);
    for (size_t k = 0; k < longest; k++) for (size_t i = 0; i < large.size(); i++) if (k < large[i]->many && !large[i]->had.count(k) && u32(&large[i]->b[28 + 8 * k]) != 0xFFFFFFFF) rest.push_back({i, k});
    next = 0;
    std::atomic<size_t> count{r.sure};
    together([&] {
        Bytes out;
        for (size_t i; !cancel && count < most && (i = next++) < rest.size();) {
            const Large& x = *large[rest[i].first];
            combination(x.b, u32(&x.b[32 + 8 * rest[i].second]), out, [&](const uint8_t* c, size_t l) { count += put(c, l); return count < most; });
            if (!(i & 15)) tell(done, count);
        }
    });
    r.over = count >= most && !large.empty();
    r.wrote = !fclose(f) && r.wrote;
    r.wrote = !fclose(g) && r.wrote;
    return r;
}
}  // namespace source
