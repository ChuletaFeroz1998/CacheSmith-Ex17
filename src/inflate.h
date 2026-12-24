// Zlib data (RFC 1950 and 1951). Written from the format's public description.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace zlib {
struct Bits {
    const uint8_t* d; size_t n, at = 0; uint64_t held = 0; int have = 0; bool over = false;
    void fill() { while (have <= 48) { if (at < n) held |= (uint64_t)d[at] << have; else if (at > n + 8) { over = true; return; } at++; have += 8; } }
    uint32_t take(int k) { fill(); uint32_t v = (uint32_t)(held & ((1ull << k) - 1)); held >>= k; have -= k; return v; }
};
struct Codes {
    static const int FAST = 10;
    uint16_t fast[1 << FAST];  // length << 12 | symbol, 0 = longer
    uint16_t count[16], symbol[288];
    bool build(const uint8_t* len, int n) {
        memset(count, 0, sizeof count);
        memset(fast, 0, sizeof fast);
        for (int i = 0; i < n; i++) count[len[i]]++;
        count[0] = 0;
        int left = 1;
        uint16_t first[17] = {}, code[17] = {};
        for (int k = 1; k < 16; k++) { left = left * 2 - count[k]; if (left < 0) return false; first[k + 1] = (uint16_t)(first[k] + count[k]); code[k + 1] = (uint16_t)((code[k] + count[k]) << 1); }
        for (int i = 0; i < n; i++) {
            int k = len[i];
            if (!k) continue;
            symbol[first[k]++] = (uint16_t)i;
            uint32_t c = code[k]++, r = 0;
            if (k > FAST) continue;
            for (int b = 0; b < k; b++) r |= (c >> b & 1) << (k - 1 - b);
            for (; r < 1u << FAST; r += 1u << k) fast[r] = (uint16_t)(k << 12 | i);
        }
        return true;
    }
    int read(Bits& b) const {
        b.fill();
        uint16_t f = fast[b.held & ((1 << FAST) - 1)];
        if (f) { int k = f >> 12; b.held >>= k; b.have -= k; return f & 0xfff; }
        int code = 0, first = 0, index = 0;
        for (int k = 1; k < 16; k++) {
            code |= (int)(b.held >> (k - 1) & 1);
            if (code - count[k] < first) { b.held >>= k; b.have -= k; return symbol[index + code - first]; }
            index += count[k];
            first = (first + count[k]) << 1;
            code <<= 1;
        }
        return -1;
    }
};
// Raw deflate (RFC 1951, as RE Engine keeps its files). True if it gives exactly `size` bytes; with `part`, true once
// `size` bytes are out (to look at how a file starts without unpacking all of it).
// `more`: called when `out` is full, to give more room (it changes `out` and `size`); false if there is no more. `at`: how many
// bytes came out, also when it fails. `end`: where the data ended.
template <class M> inline bool core(const uint8_t* in, size_t n, uint8_t*& out, size_t& size, bool part, size_t& at, size_t& end, M more) {
    at = end = 0;
    if (n < 2) return false;
    static const uint16_t LB[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t LX[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t DB[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t DX[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    Bits b{in, n};
    Codes lit, dist;
    for (bool last = false; !last;) {
        last = b.take(1);
        int kind = (int)b.take(2);
        if (kind == 3) return false;
        if (!kind) {
            b.take(b.have & 7);
            uint32_t k = b.take(16), no = b.take(16);
            if ((k ^ no) != 0xffff) return false;
            while (k > size - at && more()) {}
            if (k > size - at) { if (!part) return false; k = (uint32_t)(size - at); while (k--) out[at++] = (uint8_t)b.take(8); return !b.over; }
            while (k--) out[at++] = (uint8_t)b.take(8);
            if (b.over) return false;
            continue;
        }
        uint8_t len[320] = {};
        if (kind == 1) {
            for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            for (int i = 288; i < 318; i++) len[i] = 5;
            if (!lit.build(len, 288) || !dist.build(len + 288, 30)) return false;
        } else {
            static const uint8_t order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            int nl = (int)b.take(5) + 257, nd = (int)b.take(5) + 1, nc = (int)b.take(4) + 4;
            if (nl > 286 || nd > 30) return false;
            uint8_t lengths[19] = {};
            for (int i = 0; i < nc; i++) lengths[order[i]] = (uint8_t)b.take(3);
            if (!lit.build(lengths, 19)) return false;
            for (int i = 0; i < nl + nd;) {
                int s = lit.read(b), again = 1, v = s;
                if (s < 0) return false;
                if (s == 16) { if (!i) return false; v = len[i - 1]; again = 3 + (int)b.take(2); }
                else if (s == 17) { v = 0; again = 3 + (int)b.take(3); }
                else if (s == 18) { v = 0; again = 11 + (int)b.take(7); }
                if (i + again > nl + nd) return false;
                while (again--) len[i++] = (uint8_t)v;
            }
            uint8_t away[30];
            memcpy(away, len + nl, nd);
            if (!lit.build(len, nl) || !dist.build(away, nd)) return false;
        }
        for (;;) {
            int s = lit.read(b);
            if (s < 0 || b.over) return false;
            if (s < 256) { if (at >= size && !more()) return part; out[at++] = (uint8_t)s; continue; }
            if (s == 256) break;
            if ((s -= 257) > 28) return false;
            size_t many = LB[s] + b.take(LX[s]);
            int k = dist.read(b);
            if (k < 0 || k > 29) return false;
            size_t back = DB[k] + b.take(DX[k]);
            if (back > at) return false;
            while (many > size - at && more()) {}
            if (many > size - at) { if (!part) return false; many = size - at; for (; many--; at++) out[at] = out[at - back]; return true; }
            for (; many--; at++) out[at] = out[at - back];
        }
    }
    end = b.at - (size_t)std::max(0, b.have / 8);
    return true;
}
inline bool raw(const uint8_t* in, size_t n, uint8_t* out, size_t size, bool part = false) {
    size_t at, end;
    return core(in, n, out, size, part, at, end, [] { return false; }) && at == size;
}
// Raw deflate of a size that is not known: what came out, up to `cap` bytes, is left in `out` even if the data goes wrong.
// True if it ended well; `end` is then where.
inline bool open(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t cap, size_t& end) {
    if (out.size() < 4096) out.resize(4096);
    uint8_t* p = out.data();
    size_t size = out.size(), at = 0;
    bool good = core(in, n, p, size, false, at, end, [&] {
        if (size >= cap) return false;
        out.resize(std::min(cap, size * 4));
        p = out.data();
        size = out.size();
        return true;
    });
    out.resize(at);
    return good;
}
// Zlib: a 2-byte header, then raw deflate. True if it gives exactly `size` bytes.
inline bool unpack(const uint8_t* in, size_t n, uint8_t* out, size_t size) {
    if (n < 6 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 32) return false;
    return raw(in + 2, n - 2, out, size);
}
}  // namespace zlib
