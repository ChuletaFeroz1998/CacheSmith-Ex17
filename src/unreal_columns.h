// Shaders of Unreal 6 for shader model 6, which its libraries keep in two layers:
//  - "SCOL": a group of shaders as columns, one for each field of LLVM's records. Most instructions are "tiles": pieces of
//    code that repeat, given by their number in a table and their arguments.
//  - "CANT": the table every shader shares, with types, constants, metadata, names and tiles.
// This puts a shader together as the game does, in the order Microsoft's compiler (LLVM 3.7's ValueEnumerator and
// BitcodeWriter) had written it, so the bytes are the ones it had: the signature in the shader tells.
#pragma once
#include "dxbc.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace unreal {
namespace columns {
typedef std::vector<uint8_t> Raw;
typedef uint64_t u64;
typedef uint32_t u32;
static const u32 NONE = ~0u;
[[noreturn]] inline void bad(const char* what) { throw std::runtime_error(std::string("shader in pieces: ") + what); }

// LLVM's numbers for blocks and records.
enum Block : u32 { INFO = 0, MODULE = 8, ATTRIBUTES = 9, ATTRIBUTE_GROUPS = 10, CONSTANTS = 11, FUNCTION = 12, SYMBOLS = 14, METADATA = 15, ATTACHMENT = 16, TYPES = 17 };
enum TypeId : u32 { T_COUNT = 1, T_VOID = 2, T_LABEL = 5, T_OPAQUE = 6, T_INT = 7, T_POINTER = 8, T_ARRAY = 11, T_VECTOR = 12, T_METADATA = 16, T_STRUCT = 18, T_NAME = 19, T_NAMED = 20, T_FUNCTION = 21 };
enum ConstId : u32 { C_TYPE = 1, C_NULL = 2, C_INT = 4, C_AGGREGATE = 7, C_STRING = 8, C_CSTRING = 9, C_BINARY = 10, C_CAST = 11, C_GEP = 12, C_SELECT = 13, C_EXTRACT = 14, C_INSERT = 15, C_SHUFFLE = 16, C_COMPARE = 17, C_GEP_IN = 20, C_BLOCK = 21 };
enum InstId : u32 { I_BLOCKS = 1, I_BINARY = 2, I_CAST = 3, I_EXTRACT = 6, I_INSERT = 7, I_SHUFFLE = 8, I_COMPARE = 9, I_RETURN = 10, I_BRANCH = 11, I_SWITCH = 12, I_UNREACHABLE = 15, I_PHI = 16, I_ALLOCA = 19,
                    I_LOAD = 20, I_CALL = 22, I_STORE2 = 24, I_EXTRACT_VALUE = 26, I_INSERT_VALUE = 27, I_COMPARE2 = 28, I_SELECT = 29, I_GEP_IN = 30, I_CALL2 = 34, I_ATOMIC = 38, I_GEP = 43, I_STORE = 44, I_EXCHANGE = 46 };
enum { HEADER = 318372, KIND_HEADER = 318373, KIND_LIST = 318374, TILES = 60 };

inline int64_t unzig(u64 v) { return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }                       // of the columns
inline int64_t sign(u64 v) { return v & 1 ? -(int64_t)(v >> 1) : (int64_t)(v >> 1); }                // of LLVM
inline u64 signUp(int64_t v) { return v < 0 ? (u64)-v << 1 | 1 : (u64)v << 1; }
inline u32 bitsFor(u32 n) { u32 k = 0; while (k < 32 && (1ull << k) < n) k++; return k; }            // the least that n values need

// Unreal's own variable numbers: the ones at the start of the first byte say how many bytes follow, big end first.
inline u64 number(const uint8_t*& p, const uint8_t* end) {
    if (p >= end) bad("truncated");
    unsigned more = 0;
    while (more < 8 && *p & 0x80 >> more) more++;
    if ((size_t)(end - p) <= more) bad("truncated");
    u64 v = more >= 7 ? 0 : *p & 0xff >> (more + 1);
    p++;
    while (more--) v = v << 8 | *p++;
    return v;
}

struct Rec { u32 id = 0, count = 0; u64* ops = nullptr; };

// Memory of one shader: it all goes at once.
struct Arena {
    std::vector<std::unique_ptr<u64[]>> chunks;
    size_t left = 0;
    u64* at = nullptr;
    u64* take(size_t n) {
        if (n > left) { left = std::max<size_t>(n, 16384); chunks.emplace_back(new u64[left]); at = chunks.back().get(); }
        u64* p = at;
        at += n; left -= n;
        return p;
    }
};

struct Table {
    struct Item { u32 id = 0, type = 0; std::vector<u64> ops; std::string name; };
    struct Tile { u32 at, next; uint16_t size; uint8_t instructions, arguments, nexts, guess[8]; };
    std::vector<Item> types, constants, metadata, functions;
    std::vector<std::string> names;
    std::unordered_map<std::string, u32> nameIds;
    std::vector<Tile> tiles;
    Raw code;
    std::vector<uint16_t> nexts;
    std::unordered_map<u64, std::pair<u32, u32>> parts;
    Raw partBytes;

    static std::vector<u64> unpackOps(const uint8_t* d, size_t n) {
        size_t bit = 0;
        auto vbr = [&](unsigned w) {
            u64 v = 0;
            for (unsigned shift = 0;; shift += w - 1) {
                u32 c = 0;
                for (unsigned i = 0; i < w; i++, bit++) { if (bit >= n * 8) bad("table"); c |= (u32)(d[bit / 8] >> bit % 8 & 1) << i; }
                if (shift < 64) v |= (u64)(c & ((1u << (w - 1)) - 1)) << shift;
                if (!(c >> (w - 1))) return v;
            }
        };
        std::vector<u64> out((size_t)std::min<u64>(vbr(4), n * 8));
        for (u64& v : out) v = vbr(6);
        return out;
    }
    void open(const Raw& d) {
        size_t o = 0;
        auto need = [&](u64 n) { if (n > d.size() - o) bad("table"); };
        auto u = [&] { need(4); u32 v = dxbc::u32(&d[o]); o += 4; return v; };
        auto text = [&] { u32 n = u(); need(n); std::string s((const char*)d.data() + o, n); o += n; while (!s.empty() && !s.back()) s.pop_back(); return s; };
        auto operands = [&] { u32 n = u(); need(n); auto v = unpackOps(d.data() + o, n); o += n; return v; };
        auto many = [&](unsigned least) { u32 n = u(); need((u64)n * least); return n; };
        if (u() != 0x544E4143 || u() != 1) bad("unknown table");
        u();
        types.resize(many(12)); for (Item& i : types) { i.id = u(); i.ops = operands(); i.name = text(); }
        constants.resize(many(12)); for (Item& i : constants) { i.id = u(); i.ops = operands(); i.type = u(); }
        metadata.resize(many(12)); for (Item& i : metadata) { i.id = u(); i.ops = operands(); i.name = text(); }
        names.resize(many(4)); for (std::string& s : names) { s = text(); nameIds.emplace(s, (u32)(&s - names.data())); }
        functions.resize(many(8)); for (Item& i : functions) { i.id = u(); i.ops = operands(); }
        if (u() != 2) bad("unknown list of tiles");
        u();
        tiles.resize(many(26));
        for (Tile& t : tiles) {
            const uint8_t* p = &d[o];
            t.at = dxbc::u32(p); memcpy(&t.size, p + 4, 2); t.instructions = p[6]; t.arguments = p[7]; t.next = dxbc::u32(p + 13); t.nexts = p[17];
            memcpy(t.guess, p + 18, 8);
            o += 26;
        }
        u32 n = many(1);
        code.assign(d.begin() + o, d.begin() + o + n); o += n;
        nexts.resize(many(2));
        if (!nexts.empty()) memcpy(nexts.data(), &d[o], 2 * nexts.size());
        o += 2 * nexts.size();
        n = many(16);
        for (u32 i = 0; i < n; i++, o += 16) { u64 h; memcpy(&h, &d[o], 8); parts[h] = {dxbc::u32(&d[o + 8]), dxbc::u32(&d[o + 12])}; }
        n = many(1);
        partBytes.assign(d.begin() + o, d.begin() + o + n);
        for (const Tile& t : tiles) if ((u64)t.at + t.size > code.size() || (u64)t.next + t.nexts > nexts.size()) bad("table");
        for (auto& p : parts) if ((u64)p.second.first + p.second.second > partBytes.size()) bad("table");
        auto within = [](u64 i, size_t n) { if (i >= n) bad("table"); };
        for (const Item& i : constants) within(i.type, types.size());
        for (const Item& i : functions) { if (i.ops.size() < 3) bad("table"); within(i.ops[0], types.size()); }
    }
    bool returns(u32 type) const { return type < types.size() && types[type].ops.size() > 1 && types[type].ops[1] < types.size() && types[types[type].ops[1]].id != T_VOID; }
};

// ---- the columns
struct Node {  // a block: its records and other blocks, in order
    u32 id = 0, width = 0;
    struct Element { bool block; u32 index; };
    std::vector<Element> elements;
    std::vector<Rec> records;
    std::vector<std::unique_ptr<Node>> blocks;
    std::vector<u32> infoIds;
};

struct Group {
    enum Kind : u64 { AROUND, CONTAINER, PART, PROGRAM, SHAPE, TILE_SIZES, TILE_BITS, GUESS_BITS, WHICH, NEAR_, FAR_, IDS, COUNTS, OPS_MODULE, OPS_TYPES, OPS_CONSTANTS, OPS_METADATA, OPS_FUNCTION, OPS_OTHER, REST };
    struct Column { u64 key; const uint8_t *p, *end; u64 last; };
    std::vector<Column> list;
    u32 shaders = 0;
    std::vector<std::string> tiled;  // of the last shader, for each function: see `Tiles`

    static u64 leb(const uint8_t*& p, const uint8_t* end) {
        u64 v = 0;
        for (unsigned s = 0; s < 70; s += 7) {
            if (p >= end) bad("truncated column");
            const uint8_t b = *p++;
            if (s < 64) v |= (u64)(b & 127) << s;
            if (b < 128) return v;
        }
        bad("number too long");
    }
    static bool is(const uint8_t* d, size_t n) { return n > 8 && !memcmp(d, "SCOL", 4) && dxbc::u32(d + 4) == 3; }
    void open(const uint8_t* d, size_t n) {
        if (!is(d, n)) bad("unknown format");
        const uint8_t *p = d + 8, *end = d + n;
        shaders = (u32)leb(p, end);
        const u64 count = leb(p, end);
        if (count > n) bad("directory");
        std::vector<u64> size;
        u64 key = 0;
        for (u64 i = 0; i < count; i++) { key += leb(p, end); list.push_back({key, nullptr, nullptr, 0}); size.push_back(leb(p, end)); }
        for (u64 i = 0; i < count; i++) { if (size[i] > (u64)(end - p)) bad("directory"); list[i].p = p; list[i].end = p += size[i]; }
    }
    Column& at(u64 kind, u32 block = 0, u32 record = 0, u32 slot = 0) {
        const u64 key = kind << 56 | (u64)(block & 255) << 48 | (u64)record << 16 | slot;
        auto it = std::lower_bound(list.begin(), list.end(), key, [](const Column& c, u64 k) { return c.key < k; });
        if (it == list.end() || it->key != key) bad("a column is missing");
        return *it;
    }
    static u64 get(Column& c) { return leb(c.p, c.end); }
    static const uint8_t* bytes(Column& c, u64 n) { if (n > (u64)(c.end - c.p)) bad("truncated column"); const uint8_t* p = c.p; c.p += n; return p; }

    struct Tiles { std::vector<bool> tile, guess; const uint8_t *which, *whichEnd, *near_, *nearEnd, *far_, *farEnd; };
    struct Shader {
        Raw before, after;
        const uint8_t *sum = nullptr, *program = nullptr;
        std::vector<std::pair<u32, Raw>> parts;  // DXIL: empty
        std::unique_ptr<Node> module;
        std::vector<std::unique_ptr<Tiles>> tiles;  // a TILES record has its number here as its count
    };

    void runs(Column& c, u32 n, std::vector<bool>& out) {
        out.assign(n, false);
        bool on = false;
        for (u32 at = 0;; on = !on) {
            const u64 r = get(c);
            if (r > n - at) bad("runs");
            if (on) std::fill(out.begin() + at, out.begin() + at + (size_t)r, true);
            if ((at += (u32)r) == n) return;
        }
    }
    void block(Shader& s, Node& b, u32 id, Arena& memory, unsigned depth) {
        if (depth > 8) bad("too deep");
        Column& shape = at(SHAPE, id);
        const u64 head = get(shape), kids = get(shape), n = head >> 3;
        b.id = id; b.width = head & 7;
        if (id == INFO) { for (u64 i = 0; i < kids; i++) { get(shape); b.infoIds.push_back((u32)get(shape)); } return; }
        if (kids > n || n > 1u << 26) bad("block");
        std::vector<std::pair<u64, u32>> where;
        u64 pos = 0;
        for (u64 i = 0; i < kids; i++) { pos += get(shape); const u32 kid = (u32)get(shape); if (pos >= n) bad("block"); where.push_back({pos++, kid}); }
        size_t next = 0;
        Column* ids = n > kids ? &at(IDS, id) : nullptr;
        static const u64 kinds[] = {OPS_MODULE, OPS_OTHER, OPS_OTHER, OPS_CONSTANTS, OPS_FUNCTION, OPS_OTHER, OPS_OTHER, OPS_METADATA, OPS_METADATA, OPS_TYPES};
        const u64 kind = id >= 8 && id <= 17 ? kinds[id - 8] : (u64)OPS_OTHER;
        b.records.reserve((size_t)(n - kids));
        for (u64 i = 0; i < n; i++) {
            if (next < where.size() && where[next].first == i) {
                b.elements.push_back({true, (u32)b.blocks.size()});
                b.blocks.emplace_back(new Node);
                block(s, *b.blocks.back(), where[next++].second, memory, depth + 1);
                continue;
            }
            Rec r;
            r.id = (u32)get(*ids);
            if (r.id == TILES && id == FUNCTION) {
                Column& z = at(TILE_SIZES);
                const u32 items = (u32)get(z);
                const u64 a = get(z), c = get(z), e = get(z);
                std::unique_ptr<Tiles> t(new Tiles);
                runs(at(TILE_BITS), items, t->tile);
                runs(at(GUESS_BITS), items, t->guess);
                t->which = bytes(at(WHICH), a); t->whichEnd = t->which + a;
                t->near_ = bytes(at(NEAR_), c); t->nearEnd = t->near_ + c;
                t->far_ = bytes(at(FAR_), e); t->farEnd = t->far_ + e;
                r.count = (u32)s.tiles.size();
                s.tiles.push_back(std::move(t));
            } else {
                const u64 many = get(at(COUNTS, id, r.id));
                if (many > 1u << 24) bad("record");
                r.count = (u32)many;
                r.ops = memory.take(r.count);
                for (u32 k = 0; k < r.count && k < 8; k++) { Column& c = at(kind, id, r.id, k); r.ops[k] = c.last += (u64)unzig(get(c)); }
                if (r.count > 8) { Column& c = at(REST, id, r.id); for (u32 k = 8; k < r.count; k++) r.ops[k] = get(c); }
            }
            b.elements.push_back({false, (u32)b.records.size()});
            b.records.push_back(r);
        }
    }
    // The next shader of the group; they only can be read in order.
    void read(Shader& s, Arena& memory) {
        for (Column& c : list) c.last = 0;
        Column &c = at(CONTAINER), &around = at(AROUND);
        u64 n = get(c); const uint8_t* p = bytes(around, n); s.before.assign(p, p + n);
        n = get(c); p = bytes(around, n); s.after.assign(p, p + n);
        s.sum = bytes(c, 16);
        get(c);  // sizes, as a hint
        for (n = get(c); n--;) {
            const u32 name = dxbc::u32(bytes(c, 4));
            s.parts.push_back({name, {}});
            if (name == 0x4C495844) continue;  // DXIL
            const u64 size = get(c);
            p = bytes(at(PART, 0, name), size);
            s.parts.back().second.assign(p, p + size);
        }
        Column& h = at(PROGRAM);
        s.program = bytes(h, 8);
        if (get(h) != 16) bad("program");
        s.module.reset(new Node);
        block(s, *s.module, MODULE, memory, 0);
    }
};

// ---- the module
// Which operands of a record are values, types or other metadata. `f(index, kind)`.
enum Ref { R_VALUE, R_TYPE, R_NODE, R_NODE_OR_NONE };
template <class F> inline void typeRefs(u32 id, u32 n, F f) {
    if (id == T_POINTER) f(0u);
    else if (id == T_ARRAY || id == T_VECTOR) f(1u);
    else if (id == T_STRUCT || id == T_NAMED || id == T_OPAQUE || id == T_FUNCTION) for (u32 i = 1; i < n; i++) f(i);
}
template <class F> inline void constantRefs(u32 id, u32 n, F f) {
    auto g = [&](u32 i, Ref r) { if (i < n) f(i, r); };
    switch (id) {
    case C_AGGREGATE: for (u32 i = 0; i < n; i++) f(i, R_VALUE); break;
    case C_CAST: g(1, R_TYPE); g(2, R_VALUE); break;
    case C_BINARY: g(1, R_VALUE); g(2, R_VALUE); break;
    case C_GEP: case C_GEP_IN: g(0, R_TYPE); for (u32 i = 1; i < n; i += 2) { g(i, R_TYPE); g(i + 1, R_VALUE); } break;
    case C_SELECT: case C_SHUFFLE: g(0, R_VALUE); g(1, R_VALUE); g(2, R_VALUE); break;
    case C_EXTRACT: g(0, R_TYPE); g(1, R_VALUE); g(2, R_TYPE); g(3, R_VALUE); break;
    case C_INSERT: g(0, R_VALUE); g(1, R_VALUE); g(2, R_TYPE); g(3, R_VALUE); break;
    case C_COMPARE: g(0, R_TYPE); g(1, R_VALUE); g(2, R_VALUE); break;
    case C_BLOCK: g(0, R_TYPE); g(1, R_VALUE); break;
    default: break;
    }
}
enum { M_STRING = 1, M_VALUE = 2, M_NODE = 3, M_NAME = 4, M_DISTINCT = 5, M_KIND = 6, M_LOCATION = 7, M_NAMED = 10 };
template <class F> inline void metadataRefs(u32 id, u32 n, F f) {
    // Debug information (12 and up) is not needed: shaders for release do not have it.
    if (id == M_VALUE) { if (n > 0) f(0u, R_TYPE); if (n > 1) f(1u, R_VALUE); }
    else if (id == M_NAMED) for (u32 i = 0; i < n; i++) f(i, R_NODE);
    else if (id == M_NODE || id == M_DISTINCT) for (u32 i = 0; i < n; i++) f(i, R_NODE_OR_NONE);
    else if (id != M_STRING && id != M_NAME && id != M_KIND) bad("debug information");
}

// Bits, the least significant first.
struct Bits {
    Raw out;
    u64 word = 0;
    unsigned used = 0;
    void put(u64 v, unsigned n) {
        while (n) {
            const unsigned k = std::min(n, 64 - used);
            word |= (k == 64 ? v : v & ((1ull << k) - 1)) << used;
            used += k; n -= k;
            v = k == 64 ? 0 : v >> k;
            if (used == 64) { const size_t at = out.size(); out.resize(at + 8); memcpy(&out[at], &word, 8); word = 0; used = 0; }
        }
    }
    void vbr(u64 v, unsigned w) {
        const u64 top = 1ull << (w - 1);
        while (v >= top) { put((v & (top - 1)) | top, w); v >>= w - 1; }
        put(v, w);
    }
    void align() {  // to 32 bits, and everything into `out`
        if (used % 32) put(0, 32 - used % 32);
        if (used) { const size_t at = out.size(); out.resize(at + 4); memcpy(&out[at], &word, 4); word = 0; used = 0; }
    }
};

struct Op { enum Kind : uint8_t { LITERAL = 0, FIXED = 1, VBR = 2, ARRAY = 3, CHAR6 = 4 } kind; u64 value; };
typedef std::vector<Op> Abbreviation;
inline bool char6(u64 c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_'; }
inline u32 char6Code(u64 c) { return c >= 'a' && c <= 'z' ? (u32)c - 'a' : c >= 'A' && c <= 'Z' ? (u32)c - 'A' + 26 : c >= '0' && c <= '9' ? (u32)c - '0' + 52 : c == '.' ? 62 : 63; }

// Writes blocks of LLVM's bitstream.
struct Writer {
    Bits b;
    struct Open { size_t at; u32 width; const std::vector<Abbreviation>* shared; std::vector<Abbreviation> own; };
    std::vector<Open> open;
    u32 width() const { return open.empty() ? 2 : open.back().width; }
    void enter(u32 id, u32 w, const std::vector<Abbreviation>* shared = nullptr) {
        b.put(1, width()); b.vbr(id, 8); b.vbr(w, 4); b.align();
        open.push_back({b.out.size(), w, shared, {}});
        b.put(0, 32); b.align();
    }
    void leave() {
        b.put(0, width()); b.align();
        const u32 size = (u32)((b.out.size() - open.back().at) / 4 - 1);
        memcpy(&b.out[open.back().at], &size, 4);
        open.pop_back();
    }
    void define(const Abbreviation& a) {
        b.put(2, width()); b.vbr(a.size(), 5);
        for (const Op& o : a) {
            b.put(o.kind == Op::LITERAL, 1);
            if (o.kind == Op::LITERAL) { b.vbr(o.value, 8); continue; }
            b.put(o.kind, 3);
            if (o.kind == Op::FIXED || o.kind == Op::VBR) b.vbr(o.value, 5);
        }
    }
    int add(const Abbreviation& a) { define(a); open.back().own.push_back(a); return (int)((open.back().shared ? open.back().shared->size() : 0) + open.back().own.size() - 1); }
    void one(const Op& o, u64 v) {
        if (o.kind == Op::FIXED) b.put(v, (unsigned)o.value);
        else if (o.kind == Op::VBR) b.vbr(v, (unsigned)o.value);
        else if (o.kind == Op::CHAR6) b.put(char6Code(v), 6);
    }
    void record(u32 id, const u64* ops, u32 n, int abbreviation = -1) {
        if (abbreviation < 0) {
            b.put(3, width()); b.vbr(id, 6); b.vbr(n, 6);
            for (u32 i = 0; i < n; i++) b.vbr(ops[i], 6);
            return;
        }
        const Open& o = open.back();
        const size_t s = o.shared ? o.shared->size() : 0;
        const Abbreviation& a = (size_t)abbreviation < s ? (*o.shared)[abbreviation] : o.own[abbreviation - s];
        b.put(4 + abbreviation, width());
        one(a[0], id);
        u32 k = 0;
        for (size_t i = 1; i < a.size(); i++) {
            if (a[i].kind == Op::ARRAY) { b.vbr(n - k, 6); for (; k < n; k++) one(a[i + 1], ops[k]); break; }
            if (k >= n) bad("abbreviation");
            one(a[i], ops[k++]);
        }
    }
};

struct Builder {
    const Table& t;
    Arena& memory;
    Group::Shader& in;

    // A reference while the module is being put together: what it is in the two high bits, and its number there.
    enum Space : u32 { S_MODULE = 0, S_CONSTANT = 1u << 30, S_ARGUMENT = 2u << 30, S_RESULT = 3u << 30, S_MASK = 3u << 30 };
    static const u32 INLINE = 1u << 31;  // of types, constants and nodes: number among those the shader brings, not known yet

    struct Type { u32 id; u32 n; u64* ops; std::string name; };
    struct Constant { u32 id, type; u32 n; u64* ops; };  // values as Space
    struct Meta { u32 id; u32 n; u64* ops; };
    struct Named { std::string name; u32 n; u64* ops; };
    std::vector<Type> types;
    std::vector<Constant> constants;
    std::vector<Meta> metas;
    std::vector<Named> named;
    std::vector<std::string> kinds;
    std::vector<u32> typeOf_, constantOf, metaOf, kindOf;          // number in the shared table -> here
    std::vector<u32> inlineTypes, inlineConstants, inlineMetas, inlineKinds;
    u32 typeBias = 0, valueBias = 0, metaBias = 0, kindBias = 0;
    std::vector<Rec*> globals, functions, aliases, others;
    Rec *version = nullptr, *layout = nullptr;
    u32 moduleValues = 0;

    enum OperandKind : uint8_t { O_LITERAL, O_TYPE, O_VALUE, O_SIGNED, O_ABSOLUTE };
    struct Operand { u32 value; OperandKind kind; bool forward; };
    struct Inst { u32 id, n, first; u64* ops; u32 type; bool value; };
    struct Body { Node* node; u32 args; std::vector<Inst> insts; std::vector<Operand> operands; u32 results = 0; u64 blocks = 0; bool hasBlocks = false; std::vector<u32> resultTypes; u32 functionType = 0; Rec* blockRecord = nullptr; };
    std::vector<Body> bodies;

    Builder(const Table& table, Arena& a, Group::Shader& s) : t(table), memory(a), in(s), typeOf_(table.types.size(), NONE), constantOf(table.constants.size(), NONE), metaOf(table.metadata.size(), NONE), kindOf(table.names.size(), NONE) {}

    static bool shared(u64 ref, u32 bias) { return ref >= bias && ref < 0x7fffffff; }
    u64* copy(const std::vector<u64>& v) { u64* p = memory.take(v.size()); std::copy(v.begin(), v.end(), p); return p; }

    // ---- bringing what the shader uses from the table; everything it needs comes before it
    u32 pullType(u64 i) {
        if (i >= t.types.size()) bad("type");
        if (typeOf_[(size_t)i] != NONE) return typeOf_[(size_t)i];
        const Table::Item& s = t.types[(size_t)i];
        Type x{s.id, (u32)s.ops.size(), copy(s.ops), s.name};
        typeRefs(x.id, x.n, [&](u32 k) { x.ops[k] = pullType(x.ops[k]); });
        types.push_back(x);
        return typeOf_[(size_t)i] = (u32)types.size() - 1;
    }
    u32 pullConstant(u64 i) {
        if (i >= t.constants.size()) bad("constant");
        if (constantOf[(size_t)i] != NONE) return constantOf[(size_t)i];
        const Table::Item& s = t.constants[(size_t)i];
        Constant c{s.id, pullType(s.type), (u32)s.ops.size(), copy(s.ops)};
        constantRefs(c.id, c.n, [&](u32 k, Ref r) { c.ops[k] = r == R_TYPE ? pullType(c.ops[k]) : S_CONSTANT | pullConstant(c.ops[k]); });
        constants.push_back(c);
        return constantOf[(size_t)i] = (u32)constants.size() - 1;
    }
    u32 pullMeta(u64 i) {
        if (i >= t.metadata.size()) bad("metadata");
        if (metaOf[(size_t)i] != NONE) return metaOf[(size_t)i];
        const Table::Item& s = t.metadata[(size_t)i];
        Meta m{s.id, (u32)s.ops.size(), copy(s.ops)};
        metadataRefs(m.id, m.n, [&](u32 k, Ref r) {
            u64& o = m.ops[k];
            if (r == R_TYPE) o = pullType(o);
            else if (r == R_VALUE) o = S_CONSTANT | pullConstant(o);
            else if (r == R_NODE) o = pullMeta(o);
            else if (o && (u32)o != NONE) o = pullMeta(o - 1) + 1;
        });
        if (m.id == M_NAMED) { named.push_back({s.name, m.n, m.ops}); return metaOf[(size_t)i] = 0; }
        metas.push_back(m);
        const u32 here = (u32)metas.size() - 1;
        metadataRefs(m.id, m.n, [&](u32 k, Ref r) { if (r == R_NODE_OR_NONE && (u32)m.ops[k] == NONE) m.ops[k] = (u64)here + 1; });
        return metaOf[(size_t)i] = here;
    }
    u32 pullKind(u64 i) {
        if (i >= t.names.size()) bad("kind");
        if (kindOf[(size_t)i] != NONE) return kindOf[(size_t)i];
        kinds.push_back(t.names[(size_t)i]);
        return kindOf[(size_t)i] = (u32)kinds.size() - 1;
    }
    const std::string& name(u64 i) { if (i >= t.names.size()) bad("name"); return t.names[(size_t)i]; }
    // A name is its number in the table, or its letters and a mark at the end.
    std::string text(const Rec& r, u32 from = 0) {
        if (r.count == from + 1) return name(r.ops[from]);
        std::string s;
        for (u32 i = from; i + 1 < r.count; i++) s += (char)r.ops[i];
        return s;
    }
    void typeRef(u64& o) { o = shared((u32)o, typeBias) ? pullType((u32)o - typeBias) : (o | INLINE); }
    static u32 found(const std::vector<u32>& list, u64 ref) { const u32 i = (u32)ref; if (!(i & INLINE)) return i; if ((i & ~INLINE) >= list.size()) bad("reference"); return list[i & ~INLINE]; }

    void biases(const Rec& r) { if (r.count < 3) bad("header"); typeBias = (u32)r.ops[0]; valueBias = (u32)r.ops[1]; metaBias = (u32)r.ops[2]; }

    void readTypes(Node& b) {
        std::string pending;
        for (Rec& r : b.records) {
            if (r.id == HEADER) { biases(r); continue; }
            if (r.id == T_NAME) { pending = text(r); continue; }
            Type x{r.id, r.count, r.ops, pending};
            pending.clear();
            typeRefs(x.id, x.n, [&](u32 k) { typeRef(x.ops[k]); });
            types.push_back(x);
            inlineTypes.push_back((u32)types.size() - 1);
        }
        // From here on every type is known by its place.
        for (Type& x : types) typeRefs(x.id, x.n, [&](u32 k) { x.ops[k] = found(inlineTypes, x.ops[k]); });
    }
    u32 laterType(u64 o) { typeRef(o); return found(inlineTypes, o); }

    // Numbers of the values the shader brings: those of the module, its constants, then arguments and results.
    u32 brought(u64 a) {
        if (a < moduleValues) return (u32)a;
        a -= moduleValues;
        if (a >= inlineConstants.size()) bad("value");
        return S_CONSTANT | inlineConstants[(size_t)a];
    }
    void readConstants(Node& b) {
        u32 type = NONE;
        std::vector<std::pair<u32, u32>> later;  // constant, operand: brought ones that may come after
        for (Rec& r : b.records) {
            if (r.id == HEADER) { biases(r); continue; }
            if (r.id == C_TYPE) { if (!r.count) bad("constant"); type = laterType(r.ops[0]); continue; }
            Constant c{r.id, type, r.count, r.ops};
            if (type == NONE) bad("constant");
            std::vector<u32> wait;
            constantRefs(c.id, c.n, [&](u32 k, Ref ref) {
                u64& o = c.ops[k];
                if (ref == R_TYPE) o = laterType(o);
                else if (shared((u32)o, valueBias)) o = S_CONSTANT | pullConstant((u32)o - valueBias);
                else wait.push_back(k);
            });
            constants.push_back(c);
            inlineConstants.push_back((u32)constants.size() - 1);
            for (u32 k : wait) later.push_back({(u32)constants.size() - 1, k});
        }
        for (auto& l : later) { u64& o = constants[l.first].ops[l.second]; o = brought((u32)o); }
    }
    u32 valueRef(u64 o) { return shared((u32)o, valueBias) ? S_CONSTANT | pullConstant((u32)o - valueBias) : brought((u32)o); }

    void readMetadata(Node& b) {
        if (!b.records.empty() && b.records[0].id == KIND_HEADER) {
            for (Rec& r : b.records) {
                if (r.id == KIND_HEADER) { if (!r.count) bad("kind"); kindBias = (u32)r.ops[0]; continue; }
                if (r.id == KIND_LIST) {
                    std::string s;
                    if (r.count == 1) s = name(r.ops[0]);
                    else for (u32 i = 0; i < r.count; i++) s += (char)r.ops[i];
                    for (size_t a = 0; a <= s.size();) {
                        size_t e = std::min(s.find('\n', a), s.size());
                        auto it = t.nameIds.find(s.substr(a, e - a));
                        if (it != t.nameIds.end()) pullKind(it->second);
                        a = e + 1;
                    }
                    continue;
                }
                std::string s;
                for (u32 i = 1; i < r.count; i++) s += (char)r.ops[i];
                kinds.push_back(s);
                inlineKinds.push_back((u32)kinds.size() - 1);
            }
            return;
        }
        std::string pending;
        std::vector<std::pair<u64*, bool>> later;
        for (Rec& r : b.records) {
            if (r.id == HEADER) { biases(r); continue; }
            if (r.id == M_NAME) { pending = text(r); continue; }
            Meta m{r.id, r.count, r.ops};
            const size_t from = later.size();
            metadataRefs(m.id, m.n, [&](u32 k, Ref ref) {
                u64& o = m.ops[k];
                if (ref == R_TYPE) o = laterType(o);
                else if (ref == R_VALUE) o = valueRef(o);
                else if (ref == R_NODE) { if (shared((u32)o, metaBias)) o = pullMeta((u32)o - metaBias); else later.push_back({&o, false}); }
                else if ((u32)o && (u32)o != NONE) { if (shared((u32)o - 1, metaBias)) o = pullMeta((u32)o - 1 - metaBias) + 1; else later.push_back({&o, true}); }
            });
            (void)from;
            if (m.id == M_NAMED) { named.push_back({pending, m.n, m.ops}); pending.clear(); continue; }
            pending.clear();
            metas.push_back(m);
            const u32 here = (u32)metas.size() - 1;
            metadataRefs(m.id, m.n, [&](u32 k, Ref ref) { if (ref == R_NODE_OR_NONE && (u32)m.ops[k] == NONE) m.ops[k] = (u64)here + 1; });
            inlineMetas.push_back(here);
        }
        for (auto& l : later) {
            const u64 i = *l.first - (l.second ? 1 : 0);
            if (i >= inlineMetas.size()) bad("node");
            *l.first = (u64)inlineMetas[(size_t)i] + (l.second ? 1 : 0);
        }
    }

    // ---- functions
    bool returnsValue(u32 type) const { return type < types.size() && types[type].n > 1 && types[types[type].ops[1]].id != T_VOID; }
    bool gives(const Rec& r) const {
        switch (r.id) {
        case I_BLOCKS: case I_BRANCH: case I_SWITCH: case I_UNREACHABLE: case I_STORE: case I_STORE2: return false;
        case I_RETURN: return r.count > 0;
        case I_CALL: case I_CALL2: {
            if (r.count < 4) bad("call");
            const u32 f = (u32)r.ops[2];
            if (shared(f, typeBias)) return t.returns(f - typeBias);
            if (f >= inlineTypes.size()) bad("call");
            return returnsValue(inlineTypes[f]);
        }
        default: return true;
        }
    }
    static bool ends(u32 id) { return id == I_RETURN || id == I_BRANCH || id == I_SWITCH || id == I_UNREACHABLE; }

    // Turns the tiles back into records, in the numbers of the shader.
    void expand(const Group::Tiles& g, const std::vector<Rec>& plain, std::vector<Rec>& out) {
        const u32 items = (u32)g.tile.size();
        std::vector<u32> first(items);  // values before every item
        std::vector<int64_t> recent, distant, args, before;  // recent and distant: the last used at the front
        const uint8_t *which = g.which, *near_ = g.near_, *far_ = g.far_;
        auto byte = [](const uint8_t*& p, const uint8_t* end) { if (p >= end) bad("tile"); return *p++; };
        u32 values = 0, block = 0, last = NONE;
        size_t nextPlain = 0;
        for (u32 i = 0; i < items; i++) {
            first[i] = values;
            if (!g.tile[i]) {
                if (nextPlain >= plain.size()) bad("tile");
                const Rec& r = plain[nextPlain++];
                out.push_back(r);
                values += gives(r);
                block += ends(r.id);
                continue;
            }
            u32 n = byte(which, g.whichEnd);
            if (n < 0x40) {
                if (last == NONE || n >= t.tiles[last].nexts) bad("tile");
                n = t.nexts[t.tiles[last].next + n];
            } else if (n < 0x80) n -= 0x40;
            else if (n < 0xC0) { const u32 low = byte(which, g.whichEnd); n = 64 + ((n & 0x3F) << 8 | low); }
            else { const u32 mid = byte(which, g.whichEnd), low = byte(which, g.whichEnd); n = 64 + 16384 + ((n & 0x2F) << 16 | mid << 8 | low); }
            if (n >= t.tiles.size()) bad("tile");
            const Table::Tile& tile = t.tiles[last = n];
            auto back = [&](u32 code) { const u32 k = code >> 3; if (!k || k > i) bad("tile"); return (int64_t)first[i - k] + (code & 7); };
            const u32 guessed = g.guess[i] ? byte(near_, g.nearEnd) : 0;
            args.clear();
            for (u32 a = 0; a < tile.arguments; a++) {
                int64_t v;
                if (a < 8 && guessed >> a & 1) v = back(tile.guess[a]);
                else {
                    const u32 code = byte(near_, g.nearEnd);
                    if (code < 8) { if (code >= before.size()) bad("tile"); v = before[code]; }
                    else if (code < 0xC0) v = back(code);
                    else if (code < 0xFD) { if (code - 0xC0 >= recent.size()) bad("tile"); v = recent[code - 0xC0]; }
                    else if (code == 0xFE) {
                        const u64 k = number(far_, g.farEnd);
                        if (k >= distant.size()) bad("tile");
                        v = distant[(size_t)k];
                        distant.erase(distant.begin() + (size_t)k);
                        distant.insert(distant.begin(), v);
                    } else {
                        const u64 k = number(far_, g.farEnd);
                        v = code == 0xFD ? (int64_t)values - (int64_t)k : sign(k);
                        distant.insert(distant.begin(), v);
                    }
                }
                args.push_back(v);
                auto it = std::find(recent.begin(), recent.end(), v);
                if (it != recent.end()) recent.erase(it);
                else if (recent.size() == 61) recent.pop_back();
                recent.insert(recent.begin(), v);
            }
            const u32 start = values;
            const uint8_t *p = t.code.data() + tile.at, *end = p + tile.size;
            for (u32 k = 0; k < tile.instructions; k++) {
                const u64 head = number(p, end);
                Rec r;
                r.id = (u32)(head >> 2);
                r.count = (u32)number(p, end);
                if (r.count > 65536) bad("tile");
                r.ops = memory.take(r.count);
                const bool phi = r.id == I_PHI;
                auto relative = [&](int64_t v) { const int64_t d = (int64_t)values - v; return phi ? signUp(d) : (u64)(u32)d; };
                for (u32 o = 0; o < r.count; o++) {
                    const u64 packed = number(p, end), v = packed >> 3;
                    switch (packed & 7) {
                    case 1: r.ops[o] = (u64)((int64_t)block + sign(v)); break;
                    case 2: r.ops[o] = v + typeBias; break;
                    case 3: r.ops[o] = phi ? (v + valueBias) << 1 : v + valueBias; break;
                    case 4: r.ops[o] = relative((int64_t)start + (int64_t)v); break;
                    case 5: if (v >= args.size()) bad("tile"); r.ops[o] = relative(args[(size_t)v]); break;
                    default: r.ops[o] = v;
                    }
                }
                out.push_back(r);
                values += head & 1;
                block += (u32)(head >> 1 & 1);
            }
            before.assign(args.begin(), args.begin() + std::min<size_t>(args.size(), 8));
        }
        if (nextPlain != plain.size()) bad("tile");
    }

    void readFunction(Body& f) {
        Node& b = *f.node;
        for (auto& kid : b.blocks) if (kid->id == ATTACHMENT) readAttachments(*kid);
        if (b.records.empty() || b.records.back().id != HEADER || !b.records.back().count) bad("function");
        valueBias = (u32)b.records.back().ops[0];
        b.records.pop_back();
        std::vector<Rec> records, plain;
        const Group::Tiles* tiles = nullptr;
        for (Rec& r : b.records) {
            if (r.id == TILES) { tiles = in.tiles.at(r.count).get(); continue; }
            if (r.id == I_BLOCKS) { f.blockRecord = &r; continue; }
            plain.push_back(r);
        }
        if (tiles) expand(*tiles, plain, records);
        else records.swap(plain);

        const u32 base = moduleValues + (u32)inlineConstants.size(), firstResult = base + f.args;
        auto absolute = [&](u64 a) -> u32 { return a < base ? brought(a) : a < firstResult ? S_ARGUMENT | (u32)(a - base) : S_RESULT | (u32)(a - firstResult); };
        f.insts.reserve(records.size());
        for (Rec& r : records) {
            Inst x{r.id, r.count, (u32)f.operands.size(), r.ops, NONE, gives(r)};
            f.operands.resize(f.operands.size() + r.count, Operand{0, O_LITERAL, false});
            Operand* o = f.operands.data() + x.first;
            const u32 anchor = firstResult + f.results, n = r.count;
            u32 k = 0;
            auto type = [&] { if (k < n) { o[k] = {laterType((u32)r.ops[k]), O_TYPE, false}; k++; } };
            auto value = [&](bool typed) {
                if (k >= n) return;
                const u32 ref = (u32)r.ops[k];
                if (shared(ref, valueBias)) { o[k++] = {S_CONSTANT | pullConstant(ref - valueBias), O_VALUE, false}; return; }
                const u32 a = anchor - ref;  // the ones ahead wrap around
                const bool ahead = ref > anchor;
                o[k++] = {absolute(a), O_VALUE, ahead || !ref};
                if (ahead && typed) type();
            };
            auto fixed = [&] { if (k < n) { const u32 ref = (u32)r.ops[k]; o[k] = {shared(ref, valueBias) ? S_CONSTANT | pullConstant(ref - valueBias) : absolute(ref), O_ABSOLUTE, false}; k++; } };
            switch (r.id) {
            case I_UNREACHABLE: break;
            case I_EXTRACT_VALUE: value(true); break;
            case I_EXTRACT: value(true); value(true); break;
            case I_INSERT: value(true); value(false); value(true); break;
            case I_INSERT_VALUE: value(true); value(true); break;
            case I_ATOMIC: case I_BINARY: case I_COMPARE: case I_COMPARE2: value(true); value(false); break;
            case I_GEP: k = 1; type(); while (k < n) value(true); break;
            case I_GEP_IN: while (k < n) value(true); break;
            case I_CAST: value(true); type(); break;
            case I_SELECT: value(true); value(false); value(true); break;
            case I_SHUFFLE: value(true); value(false); value(true); break;
            case I_EXCHANGE: value(true); value(false); value(false); break;
            case I_RETURN: if (n) value(true); break;
            case I_BRANCH: if (n > 1) { k = 2; value(false); } break;
            case I_SWITCH: type(); value(false); for (k++; k < n; k++) fixed(); break;
            case I_PHI:
                type();
                for (k = 1; k < n; k += 2) {
                    const u32 ref = (u32)r.ops[k];
                    if (shared(ref >> 1, valueBias)) { o[k] = {S_CONSTANT | pullConstant((ref >> 1) - valueBias), O_SIGNED, false}; continue; }
                    const int64_t d = sign(r.ops[k]);
                    o[k] = {absolute((u64)((int64_t)anchor - d)), O_SIGNED, d <= 0};
                }
                break;
            case I_ALLOCA: type(); type(); fixed(); break;
            case I_LOAD: value(true); if (k + 3 == n) type(); break;
            case I_STORE: value(true); value(true); break;
            case I_STORE2: value(true); k++; value(false); break;
            case I_CALL: case I_CALL2: k = 2; type(); while (k < n) value(false); break;
            default: bad("instruction");
            }
            f.results += x.value;
            f.insts.push_back(x);
        }
        for (Operand& o : f.operands) if (o.kind >= O_VALUE && (o.value & S_MASK) == S_RESULT && (o.value & ~S_MASK) >= f.results) bad("value");
        for (auto& kid : b.blocks) if (kid->id == SYMBOLS) for (Rec& r : kid->records) if (r.id == 1 && r.count) r.ops[0] = absolute(r.ops[0]);
    }
    void readAttachments(Node& b) {
        for (Rec& r : b.records) for (u32 i = r.count % 2; i + 1 < r.count; i += 2) {
            u64 &kind = r.ops[i], &node = r.ops[i + 1];
            if (shared(kind, kindBias)) kind = pullKind(kind - kindBias);
            else { if (kind >= inlineKinds.size()) bad("kind"); kind = inlineKinds[(size_t)kind]; }
            if (shared(node, metaBias)) node = pullMeta(node - metaBias);
            else { if (node >= inlineMetas.size()) bad("node"); node = inlineMetas[(size_t)node]; }
        }
    }

    // ---- LLVM's ValueEnumerator: the order of everything
    std::vector<u32> typeNew, typeOrder;                       // number + 1 (~0: a named structure on its way)
    struct Entry { u32 value; u32 count; };                    // value: S_MODULE or S_CONSTANT
    std::vector<Entry> values;
    std::vector<u32> moduleNew, constantNew;                   // + 1
    std::vector<u32> metaNew, metaOrder;
    std::vector<uint8_t> typesSeen;
    std::vector<u32> moduleTypes, pointerTo;
    bool anyString = false;
    u32 voidType = NONE, labelType = NONE, boolType = NONE;

    u32 typeWith(u32 id, std::initializer_list<u64> ops) {
        for (u32 i = 0; i < types.size(); i++) {
            const Type& x = types[i];
            if (x.id == id && x.n == ops.size() && x.name.empty() && id != T_NAMED && id != T_OPAQUE && std::equal(ops.begin(), ops.end(), x.ops)) return i;
        }
        types.push_back({id, (u32)ops.size(), copy(std::vector<u64>(ops)), ""});
        notePointer((u32)types.size() - 1);
        return (u32)types.size() - 1;
    }
    void notePointer(u32 i) {
        const Type& x = types[i];
        if (x.id != T_POINTER || x.n < 2 || x.ops[1]) return;
        if (x.ops[0] >= pointerTo.size()) pointerTo.resize(std::max<size_t>((size_t)x.ops[0] + 1, types.size()), 0);
        pointerTo[(size_t)x.ops[0]] = i + 1;
    }
    u32 pointer(u32 to, u32 space) {
        if (!space) {
            if (to < pointerTo.size() && pointerTo[to]) return pointerTo[to] - 1;
            types.push_back({T_POINTER, 2, copy({to, 0}), ""});
            notePointer((u32)types.size() - 1);
            return (u32)types.size() - 1;
        }
        return typeWith(T_POINTER, {to, space});
    }
    void useType(u32 i) {
        if (i >= types.size()) return;
        if (typeNew.size() < types.size()) typeNew.resize(types.size(), 0);
        if (typeNew[i]) return;
        const u32 id = types[i].id, n = types[i].n;
        const u64* ops = types[i].ops;
        if (id == T_NAMED || id == T_OPAQUE) typeNew[i] = NONE;
        typeRefs(id, n, [&](u32 k) { useType((u32)ops[k]); });
        if (typeNew[i] && typeNew[i] != NONE) return;
        typeOrder.push_back(i);
        typeNew[i] = (u32)typeOrder.size();
    }
    u32& place(u32 v) { return v & S_CONSTANT ? constantNew[v & ~S_MASK] : moduleNew[v]; }
    u32 typeOfModule(u32 v) const { return v & S_CONSTANT ? constants[v & ~S_MASK].type : moduleTypes[v]; }
    void useValue(u32 v) {
        if (u32 p = place(v)) { values[p - 1].count++; return; }
        useType(typeOfModule(v));
        if (v & S_CONSTANT) { const Constant& c = constants[v & ~S_MASK]; constantRefs(c.id, c.n, [&](u32 k, Ref r) { if (r == R_VALUE) useValue((u32)c.ops[k]); }); }
        values.push_back({v, 1});
        place(v) = (u32)values.size();
    }
    void useOperandType(u32 v) {
        const bool constant = v & S_CONSTANT;
        if (constant && typesSeen[v & ~S_MASK]) return;
        useType(typeOfModule(v));
        if (!constant) return;
        typesSeen[v & ~S_MASK] = 1;
        if (place(v)) return;
        const Constant& c = constants[v & ~S_MASK];
        constantRefs(c.id, c.n, [&](u32 k, Ref r) { if (r == R_VALUE) useOperandType((u32)c.ops[k]); });
    }
    void useMeta(u32 i) {
        if (i >= metas.size() || metaNew[i]) return;
        metaNew[i] = NONE;
        const Meta& m = metas[i];
        anyString |= m.id == M_STRING;
        metadataRefs(m.id, m.n, [&](u32 k, Ref r) {
            if (r == R_VALUE) useValue((u32)m.ops[k]);
            else if (r == R_NODE) useMeta((u32)m.ops[k]);
            else if (r == R_NODE_OR_NONE && m.ops[k]) useMeta((u32)m.ops[k] - 1);
        });
        metaOrder.push_back(i);
        metaNew[i] = (u32)metaOrder.size();
    }
    bool integers(u32 i) const { return types[i].id == T_INT || (types[i].id == T_VECTOR && types[i].n > 1 && integers((u32)types[i].ops[1])); }
    // By type and by how much they are used; then the integers first, with the partition of Microsoft's library.
    void sortConstants(Entry* a, Entry* z) {
        if (z - a < 2) return;
        std::stable_sort(a, z, [&](const Entry& x, const Entry& y) { const u32 p = typeNew[typeOfModule(x.value)], q = typeNew[typeOfModule(y.value)]; return p != q ? p < q : x.count > y.count; });
        auto whole = [&](const Entry& e) { return integers(typeOfModule(e.value)); };
        for (; a != z; a++) {
            if (whole(*a)) continue;
            do { if (a == --z) return; } while (!whole(*z));
            std::swap(*a, *z);
        }
    }

    u32 valueType(const Body& f, u32 v) const {
        const u32 i = v & ~S_MASK;
        switch (v & S_MASK) {
        case S_RESULT: return i < f.resultTypes.size() ? f.resultTypes[i] : 0;
        case S_ARGUMENT: return (u32)types[f.functionType].ops[2 + i];
        default: return typeOfModule(v);
        }
    }
    u32 operandType(const Body& f, const Inst& x, u32 k) const {
        if (k >= x.n) return 0;
        const Operand* o = f.operands.data() + x.first;
        return o[k].forward && k + 1 < x.n && o[k + 1].kind == O_TYPE ? o[k + 1].value : valueType(f, o[k].value);
    }
    u32 nth(const Body& f, const Inst& x, u32 n) const {
        for (u32 i = 0; i < x.n; i++) { const Operand& o = f.operands[x.first + i]; if ((o.kind == O_VALUE || o.kind == O_SIGNED) && !n--) return i; }
        return NONE;
    }
    u32 inside(u32 type, u64 index) const {
        const Type& x = types[type];
        if (x.id == T_STRUCT || x.id == T_NAMED) return index + 1 < x.n ? (u32)x.ops[(size_t)index + 1] : 0;
        return x.id == T_ARRAY || x.id == T_VECTOR ? (u32)x.ops[1] : type;
    }
    u32 element(u32 type) const { const Type& x = types[type]; return x.id == T_POINTER ? (u32)x.ops[0] : x.id == T_ARRAY || x.id == T_VECTOR ? (u32)x.ops[1] : type; }
    u32 resultType(const Body& f, const Inst& x) {
        const Operand* o = f.operands.data() + x.first;
        switch (x.id) {
        case I_CAST: case I_LOAD: case I_PHI: { u32 r = 0; for (u32 i = 0; i < x.n; i++) if (o[i].kind == O_TYPE) r = o[i].value; return r; }
        case I_ALLOCA: return pointer(o[0].value, 0);
        case I_COMPARE: case I_COMPARE2: {
            const u32 a = operandType(f, x, 0);
            if (boolType == NONE) boolType = typeWith(T_INT, {1});
            return types[a].id == T_VECTOR ? typeWith(T_VECTOR, {types[a].ops[0], boolType}) : boolType;
        }
        case I_EXTRACT: return element(operandType(f, x, 0));
        case I_SHUFFLE: { const u32 v = operandType(f, x, 0), m = operandType(f, x, nth(f, x, 2)); return typeWith(T_VECTOR, {types[m].n ? types[m].ops[0] : 0, element(v)}); }
        case I_EXTRACT_VALUE: { u32 type = operandType(f, x, 0); for (u32 i = 1; i < x.n; i++) if (o[i].kind == O_LITERAL) type = inside(type, x.ops[i]); return type; }
        case I_GEP: {
            const u32 p = operandType(f, x, 2);
            u32 type = o[1].value, step = 0;
            for (u32 i = 0; i < x.n; i++) {
                if (o[i].kind != O_VALUE) continue;
                if (step++ < 2) continue;
                u64 index = 0;
                if ((o[i].value & S_MASK) == S_CONSTANT) { const Constant& c = constants[o[i].value & ~S_MASK]; if (c.id == C_INT && c.n) index = (u64)sign(c.ops[0]); }
                type = inside(type, index);
            }
            return pointer(type, types[p].id == T_POINTER ? (u32)types[p].ops[1] : 0);
        }
        case I_EXCHANGE: { const u32 v = operandType(f, x, nth(f, x, 1)), b = typeWith(T_INT, {1}); return typeWith(T_STRUCT, {0, v, b}); }
        case I_CALL: case I_CALL2: return (u32)types[o[2].value].ops[1];
        default: return operandType(f, x, 0);
        }
    }

    std::vector<std::vector<Entry>> locals;  // constants of every function
    void order() {
        for (u32 i = 0; i < types.size(); i++) notePointer(i);
        for (Rec* g : globals) moduleTypes.push_back(pointer((u32)g->ops[0], g->count > 1 ? (u32)(g->ops[1] >> 2) : 0));
        for (Rec* g : functions) moduleTypes.push_back(pointer((u32)g->ops[0], 0));
        for (Rec* g : aliases) moduleTypes.push_back((u32)g->ops[0]);
        const u32 metadataType = typeWith(T_METADATA, {});
        voidType = typeWith(T_VOID, {});
        for (u32 i = 0; i < types.size(); i++) if (types[i].id == T_LABEL) { labelType = i; break; }
        typeNew.assign(types.size(), 0);
        moduleNew.assign(moduleValues, 0);
        constantNew.assign(constants.size(), 0);
        metaNew.assign(metas.size(), 0);
        typesSeen.assign(constants.size(), 0);

        for (u32 i = 0; i < moduleValues; i++) useValue(i);
        const size_t firstConstant = values.size();
        for (Rec* g : globals) if (g->count > 2 && g->ops[2]) useValue((u32)g->ops[2] - 1);
        for (Rec* g : aliases) if (g->count > 1) useValue((u32)g->ops[1]);
        for (u32 k : {13u, 10u, 14u}) for (Rec* g : functions) if (g->count > k && g->ops[k]) useValue((u32)g->ops[k] - 1);
        useType(metadataType);
        for (Named& n : named) for (u32 i = 0; i < n.n; i++) useMeta((u32)n.ops[i]);

        std::vector<std::vector<Entry>> collected(bodies.size());
        std::vector<u32> stamp(constants.size(), 0), slot(constants.size(), 0);
        size_t which = 0;
        for (Rec* g : functions) {
            const Type ft = types[(size_t)g->ops[0]];
            for (u32 i = 2; i < ft.n; i++) useType((u32)ft.ops[i]);
            if ((g->count > 2 && g->ops[2]) || which >= bodies.size()) continue;
            Body& f = bodies[which++];
            std::vector<Entry>& mine = collected[which - 1];
            std::function<void(u32)> collect = [&](u32 v) {
                if (!(v & S_CONSTANT)) return;  // of the module
                const u32 i = v & ~S_MASK;
                if (stamp[i] == which) { mine[slot[i]].count++; return; }
                const Constant& c = constants[i];
                constantRefs(c.id, c.n, [&](u32 k, Ref r) { if (r == R_VALUE) collect((u32)c.ops[k]); });
                stamp[i] = (u32)which;
                slot[i] = (u32)mine.size();
                mine.push_back({v, 1});
            };
            const Node* attached = nullptr;
            for (auto& kid : f.node->blocks) if (kid->id == ATTACHMENT) attached = kid.get();
            size_t attachment = 0;
            f.resultTypes.reserve(f.results);
            for (u32 index = 0; index < f.insts.size(); index++) {
                Inst& x = f.insts[index];
                x.type = x.value ? resultType(f, x) : voidType;
                if (x.value) f.resultTypes.push_back(x.type);
                const Operand* o = f.operands.data() + x.first;
                const bool branch = x.id == I_BRANCH || x.id == I_SWITCH;
                if (branch && labelType == NONE) labelType = typeWith(T_LABEL, {});
                // The operands as the instruction has them, which is not always as the record does.
                u32 first = NONE, end = NONE;
                if (x.id == I_BRANCH) first = x.n > 1 ? 2 : NONE;
                else if (x.id == I_SWITCH) first = 1;
                else if (x.id == I_STORE) first = nth(f, x, 1);
                else if (x.id == I_SELECT) first = nth(f, x, 2);
                else if (x.id == I_CALL || x.id == I_CALL2) end = 3;
                auto type = [&](u32 k) { const u32 v = o[k].value; if (v & (1u << 31)) useType(valueType(f, v)); else useOperandType(v); };
                if (first < x.n) type(first);
                if (branch) useType(labelType);
                for (u32 k = 0; k < x.n; k++) if (k != first && k != end && o[k].kind >= O_VALUE) type(k);
                if (end < x.n) type(end);
                useType(x.type);
                for (u32 k = 0; k < x.n; k++) if (o[k].kind >= O_VALUE && (o[k].value & S_MASK) == S_CONSTANT) collect(o[k].value);
                for (; attached && attachment < attached->records.size(); attachment++) {
                    const Rec& a = attached->records[attachment];
                    if (a.count % 2 == 0 || a.ops[0] != index) break;
                    for (u32 k = 2; k < a.count; k += 2) useMeta((u32)a.ops[k]);
                }
            }
        }
        if (typeNew.size() < types.size()) typeNew.resize(types.size(), 0);
        sortConstants(values.data() + firstConstant, values.data() + values.size());
        for (size_t i = firstConstant; i < values.size(); i++) place(values[i].value) = (u32)i + 1;
        for (auto& list : collected) {
            list.erase(std::remove_if(list.begin(), list.end(), [&](const Entry& e) { return place(e.value) != 0; }), list.end());
            sortConstants(list.data(), list.data() + list.size());
        }
        locals.swap(collected);
        for (u32 i = 0; i < types.size(); i++) if (!typeNew[i] || typeNew[i] == NONE) { typeOrder.push_back(i); typeNew[i] = (u32)typeOrder.size(); }
        for (u32 i = 0; i < metas.size(); i++) if (!metaNew[i] || metaNew[i] == NONE) { metaOrder.push_back(i); metaNew[i] = (u32)metaOrder.size(); }
    }

    // ---- LLVM's BitcodeWriter
    u32 argumentBase = 0, resultBase = 0;
    u32 final_(u32 v) {
        switch (v & S_MASK) {
        case S_ARGUMENT: return argumentBase + (v & ~S_MASK);
        case S_RESULT: return resultBase + (v & ~S_MASK);
        default: { const u32 p = place(v); if (!p) bad("a constant without a place"); return p - 1; }
        }
    }
    static Op lit(u64 v) { return {Op::LITERAL, v}; }
    static Op fix(u64 v) { return {Op::FIXED, v}; }
    static Op vbr(u64 v) { return {Op::VBR, v}; }
    static Op array() { return {Op::ARRAY, 0}; }
    static Op six() { return {Op::CHAR6, 0}; }
    std::vector<u64> wide(const std::string& s) { std::vector<u64> v; for (char c : s) v.push_back((u64)(int64_t)(signed char)c); return v; }

    void writeConstants(Writer& w, const Entry* a, const Entry* z, bool module, u32 width, const std::vector<Abbreviation>& info) {
        w.enter(CONSTANTS, width, &info);
        int aggregate = -1, string = -1, seven = -1, six_ = -1;
        if (module) {
            aggregate = w.add({lit(C_AGGREGATE), array(), fix(bitsFor((u32)values.size() + 1))});
            string = w.add({lit(C_STRING), array(), fix(8)});
            seven = w.add({lit(C_CSTRING), array(), fix(7)});
            six_ = w.add({lit(C_CSTRING), array(), six()});
        }
        u32 last = NONE;
        std::vector<u64> ops;
        for (; a != z; a++) {
            const Constant& c = constants[a->value & ~S_MASK];
            const u64 type = typeNew[c.type] - 1;
            if (type != last) { w.record(C_TYPE, &type, 1, 0); last = (u32)type; }
            ops.assign(c.ops, c.ops + c.n);
            constantRefs(c.id, c.n, [&](u32 k, Ref r) { ops[k] = r == R_TYPE ? typeNew[(size_t)ops[k]] - 1 : final_((u32)ops[k]); });
            int how = -1;
            if (c.id == C_INT) how = 1;
            else if (c.id == C_CAST) how = 2;
            else if (c.id == C_AGGREGATE) how = aggregate;
            else if (c.id == C_STRING) how = string;
            else if (c.id == C_CSTRING && module) {
                const bool s6 = std::all_of(ops.begin(), ops.end(), char6), s7 = std::all_of(ops.begin(), ops.end(), [](u64 v) { return !(v & 0x80); });
                how = s6 ? six_ : s7 ? seven : -1;
            }
            w.record(c.id, ops.data(), c.n, how);
        }
        w.leave();
    }
    void writeSymbols(Writer& w, Node& b, const std::vector<Abbreviation>& info) {
        w.enter(SYMBOLS, b.width, &info);
        for (Rec& r : b.records) {
            int how = -1;
            if (r.count) {
                const bool s6 = std::all_of(r.ops + 1, r.ops + r.count, char6), s7 = std::all_of(r.ops + 1, r.ops + r.count, [](u64 v) { return !(v & 0x80); });
                if (r.id == 1) { r.ops[0] = final_((u32)r.ops[0]); how = s6 ? 2 : s7 ? 1 : 0; }
                else if (r.id == 2) how = s6 ? 3 : 0;
            }
            w.record(r.id, r.ops, r.count, how);
        }
        w.leave();
    }
    void plainBlock(Writer& w, Node& b) {
        w.enter(b.id, b.width);
        for (auto& e : b.elements) if (e.block) plainBlock(w, *b.blocks[e.index]); else w.record(b.records[e.index].id, b.records[e.index].ops, b.records[e.index].count);
        w.leave();
    }
    void writeFunction(Writer& w, Body& f, std::vector<Entry>& own, const std::vector<Abbreviation>& info, const std::vector<Abbreviation>& constInfo, const std::vector<Abbreviation>& symInfo) {
        argumentBase = (u32)values.size();
        const Node* constNode = nullptr;
        for (auto& kid : f.node->blocks) if (kid->id == CONSTANTS) constNode = kid.get();
        for (size_t i = 0; i < own.size(); i++) place(own[i].value) = argumentBase + f.args + (u32)i + 1;
        resultBase = argumentBase + f.args + (u32)own.size();
        w.enter(FUNCTION, f.node->width, &info);
        if (f.blockRecord) w.record(I_BLOCKS, f.blockRecord->ops, f.blockRecord->count);
        if (constNode && !own.empty()) writeConstants(w, own.data(), own.data() + own.size(), false, constNode->width, constInfo);
        u32 here = resultBase;
        for (const Inst& x : f.insts) {
            const Operand* o = f.operands.data() + x.first;
            for (u32 k = 0; k < x.n; k++) switch (o[k].kind) {
                case O_LITERAL: break;
                case O_TYPE: x.ops[k] = typeNew[o[k].value] - 1; break;
                case O_ABSOLUTE: x.ops[k] = final_(o[k].value); break;
                case O_VALUE: x.ops[k] = (u32)(here - final_(o[k].value)); break;
                case O_SIGNED: x.ops[k] = signUp((int64_t)here - (int64_t)final_(o[k].value)); break;
            }
            const bool ahead = x.n && o[0].kind >= O_VALUE && o[0].forward;
            int how = -1;
            switch (x.id) {
            case I_LOAD: how = ahead ? -1 : 0; break;
            case I_BINARY: how = ahead ? -1 : x.n > 3 ? 2 : 1; break;
            case I_CAST: how = ahead ? -1 : 3; break;
            case I_RETURN: how = !x.n ? 4 : x.n == 1 && !ahead ? 5 : -1; break;
            case I_UNREACHABLE: how = 6; break;
            case I_GEP: how = 7; break;
            default: break;
            }
            w.record(x.id, x.ops, x.n, how);
            here += x.value;
        }
        for (auto& e : f.node->elements) {
            if (!e.block) continue;
            Node& kid = *f.node->blocks[e.index];
            if (kid.id == CONSTANTS) continue;
            if (kid.id == SYMBOLS) { writeSymbols(w, kid, symInfo); continue; }
            if (kid.id == ATTACHMENT) for (Rec& r : kid.records) for (u32 k = r.count % 2 + 1; k < r.count; k += 2) r.ops[k] = metaNew[(size_t)r.ops[k]] - 1;
            plainBlock(w, kid);
        }
        w.leave();
        for (const Entry& e : own) place(e.value) = 0;
    }

    Raw write() {
        Node& root = *in.module;
        Node *info = nullptr, *groups = nullptr, *attributes = nullptr, *typeNode = nullptr, *constNode = nullptr, *metaNode = nullptr, *kindNode = nullptr, *symbols = nullptr;
        std::vector<Node*> rest;
        for (auto& b : root.blocks) switch (b->id) {
            case INFO: info = b.get(); break;
            case ATTRIBUTE_GROUPS: groups = b.get(); break;
            case ATTRIBUTES: attributes = b.get(); break;
            case TYPES: typeNode = b.get(); break;
            case CONSTANTS: constNode = b.get(); break;
            case SYMBOLS: symbols = b.get(); break;
            case METADATA: (metaNode ? kindNode : metaNode) = b.get(); break;
            case FUNCTION: break;
            default: rest.push_back(b.get());
        }
        const u32 bits = bitsFor((u32)typeOrder.size() + 1);
        std::vector<Abbreviation> symInfo = {{fix(3), vbr(8), array(), fix(8)}, {lit(1), vbr(8), array(), fix(7)}, {lit(1), vbr(8), array(), six()}, {lit(2), vbr(8), array(), six()}};
        std::vector<Abbreviation> constInfo = {{lit(C_TYPE), fix(bits)}, {lit(C_INT), vbr(8)}, {lit(C_CAST), fix(4), fix(bits), vbr(8)}, {lit(C_NULL)}};
        std::vector<Abbreviation> funcInfo = {{lit(I_LOAD), vbr(6), fix(bits), vbr(4), fix(1)}, {lit(I_BINARY), vbr(6), vbr(6), fix(4)}, {lit(I_BINARY), vbr(6), vbr(6), fix(4), fix(7)},
                                              {lit(I_CAST), vbr(6), fix(bits), fix(4)}, {lit(I_RETURN)}, {lit(I_RETURN), vbr(6)}, {lit(I_UNREACHABLE)}, {lit(I_GEP), fix(1), fix(bits), array(), vbr(6)}};
        Writer w;
        w.b.put(0xdec04342, 32);
        w.enter(MODULE, root.width);
        if (!version) bad("module");
        w.record(version->id, version->ops, version->count);
        if (info) {
            w.enter(INFO, info->width);
            for (u32 id : info->infoIds) {
                const u64 op = id;
                w.record(1, &op, 1);
                const std::vector<Abbreviation>* list = id == SYMBOLS ? &symInfo : id == CONSTANTS ? &constInfo : id == FUNCTION ? &funcInfo : nullptr;
                if (list) for (const Abbreviation& a : *list) w.define(a);
            }
            w.leave();
        }
        if (groups) plainBlock(w, *groups);
        if (attributes) plainBlock(w, *attributes);

        w.enter(TYPES, typeNode->width);
        const int aPointer = w.add({lit(T_POINTER), fix(bits), lit(0)}), aFunction = w.add({lit(T_FUNCTION), fix(1), array(), fix(bits)}), aStruct = w.add({lit(T_STRUCT), fix(1), array(), fix(bits)});
        const int aName = w.add({lit(T_NAME), array(), six()}), aNamed = w.add({lit(T_NAMED), fix(1), array(), fix(bits)}), aArray = w.add({lit(T_ARRAY), vbr(8), fix(bits)});
        u64 many = typeOrder.size();
        w.record(T_COUNT, &many, 1);
        std::vector<u64> ops;
        for (u32 i : typeOrder) {
            const Type& x = types[i];
            if (!x.name.empty()) { ops = wide(x.name); w.record(T_NAME, ops.data(), (u32)ops.size(), std::all_of(ops.begin(), ops.end(), char6) ? aName : -1); }
            ops.assign(x.ops, x.ops + x.n);
            typeRefs(x.id, x.n, [&](u32 k) { ops[k] = typeNew[(size_t)ops[k]] - 1; });
            w.record(x.id, ops.data(), x.n, x.id == T_POINTER ? (ops[1] ? -1 : aPointer) : x.id == T_FUNCTION ? aFunction : x.id == T_STRUCT ? aStruct : x.id == T_NAMED ? aNamed : x.id == T_ARRAY ? aArray : -1);
        }
        w.leave();

        ops = wide("dxil-ms-dx");
        w.record(2, ops.data(), (u32)ops.size());
        if (layout) { ops = wide(text(*layout)); w.record(3, ops.data(), (u32)ops.size()); }
        for (Rec* r : others) w.record(r->id, r->ops, r->count);

        u32 alignment = 0, top = 0;
        auto align = [&](const Rec* r, u32 k) { if (r->count > k && r->ops[k]) alignment = std::max(alignment, (u32)r->ops[k] - 1); };
        bool aligned = false;
        for (Rec* g : globals) {
            g->ops[0] = typeNew[(size_t)g->ops[0]] - 1;
            if (g->count > 2 && g->ops[2]) g->ops[2] = (u64)final_((u32)g->ops[2] - 1) + 1;
            top = std::max(top, (u32)g->ops[0]);
            align(g, 4); aligned |= g->count > 4 && g->ops[4];
        }
        for (Rec* g : functions) {
            g->ops[0] = typeNew[(size_t)g->ops[0]] - 1;
            for (u32 k : {10u, 13u, 14u}) if (g->count > k && g->ops[k]) g->ops[k] = (u64)final_((u32)g->ops[k] - 1) + 1;
            align(g, 5); aligned |= g->count > 5 && g->ops[5];
        }
        if (!globals.empty()) {
            const int simple = w.add({lit(7), fix(bitsFor(top + 1)), vbr(6), vbr(6), fix(5), aligned ? fix(bitsFor(alignment + 2)) : lit(0), lit(0)});
            for (Rec* g : globals) w.record(7, g->ops, g->count, g->count == 6 ? simple : -1);
        }
        for (Rec* g : functions) w.record(g->id, g->ops, g->count);
        for (Rec* g : aliases) { g->ops[0] = typeNew[(size_t)g->ops[0]] - 1; g->ops[1] = final_((u32)g->ops[1]); w.record(g->id, g->ops, g->count); }

        if (constNode && values.size() > moduleValues) writeConstants(w, values.data() + moduleValues, values.data() + values.size(), true, constNode->width, constInfo);
        else if (constNode) writeConstants(w, nullptr, nullptr, true, constNode->width, constInfo);
        if (metaNode && (!metas.empty() || !named.empty())) {
            w.enter(METADATA, metaNode->width);
            const int aString = anyString ? w.add({lit(M_STRING), array(), fix(8)}) : -1;
            const int aNode = !named.empty() ? w.add({lit(M_NAME), array(), fix(8)}) : -1;
            for (u32 i : metaOrder) {
                const Meta& m = metas[i];
                ops.assign(m.ops, m.ops + m.n);
                metadataRefs(m.id, m.n, [&](u32 k, Ref r) {
                    if (r == R_TYPE) ops[k] = typeNew[(size_t)ops[k]] - 1;
                    else if (r == R_VALUE) ops[k] = final_((u32)ops[k]);
                    else if (r == R_NODE) ops[k] = metaNew[(size_t)ops[k]] - 1;
                    else if (ops[k]) ops[k] = metaNew[(size_t)ops[k] - 1];
                });
                w.record(m.id, ops.data(), m.n, m.id == M_STRING ? aString : -1);
            }
            for (Named& n : named) {
                ops = wide(n.name);
                w.record(M_NAME, ops.data(), (u32)ops.size(), aNode);
                ops.assign(n.ops, n.ops + n.n);
                for (u64& o : ops) o = metaNew[(size_t)o] - 1;
                w.record(M_NAMED, ops.data(), n.n);
            }
            w.leave();
        }
        if (kindNode && !kinds.empty()) {
            w.enter(METADATA, kindNode->width);
            for (size_t i = 0; i < kinds.size(); i++) { ops = wide(kinds[i]); ops.insert(ops.begin(), i); w.record(M_KIND, ops.data(), (u32)ops.size()); }
            w.leave();
        }
        if (symbols && !symbols->records.empty()) {
            for (Rec& r : symbols->records) if (r.id == 1 && r.count) {
                const std::string s = text(r, 1);
                u64* p = memory.take(s.size() + 1);
                p[0] = r.ops[0];
                for (size_t i = 0; i < s.size(); i++) p[1 + i] = (u64)(int64_t)(signed char)s[i];
                r.ops = p; r.count = (u32)s.size() + 1;
            }
            writeSymbols(w, *symbols, symInfo);
        }
        for (size_t i = 0; i < bodies.size(); i++) writeFunction(w, bodies[i], locals[i], funcInfo, constInfo, symInfo);
        for (Node* b : rest) plainBlock(w, *b);
        w.leave();
        w.b.align();
        return std::move(w.b.out);
    }

    Raw build() {
        Node& root = *in.module;
        for (Rec& r : root.records) moduleValues += r.id == 7 || r.id == 8 || r.id == 9;
        size_t body = 0;
        for (auto& e : root.elements) {
            if (e.block) {
                Node& b = *root.blocks[e.index];
                if (b.id == TYPES) readTypes(b);
                else if (b.id == CONSTANTS) readConstants(b);
                else if (b.id == METADATA) readMetadata(b);
                else if (b.id == FUNCTION) {
                    if (body >= bodies.size()) bad("function");
                    bodies[body].node = &b;
                    readFunction(bodies[body++]);
                }
                continue;
            }
            Rec& r = root.records[e.index];
            if (r.id == 1) version = &r;
            else if (r.id == 3) layout = &r;
            else if (r.id == 7) { if (r.count < 3) bad("global"); r.ops[0] = laterType(r.ops[0]); globals.push_back(&r); }
            else if (r.id == 9) { if (r.count < 2) bad("alias"); r.ops[0] = laterType(r.ops[0]); aliases.push_back(&r); }
            else if (r.id == 8) {
                if (r.count == 1) {
                    if (r.ops[0] >= t.functions.size()) bad("function");
                    const Table::Item& s = t.functions[(size_t)r.ops[0]];
                    r.ops = copy(s.ops); r.count = (u32)s.ops.size();
                    r.ops[0] = pullType(r.ops[0]);
                } else { if (r.count < 3) bad("function"); r.ops[0] = laterType(r.ops[0]); }
                if (types[(size_t)r.ops[0]].id != T_FUNCTION || types[(size_t)r.ops[0]].n < 2) bad("function");
                if (!r.ops[2]) { bodies.emplace_back(); bodies.back().functionType = (u32)r.ops[0]; bodies.back().args = types[(size_t)r.ops[0]].n - 2; }
                functions.push_back(&r);
            } else others.push_back(&r);
        }
        if (body != bodies.size()) bad("function");
        for (Rec* g : globals) if (g->ops[2]) g->ops[2] = (u64)valueRef(g->ops[2] - 1) + 1;
        order();
        return write();
    }
};

// The signature Microsoft's validator leaves: MD5 with its padding in another place.
inline void signature(const uint8_t* d, size_t n, uint8_t (&out)[16]) {
    static const u32 K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    static const int R[16] = {7,12,17,22,5,9,14,20,4,11,16,23,6,10,15,21};
    u32 s[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    auto block = [&](const uint8_t* p) {
        u32 m[16], a = s[0], b = s[1], c = s[2], e = s[3];
        memcpy(m, p, 64);
        for (int i = 0; i < 64; i++) {
            u32 f; int g;
            if (i < 16) { f = (b & c) | (~b & e); g = i; } else if (i < 32) { f = (e & b) | (~e & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ e; g = (3 * i + 5) % 16; } else { f = c ^ (b | ~e); g = 7 * i % 16; }
            const u32 x = a + f + K[i] + m[g], r = R[i / 16 * 4 + i % 4];
            a = e; e = c; c = b; b += x << r | x >> (32 - r);
        }
        s[0] += a; s[1] += b; s[2] += c; s[3] += e;
    };
    size_t i = 0;
    for (; i + 64 <= n; i += 64) block(d + i);
    const size_t left = n - i;
    const u32 bits = (u32)n * 8, tail = bits >> 2 | 1;
    uint8_t z[64] = {};
    if (left >= 56) {
        memcpy(z, d + i, left); z[left] = 0x80; block(z);
        memset(z, 0, 64); memcpy(z, &bits, 4); memcpy(z + 60, &tail, 4); block(z);
    } else { memcpy(z, &bits, 4); if (left) memcpy(z + 4, d + i, left); z[4 + left] = 0x80; memcpy(z + 60, &tail, 4); block(z); }
    memcpy(out, s, 16);
}

// The whole shader, as Unreal hands it over. `same`: whether its signature is the one it came with.
inline Raw build(const Table& t, Group& g, bool* same = nullptr) {
    Arena memory;
    Group::Shader s;
    g.read(s, memory);
    Builder b(t, memory, s);
    const Raw code = b.build();
    Raw c(32);
    memcpy(&c[0], "DXBC", 4);
    const u32 one = 1, parts = (u32)s.parts.size();
    memcpy(&c[20], &one, 4); memcpy(&c[28], &parts, 4);
    c.resize(32 + 4 * parts);
    auto put = [&](u32 v) { const size_t at = c.size(); c.resize(at + 4); memcpy(&c[at], &v, 4); };
    for (u32 i = 0; i < parts; i++) {
        const u32 at = (u32)c.size();
        memcpy(&c[32 + 4 * i], &at, 4);
        put(s.parts[i].first);
        Raw& p = s.parts[i].second;
        if (s.parts[i].first == 0x4C495844) {
            put((u32)code.size() + 24);
            c.insert(c.end(), s.program, s.program + 4);
            put((u32)(code.size() + 24) / 4); put(0x4C495844);
            c.insert(c.end(), s.program + 4, s.program + 8);
            put(16); put((u32)code.size());
            c.insert(c.end(), code.begin(), code.end());
            continue;
        }
        if (p.size() == 8) {  // it may be the name of one that many shaders share
            u64 h; memcpy(&h, p.data(), 8);
            auto it = t.parts.find(h);
            if (it != t.parts.end()) p.assign(t.partBytes.begin() + it->second.first, t.partBytes.begin() + it->second.first + it->second.second);
        }
        put((u32)p.size());
        c.insert(c.end(), p.begin(), p.end());
    }
    const u32 size = (u32)c.size();
    memcpy(&c[24], &size, 4);
    uint8_t sum[16];
    signature(&c[20], c.size() - 20, sum);
    if (same) *same = !memcmp(sum, s.sum, 16);
    memcpy(&c[4], s.sum, 16);
    c.insert(c.begin(), s.before.begin(), s.before.end());
    c.insert(c.end(), s.after.begin(), s.after.end());
    return c;
}
}  // namespace columns
}  // namespace unreal
