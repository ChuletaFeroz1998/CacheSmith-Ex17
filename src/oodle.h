// Decompressor for Oodle's Kraken, Mermaid and Selkie formats, the ones Unreal Engine 5 uses for shaders, and for the one
// of its smallest data in Unreal 6.
// Written for CacheSmith after oozextract (https://github.com/lvlvllvlvllvlvl/oozextract, which says MIT), a Rust port of
// ooz by Powzix (https://github.com/powzix/ooz, Copyright (C) 2016 Powzix, GNU GPL version 3 or later). Treated as derived
// from ooz: this file is under the GPL 3.0 or later. No code or library from Oodle itself.
// Every read and write is checked: damaged data gives an exception, never an access outside the buffers.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace oodle {
typedef uint8_t u8;
inline void need(bool ok) { if (!ok) throw std::runtime_error("damaged Oodle data"); }
inline int log2i(uint32_t v) { return 31 - __builtin_clz(v); }

struct View {  // some bytes; whoever made it keeps them alive
    const u8* d = nullptr; size_t n = 0;
    u8 at(size_t i) const { need(i < n); return d[i]; }
};

// Bits from the most significant one, forwards or (back) from the last byte to the first. Zeros after the end.
struct Bits {
    const u8* d; int64_t n; bool back; int64_t pos = 0;
    Bits(const u8* p, const u8* end, bool backwards = false) : d(p), n(end - p), back(backwards) {}
    uint32_t byte(int64_t i) const { return i < n ? d[back ? n - 1 - i : i] : 0; }
    uint32_t peek() const {  // the next 32 bits
        int64_t i = pos >> 3;
        uint64_t v = 0;
        for (int k = 0; k < 5; k++) v = v << 8 | byte(i + k);
        return (uint32_t)(v >> (8 - (pos & 7)));
    }
    uint32_t take(int k) {
        need(k >= 0 && k <= 32);
        if (!k) return 0;
        uint32_t v = peek() >> (32 - k);
        pos += k;
        return v;
    }
    int zeros() const { uint32_t v = peek(); return v ? __builtin_clz(v) : 32; }
    size_t used() const { return (size_t)((pos + 7) >> 3); }
    int gamma() { int z = zeros(); need(z < 8); return (int)take(2 * (z + 1)) - 1; }
    int distance(int v) {
        if (v < 0xF0) { int k = (v >> 4) + 4; return (int)(((1u << k | take(k)) << 4) + (v & 15)) - 248; }
        int k = v - 0xF0 + 4;
        uint32_t high = 1u << k | take(k);
        return (int)(8322816 + (high << 12) + take(12));
    }
    uint32_t length() { int z = zeros(); need(z <= 12); pos += z; return take(z + 7) - 64; }
    int fluff(int symbols) {
        if (symbols == 256) return 0;
        uint32_t x = 2 * std::min(257 - symbols, symbols);
        int y = log2i(x - 1) + 1;
        uint32_t v = peek() >> (32 - y), z = (1u << y) - x;
        if (v >> 1 >= z) { pos += y; return (int)(v - z); }
        pos += y - 1;
        return (int)(v >> 1);
    }
};

struct Range { int symbol, count; };

class Decoder {
    std::vector<std::vector<u8>> pool;  // decoded streams of the current block
    int depth = 0;

    u8* fresh(size_t n) { pool.emplace_back(n + 1); return pool.back().data(); }
    static uint32_t be(const u8* p, int n) { uint32_t v = 0; while (n--) v = v << 8 | *p++; return v; }
    static uint32_t le(const u8* p, int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << 8 * i; return v; }
    static size_t left(const u8* p, const u8* end) { return (size_t)(end - p); }

    // ---- one compressed stream: its header, then one of several codings
    struct Head { int type; size_t size, plain; };
    static Head head(const u8*& p, const u8* end, size_t most) {
        Head h;
        need(left(p, end) >= 2);
        h.type = p[0] >> 4 & 7;
        if (!h.type) {
            if (p[0] & 0x80) { h.size = be(p, 2) & 0xFFF; p += 2; }
            else { need(left(p, end) >= 3); h.size = be(p, 3); need(h.size <= 0x3FFFF); p += 3; }
            h.plain = h.size;
        } else if (p[0] & 0x80) {
            need(left(p, end) >= 3);
            uint32_t v = be(p, 3);
            h.size = v & 0x3FF;
            h.plain = h.size + (v >> 10 & 0x3FF) + 1;
            p += 3;
        } else {
            need(left(p, end) >= 5);
            uint32_t v = be(p + 1, 4);
            h.size = v & 0x3FFFF;
            h.plain = ((v >> 18 | (uint32_t)p[0] << 14) & 0x3FFFF) + 1;
            need(h.size < h.plain);
            p += 5;
        }
        need(h.size <= left(p, end) && h.plain <= most);
        return h;
    }
    View stream(const u8*& p, const u8* end, size_t most) {
        Head h = head(p, end, most);
        const u8* from = p;
        p += h.size;
        if (!h.type) return {from, h.size};
        need(++depth < 20);
        u8* out = fresh(h.plain);
        if (h.type == 2 || h.type == 4) huffman(from, p, out, h.plain, h.type == 4);
        else if (h.type == 5) several(from, p, out, h.plain);
        else if (h.type == 3) runs(from, p, out, h.plain);
        else if (h.type == 1) tans(from, p, out, h.plain);
        else need(false);
        depth--;
        return {out, h.plain};
    }

    // ---- Huffman
    static void lengthsRice(Bits& b, int* v, int n) {  // zeros before a one
        for (int i = 0; i < n; i++) {
            int c = 0;
            for (int z; (z = b.zeros()) == 32; b.pos += 32, c += 32) need(b.pos < b.n * 8);
            int z = b.zeros();
            b.pos += z + 1;
            v[i] = c + z;
            need(b.pos <= b.n * 8 && v[i] < 256);
        }
    }
    static std::vector<Range> ranges(int symbols, int fluff, const int* more, Bits& b) {
        std::vector<Range> r;
        int at = 0, used = 0;
        if (fluff & 1) { int v = *more++; need(v < 8); at = (int)b.take(v + 1) + (1 << (v + 1)) - 1; }
        for (int i = 0; i < fluff >> 1; i++) {
            int v = *more++;
            need(v < 9);
            int count = (int)b.take(v) + (1 << v);
            v = *more++;
            need(v < 8);
            int space = (int)b.take(v + 1) + (1 << (v + 1)) - 1;
            r.push_back({at, count});
            used += count;
            at += count + space;
        }
        need(at < 256 && used < symbols && at + symbols - used <= 256);
        r.push_back({at, symbols - used});
        return r;
    }
    struct Lut { u8 len[2048], sym[2048]; };
    void huffman(const u8* p, const u8* end, u8* out, size_t n, bool halves) {
        Bits b(p, end);
        std::vector<u8> codes[12];  // symbols of every code length
        int count = 0, only = 0;
        if (!b.take(1)) {
            if (b.take(1)) {
                int sym = 0, avg = 32, forced = (int)b.take(2);
                bool skip = b.take(1);
                while (sym != 256) {
                    if (!skip) { sym += b.gamma(); if (sym >= 256) break; }
                    skip = false;
                    int k = b.gamma();
                    need(k > 0 && sym + k <= 256);
                    count += k;
                    while (k--) {
                        int z = b.zeros();
                        need(z < 32 && z + forced + 1 <= 32);
                        int v = (int)b.take(z + forced + 1) + (z - 1) * (1 << forced);
                        int len = (-(v & 1) ^ (v >> 1)) + ((avg + 2) >> 2);
                        need(len >= 1 && len <= 11);
                        avg = len + ((3 * avg + 2) >> 2);
                        codes[len].push_back((u8)sym++);
                    }
                }
                need(sym == 256 && count >= 2);
            } else {
                count = (int)b.take(8);
                need(count);
                if (count == 1) only = (int)b.take(8);
                else {
                    int w = (int)b.take(3);
                    need(w <= 4);
                    for (int i = 0; i < count; i++) { int s = (int)b.take(8), len = (int)b.take(w) + 1; need(len <= 11); codes[len].push_back((u8)s); }
                }
            }
        } else {
            need(!b.take(1));
            int forced = (int)b.take(2);
            count = (int)b.take(8) + 1;
            int extra = b.fluff(count), len[512 + 8];
            need(count + extra <= 512);
            lengthsRice(b, len, count + extra);
            for (int i = 0; i < count; i++) len[i] = len[i] << forced | (int)b.take(forced);
            int sum = 0x1E;
            for (int i = 0; i < count; i++) {
                int v = -(len[i] & 1) ^ (len[i] >> 1);
                len[i] = v + (sum >> 2) + 1;
                need(len[i] >= 1 && len[i] <= 11);
                sum += v;
            }
            int k = 0;
            for (const Range& r : ranges(count, extra, len + count, b)) for (int i = 0; i < r.count; i++) codes[len[k++]].push_back((u8)(r.symbol + i));
            only = codes[len[0]].empty() ? 0 : codes[len[0]][0];
        }
        p += std::min(b.used(), left(p, end));
        if (count == 1) { memset(out, only, n); return; }
        Lut t;
        uint32_t slot = 0;
        for (int len = 1; len <= 11; len++) for (u8 s : codes[len]) for (int k = 0; k < 1 << (11 - len); k++, slot++) {
            need(slot < 2048);
            uint32_t r = 0;
            for (int i = 0; i < 11; i++) r |= (slot >> i & 1) << (10 - i);
            t.len[r] = (u8)len;
            t.sym[r] = s;
        }
        need(slot == 2048);
        if (!halves) {
            need(left(p, end) >= 3);
            size_t mid = le(p, 2);
            three(p + 2, end, mid, out, n, t);
        } else {
            need(left(p, end) >= 6);
            size_t half = (n + 1) >> 1, mid = le(p, 3);
            p += 3;
            need(mid <= left(p, end));
            const u8* second = p + mid;
            need(mid >= 2 && left(second, end) >= 3);
            three(p + 2, second, le(p, 2), out, half, t);
            three(second + 2, end, le(second, 2), out + half, n - half, t);
        }
    }
    // Three interleaved bit streams: one from the start, one from the end backwards and one from `mid`.
    static void three(const u8* p, const u8* end, size_t mid, u8* out, size_t n, const Lut& t) {
        need(end >= p && mid <= left(p, end));
        struct S { const u8* d; int64_t n; int step; uint64_t v = 0; int have = 0; int64_t at = 0, bits = 0; } s[3] = {
            {p, end - p, 1}, {end - 1, end - p, -1}, {p + mid, (int64_t)(left(p, end) - mid), 1}};
        auto fill = [](S& x) {
            while (x.have <= 48) { if (x.at < x.n) x.v |= (uint64_t)x.d[x.at * x.step] << x.have; x.at++; x.have += 8; }
        };
        auto one = [&](S& x) { uint32_t k = x.v & 0x7FF; int l = t.len[k]; x.v >>= l; x.have -= l; x.bits += l; return t.sym[k]; };
        size_t i = 0;
        for (; i + 12 <= n; i += 12) {  // at most 44 bits of each
            for (S& x : s) fill(x);
            for (int k = 0; k < 12; k += 3) { out[i + k] = one(s[0]); out[i + k + 1] = one(s[1]); out[i + k + 2] = one(s[2]); }
        }
        for (; i < n; i++) { S& x = s[i % 3]; fill(x); out[i] = one(x); }
        size_t a = (size_t)((s[0].bits + 7) >> 3), z = (size_t)((s[1].bits + 7) >> 3), m = (size_t)((s[2].bits + 7) >> 3);
        need(a == mid && mid + m + z == left(p, end));
    }

    // ---- runs of one byte
    void runs(const u8* p, const u8* end, u8* out, size_t n) {
        need(p < end);
        if (left(p, end) == 1) { memset(out, *p, n); return; }
        const u8 *c, *e;
        if (*p) {
            View v = stream(p, end, SIZE_MAX);
            u8* all = fresh(v.n + left(p, end));
            memcpy(all, v.d, v.n);
            memcpy(all + v.n, p, left(p, end));
            c = all;
            e = all + v.n + left(p, end);
        } else { c = p + 1; e = end; }
        u8* stop = out + n;
        u8 value = 0;
        auto put = [&](size_t copy, size_t fill) {
            need(copy <= left(c, e) && copy + fill <= (size_t)(stop - out));
            memcpy(out, c, copy);
            c += copy; out += copy;
            memset(out, value, fill);
            out += fill;
        };
        while (c < e) {
            uint32_t k = e[-1];
            if (!k || k > 0x2F) { e--; put(~k & 15, k >> 4); continue; }
            if (k == 1) { value = *c++; need(c < e); e--; continue; }
            need(left(c, e) >= 2);
            e -= 2;
            uint32_t v = le(e, 2);
            if (k >= 0x10) { v -= 4096; put(v & 0x3F, v >> 6); }
            else if (k >= 9) put(0, (size_t)(v - 0x8FF) * 128);
            else put((size_t)(v - 511) * 64, 0);
        }
        need(c == e && out == stop);
    }

    // ---- tANS
    struct Ent { uint32_t mask; u8 bits, sym; uint16_t base; };
    void tans(const u8* p, const u8* end, u8* out, size_t n) {
        need(left(p, end) >= 8 && n >= 5);
        Bits b(p, end);
        need(!b.take(1));
        int L = (int)b.take(2) + 8, size = 1 << L;
        std::vector<u8> ones;
        std::vector<uint32_t> more;  // symbol << 16 | weight
        if (b.take(1)) {
            int q = (int)b.take(3), count = (int)b.take(8) + 1;
            need(count >= 2);
            int extra = b.fluff(count), rice[512 + 16];
            need(count + extra <= 512);
            lengthsRice(b, rice, count + extra);
            int avg = 6, sum = 0, k = 0;
            for (const Range& r : ranges(count, extra, rice + count, b)) for (int i = 0; i < r.count; i++) {
                int bits = rice[k++] + q;
                need(bits <= 15);
                int v = (int)b.take(bits) + (1 << bits) - (1 << q), part = avg >> 2, limit = 2 * part;
                if (v <= limit) v = part + ((v >> 1) ^ -(v & 1));
                if (limit > v) limit = v;
                v++;
                avg += limit - part;
                need(v >= 1 && v <= size);
                if (v == 1) ones.push_back((u8)(r.symbol + i)); else more.push_back((uint32_t)(r.symbol + i) << 16 | (uint32_t)v);
                sum += v;
            }
            need(sum == size);
        } else {
            bool seen[256] = {};
            int count = (int)b.take(3) + 1, deltaBits = (int)b.take(log2i((uint32_t)L) + 1), weight = 0, total = 0;
            need(deltaBits && deltaBits <= L);
            for (int i = 0; i < count; i++) {
                int s = (int)b.take(8);
                need(!seen[s]);
                seen[s] = true;
                weight += (int)b.take(deltaBits);
                need(weight && weight <= size);
                if (weight == 1) ones.push_back((u8)s); else more.push_back((uint32_t)s << 16 | (uint32_t)weight);
                total += weight;
            }
            int s = (int)b.take(8);
            need(!seen[s] && size - total >= weight && size - total > 1);
            more.push_back((uint32_t)s << 16 | (uint32_t)(size - total));
            std::sort(ones.begin(), ones.end());
            std::sort(more.begin(), more.end());
        }
        p += std::min(b.used(), left(p, end));
        need(left(p, end) >= 8);

        // The table: symbols are dealt to four interleaved quarters.
        std::vector<Ent> t((size_t)size);
        need(ones.size() <= (size_t)size);
        int slots = size - (int)ones.size(), q = slots >> 2, place[4];
        place[0] = 0;
        place[1] = q + ((slots & 3) > 0);
        place[2] = place[1] + q + ((slots & 3) > 1);
        place[3] = place[2] + q + ((slots & 3) > 2);
        auto put = [&](int& at, const Ent& e) { need(at >= 0 && at < size); t[(size_t)at++] = e; };
        for (size_t i = 0; i < ones.size(); i++) t[(size_t)slots + i] = {(uint32_t)size - 1, (u8)L, ones[i], 0};
        int sum = 0;
        for (uint32_t m : more) {
            int weight = (int)(m & 0xFFFF);
            u8 sym = (u8)(m >> 16);
            if (weight > 4) {
                int sb = log2i((uint32_t)weight), z = L - sb, step = 1 << z, x = (1 << (sb + 1)) - weight;
                Ent e = {(1u << z) - 1, (u8)z, sym, (uint16_t)((size - 1) & (weight << z))};
                for (int j = 0; j < 4; j++) {
                    int y = (weight + ((sum - j - 1) & 3)) >> 2;
                    if (x >= y) { for (int i = 0; i < y; i++) { put(place[j], e); e.base = (uint16_t)(e.base + step); } x -= y; }
                    else {
                        for (int i = 0; i < x; i++) { put(place[j], e); e.base = (uint16_t)(e.base + step); }
                        z--;
                        need(z >= 0);
                        step >>= 1;
                        e.bits = (u8)z;
                        e.base = 0;
                        e.mask >>= 1;
                        for (int i = 0; i < y - x; i++) { put(place[j], e); e.base = (uint16_t)(e.base + step); }
                        x = weight;
                    }
                }
            } else {
                uint32_t bits = ((1u << weight) - 1) << (sum & 3);
                bits |= bits >> 4;
                for (int i = 0, w = weight; i < weight; i++, w++) {
                    int j = __builtin_ctz(bits), wb = log2i((uint32_t)w);
                    bits &= bits - 1;
                    need(j < 4);
                    put(place[j], {(1u << (L - wb)) - 1, (u8)(L - wb), sym, (uint16_t)((size - 1) & (w << (L - wb)))});
                }
            }
            sum += weight;
        }

        // Two bit streams, from the start and from the end, and five states that take turns.
        struct S { const u8* d; int64_t n; int step; uint64_t v = 0; int have = 0; int64_t at = 0, bits = 0; } s[2] = {{p, end - p, 1}, {end - 1, end - p, -1}};
        auto take = [](S& x, int k) {
            while (x.have < k) { if (x.at < x.n) x.v |= (uint64_t)x.d[x.at * x.step] << x.have; x.at++; x.have += 8; }
            uint32_t v = (uint32_t)(x.v & ((1ull << k) - 1));
            x.v >>= k; x.have -= k; x.bits += k;
            return v;
        };
        uint32_t state[5];
        state[0] = take(s[0], L); state[1] = take(s[1], L); state[2] = take(s[0], L); state[3] = take(s[1], L); state[4] = take(s[0], L);
        for (size_t i = 0; i < n - 5; i++) {
            uint32_t& x = state[i % 5];
            const Ent& e = t[x];
            out[i] = e.sym;
            x = take(s[i % 10 >= 5], e.bits) + e.base;
            need(x < (uint32_t)size);
        }
        need((size_t)((s[0].bits + 7) >> 3) + (size_t)((s[1].bits + 7) >> 3) == left(p, end));
        for (int i = 0; i < 5; i++) { need(state[i] < 256); out[n - 5 + i] = (u8)state[i]; }
    }

    // ---- a stream made of others
    void several(const u8* p, const u8* end, u8* out, size_t n) {
        need(left(p, end) >= 6);
        int count = *p & 0x7F;
        need(count >= 2);
        if (!(*p & 0x80)) {
            p++;
            for (; count--;) { View v = stream(p, end, n); memcpy(out, v.d, v.n); out += v.n; n -= v.n; }
            need(!n && p == end);
            return;
        }
        // Pieces of several streams, mixed.
        count = *p++ & 0x3F;
        if (!count) { View v = stream(p, end, n); memcpy(out, v.d, v.n); need(v.n == n && p == end); return; }
        std::vector<View> from((size_t)count + 1);
        size_t total = 0;
        for (int i = 1; i <= count; i++) { from[(size_t)i] = stream(p, end, SIZE_MAX); total += from[(size_t)i].n; }
        need(left(p, end) >= 3);
        uint32_t q = le(p, 2);
        p += 2;
        const u8* look = p;
        size_t indexes = head(look, end, total).plain;
        need(indexes >= 1);
        std::vector<u8> which(indexes), width;
        View v = stream(p, end, indexes);
        need(v.n == indexes);
        bool together = q & 0x8000;
        if (together) { width.resize(indexes); for (size_t i = 0; i < indexes; i++) { width[i] = v.d[i] >> 4; which[i] = v.d[i] & 15; } }
        else {
            memcpy(which.data(), v.d, indexes);
            View w = stream(p, end, indexes - 1);
            need(w.n == indexes - 1);
            width.assign(w.d, w.d + w.n);
            for (u8 x : width) need(x <= 16);
        }
        size_t bytes = q & 0x3FFF;
        need(bytes <= left(p, end));
        Bits a(p, p + bytes), z(p, p + bytes, true);
        std::vector<uint32_t> len;
        for (size_t i = 0; i < width.size(); i++) len.push_back(1u << width[i] | (i % 2 ? z : a).take(width[i]));
        p += bytes;
        need(!which[indexes - 1] && p == end);
        for (size_t i = 0; i + 1 < indexes; i++) {
            need(which[i] && which[i] <= count && i < len.size());
            View& f = from[which[i]];
            need(len[i] <= f.n && len[i] <= n);
            memcpy(out, f.d, len[i]);
            out += len[i]; n -= len[i];
            f.d += len[i]; f.n -= len[i];
        }
        need(!n);
        for (int i = 1; i <= count; i++) need(!from[(size_t)i].n);
    }

    // ---- copies. `base` is where the history starts and `stop` the end of the output.
    struct Out {
        u8 *base, *to, *stop;
        void literals(View& lit, size_t n, int64_t delta, bool add) {
            need(n <= lit.n && n <= (size_t)(stop - to));
            if (!add) memcpy(to, lit.d, n);
            else if (n) {
                need(delta < 0 && -delta <= to - base);
                for (size_t i = 0; i < n; i += 8) {  // eight at a time, like the format expects
                    u8 was[8];
                    size_t k = std::min<size_t>(8, n - i);
                    memcpy(was, to + i + delta, k);
                    for (size_t j = 0; j < k; j++) to[i + j] = (u8)(lit.d[i + j] + was[j]);
                }
            }
            to += n; lit.d += n; lit.n -= n;
        }
        void match(const int64_t delta, size_t n) {
            need(n <= (size_t)(stop - to) && delta < 0 && -delta <= to - base);
            const u8* f = to + delta;
            if ((size_t)-delta >= n) memcpy(to, f, n);
            else for (size_t i = 0; i < n; i += 8) { u8 t[8]; size_t k = std::min<size_t>(8, n - i); memcpy(t, f + i, k); memcpy(to + i, t, k); }
            to += n;
        }
    };

    void kraken(int mode, const u8* p, const u8* end, u8* base, u8* to, size_t size) {
        need(mode <= 1 && left(p, end) >= 13);
        Out o{base, to, to + size};
        if (to == base) { need(size >= 8); memcpy(to, p, 8); p += 8; o.to += 8; }
        need(!(*p & 0x80));
        View lit = stream(p, end, size), cmd = stream(p, end, size), low;
        need(left(p, end) >= 3);
        int scale = 0;
        if (*p & 0x80) scale = *p++ - 127;
        View packed = stream(p, end, cmd.n);
        if (scale && scale != 1) { low = stream(p, end, packed.n); need(low.n == packed.n); }
        View lens = stream(p, end, size >> 2);

        Bits a(p, end), z(p, end, true);
        int k = z.zeros();
        need(k <= 18);
        z.pos += k;
        size_t longs = z.take(k + 1) - 1;
        need(longs <= 512);
        std::vector<int64_t> offs(packed.n);
        for (size_t i = 0; i < packed.n; i++) {
            Bits& b = i % 2 ? z : a;
            int c = packed.d[i];
            if (!scale) offs[i] = -(int64_t)b.distance(c);
            else {
                need(c >> 3 <= 26);
                offs[i] = 8 - (int64_t)((uint32_t)(8 + (c & 7)) << (c >> 3) | b.take(c >> 3));
                if (scale != 1) offs[i] = offs[i] * scale - low.d[i];
            }
        }
        std::vector<uint32_t> big(longs), len(lens.n);
        for (size_t i = 0; i < longs; i++) big[i] = (i % 2 ? z : a).length();
        need(a.used() + z.used() == left(p, end));
        size_t next = 0;
        for (size_t i = 0; i < lens.n; i++) {
            uint32_t v = lens.d[i];
            if (v == 255) { need(next < longs); v = big[next++] + 255; }
            len[i] = v + 3;
        }
        need(next == longs);

        int64_t recent[7] = {0, 0, 0, -8, -8, -8, 0}, last = -8;
        size_t io = 0, il = 0;
        for (size_t i = 0; i < cmd.n; i++) {
            uint32_t f = cmd.d[i], n = f & 3, which = f >> 6, m = f >> 2 & 15;
            if (n == 3) { need(il < len.size()); n = len[il++]; }
            recent[6] = io < offs.size() ? offs[io] : 0;
            o.literals(lit, n, last, mode == 0);
            last = recent[which + 3];
            for (int j = (int)which + 3; j > 3; j--) recent[j] = recent[j - 1];
            recent[3] = last;
            if (which == 3) { need(io < offs.size()); io++; }
            if (m != 15) m += 2; else { need(il < len.size()); m = 14 + len[il++]; }
            o.match(last, m);
        }
        need(io == offs.size() && il == len.size() && lit.n == (size_t)(o.stop - o.to));
        o.literals(lit, lit.n, last, mode == 0);
    }

    void mermaid(int mode, const u8* p, const u8* end, u8* base, u8* to, size_t size) {
        need(mode <= 1 && left(p, end) >= 10);
        size_t before = (size_t)(to - base);
        if (!before) { need(size >= 8); memcpy(to, p, 8); p += 8; }
        View lit = stream(p, end, size), cmd = stream(p, end, size);
        size_t split = cmd.n;
        if (size > 0x10000) { need(left(p, end) >= 2); split = le(p, 2); p += 2; need(split <= cmd.n); }
        need(left(p, end) >= 2);
        size_t count = le(p, 2), at = 0;
        p += 2;
        std::vector<uint16_t> shortBy;
        if (count == 0xFFFF) {
            View hi = stream(p, end, size >> 1), lo = stream(p, end, size >> 1);
            need(hi.n == lo.n);
            shortBy.resize(lo.n);
            for (size_t i = 0; i < lo.n; i++) shortBy[i] = (uint16_t)(lo.d[i] | hi.d[i] << 8);
        } else {
            need(left(p, end) >= count * 2);
            shortBy.resize(count);
            for (size_t i = 0; i < count; i++) shortBy[i] = (uint16_t)le(p + 2 * i, 2);
            p += count * 2;
        }
        need(left(p, end) >= 3);
        uint32_t v = le(p, 3);
        p += 3;
        std::vector<uint32_t> longBy[2];
        if (v) {
            size_t n[2] = {v >> 12, v & 0xFFF};
            for (size_t& x : n) if (x == 4095) { need(left(p, end) >= 2); x = le(p, 2); p += 2; }
            for (int i = 0; i < 2; i++) {
                size_t from = before + (i ? 0x10000 : 0);
                for (size_t j = 0; j < n[i]; j++) {
                    need(left(p, end) >= 3);
                    uint32_t x = le(p, 3);
                    p += 3;
                    if (from >= 0xC00000 - 1 && x >= 0xC00000) { need(p < end); x += (uint32_t)*p++ << 22; }
                    need(x <= from);
                    longBy[i].push_back(x);
                }
            }
        }
        auto length = [&] {  // the rest of the block: long lengths
            need(p < end);
            size_t n = *p++;
            if (n > 251) { need(left(p, end) >= 2); n += (size_t)le(p, 2) * 4; p += 2; }
            return n;
        };
        int64_t last = -8;
        for (int part = 0; part < 2 && size; part++) {
            size_t now = std::min<size_t>(size, 0x10000), f = 0;
            Out o{base, to, to + now};
            if (!before && !part) o.to += 8;
            size_t i = part ? split : 0, stop = part ? cmd.n : split;
            auto distant = [&](size_t n) {  // these count from the start of the part
                need(f < longBy[part].size());
                last = (to - (int64_t)longBy[part][f++]) - o.to;
                o.match(last, n);
            };
            for (; i < stop; i++) {
                uint32_t c = cmd.d[i];
                if (c >= 24) {
                    o.literals(lit, c & 7, last, mode == 0);
                    if (!(c & 0x80)) { need(at < shortBy.size()); last = -(int64_t)shortBy[at++]; }
                    if (c >> 3 & 15) o.match(last, c >> 3 & 15);
                } else if (c > 2) distant(c + 5);
                else if (c == 0) o.literals(lit, length() + 64, last, mode == 0);
                else if (c == 1) { size_t n = length() + 91; need(at < shortBy.size()); last = -(int64_t)shortBy[at++]; o.match(last, n); }
                else distant(length() + 29);
            }
            o.literals(lit, (size_t)(o.stop - o.to), last, mode == 0);
            to += now;
            size -= now;
        }
        need(p == end);
    }

    // Type 2, for very small data: whole bytes, in the way of LZ4. Worked out from Fortnite's packages (see DOCUMENTACION.md).
    static void bytes(const u8* p, const u8* end, u8* base, u8* to, size_t size) {
        u8* const stop = to + size;
        auto byte = [&] { need(p < end); return (size_t)*p++; };
        auto more = [&] { size_t n = byte(); return n < 192 ? n : (n - 192) << 8 | byte(); };
        auto two = [&] { size_t n = byte(); return n | byte() << 8; };
        for (;;) {
            const size_t head = byte();
            size_t n = head & 15, away;
            if (n == 15) n += more();
            n = std::min(n, (size_t)(stop - to));  // the last ones may say more than there is
            need(left(p, end) >= n);
            memcpy(to, p, n);
            to += n; p += n;
            if (to == stop) break;
            if (head >> 4 < 15) { n = (head >> 4) + 4; away = two(); }
            else {
                const size_t b = byte();
                if (b >= 128) { away = b & 7; n = (b >> 3) - 12; if (b >> 3 == 31) n += more(); }
                else { away = two(); n = 19 + b; if (b == 127) n += more(); }
            }
            need(away && away <= (size_t)(to - base) && n <= (size_t)(stop - to));
            for (; n--; to++) *to = to[-(ptrdiff_t)away];
        }
        need(p == end);
    }

public:
    // Decompresses exactly `plain` bytes into `out`. `before`: how many bytes in front of `out` can be copied from (a dictionary).
    void run(const u8* p, size_t size, u8* out, size_t plain, size_t before = 0) {
        const u8* end = p + size;
        u8* base = out - before;
        int type = 0;
        bool raw = false, sums = false;
        for (size_t at = 0; at < plain;) {
            need(left(p, end) >= 2);
            need((p[0] & 0x3F) == 0x0C);
            if (p[0] & 0x80 || (!at && !before)) base = out + at;
            raw = p[0] & 0x40;
            type = p[1] & 0x7F;
            sums = p[1] & 0x80;
            p += 2;
            need(type == 6 || type == 10 || type == 2);
            size_t block = std::min<size_t>(plain - at, 0x40000);
            if (raw) { need(left(p, end) >= block); memcpy(out + at, p, block); p += block; at += block; continue; }
            if (type == 2) {
                need(!sums && block <= 0x4000 && left(p, end) >= 2);
                const size_t n = (be(p, 2) & 0x3FFF) + 1;
                p += 2;
                need(left(p, end) >= n);
                bytes(p, p + n, base, out + at, block);
                p += n; at += block;
                continue;
            }
            need(left(p, end) >= 3);
            uint32_t v = be(p, 3);
            p += 3;
            if ((v & 0x3FFFF) == 0x3FFFF) { need(v >> 18 == 1 && p < end); memset(out + at, *p++, block); at += block; continue; }
            size_t n = (v & 0x3FFFF) + 1;
            if (sums) { need(left(p, end) >= 3); p += 3; }
            need(left(p, end) >= n);
            const u8 *q = p, *stop = p + n;
            p = stop;
            if (n == block) { memcpy(out + at, q, block); at += block; continue; }
            for (size_t done = 0; done < block;) {
                size_t part = std::min<size_t>(block - done, 0x20000);
                u8* to = out + at + done;
                pool.clear();
                depth = 0;
                need(left(q, stop) >= 4);
                uint32_t h = be(q, 3);
                if (!(h & 0x800000)) { View s = stream(q, stop, part); need(s.n == part); memcpy(to, s.d, part); }
                else {
                    q += 3;
                    size_t used = h & 0x7FFFF;
                    int mode = h >> 19 & 15;
                    need(used <= left(q, stop));
                    if (used < part) { if (type == 6) kraken(mode, q, q + used, base, to, part); else mermaid(mode, q, q + used, base, to, part); }
                    else { need(used == part && !mode); memcpy(to, q, part); }
                    q += used;
                }
                done += part;
            }
            need(q == stop);
            at += block;
        }
    }
};

inline bool unpack(const u8* p, size_t size, u8* out, size_t plain, size_t before = 0) {
    try { Decoder().run(p, size, out, plain, before); return true; } catch (std::exception&) { return false; }
}
}  // namespace oodle
