// Reads Zstandard frames (RFC 8878), without dictionaries. Written from the format's public description.
#pragma once
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace zstd {
[[noreturn]] inline void bad() { throw std::runtime_error("damaged Zstandard data"); }
inline uint64_t load(const uint8_t* p, size_t left) { uint64_t v = 0; memcpy(&v, p, left < 8 ? left : 8); return v; }
inline int top(uint32_t v) { return 31 - __builtin_clz(v); }

// Bits from the end to the beginning. Past the beginning there are zeros, and `at` goes negative.
struct Back {
    const uint8_t* d = nullptr;
    int64_t at = 0;
    size_t n = 0;
    void open(const uint8_t* p, size_t size) {
        if (!size || !p[size - 1]) bad();
        d = p; n = size; at = (int64_t)(size - 1) * 8 + top(p[size - 1]);
    }
    uint64_t peek(int bits) const {  // up to 56
        if (!bits) return 0;
        int64_t from = at - bits;
        if (from >= 0) { size_t b = (size_t)(from >> 3); return load(d + b, n - b) >> (from & 7) & ((1ull << bits) - 1); }
        if (at <= 0) return 0;
        return (load(d, n) & ((1ull << at) - 1)) << (bits - at);
    }
    uint64_t take(int bits) { uint64_t v = peek(bits); at -= bits; return v; }
};

struct Fse {
    struct Cell { uint8_t symbol, bits; uint16_t base; };
    std::vector<Cell> t;
    int log = 0;
    void build(const int16_t* freq, int symbols, int accuracy) {
        log = accuracy;
        const uint32_t size = 1u << log, step = (size >> 1) + (size >> 3) + 3;
        t.assign(size, Cell());
        uint16_t next[256];
        uint32_t high = size, pos = 0;
        for (int s = 0; s < symbols; s++) if (freq[s] == -1) { t[--high].symbol = (uint8_t)s; next[s] = 1; }
        for (int s = 0; s < symbols; s++) {
            if (freq[s] <= 0) continue;
            next[s] = (uint16_t)freq[s];
            for (int i = 0; i < freq[s]; i++) {
                t[pos].symbol = (uint8_t)s;
                do pos = (pos + step) & (size - 1); while (pos >= high);
            }
        }
        if (pos) bad();
        for (uint32_t i = 0; i < size; i++) {
            uint32_t x = next[t[i].symbol]++;
            t[i].bits = (uint8_t)(log - top(x));
            t[i].base = (uint16_t)((x << t[i].bits) - size);
        }
    }
    void one(uint8_t symbol) { log = 0; t.assign(1, Cell{symbol, 0, 0}); }
    // A table's description. Returns the bytes it takes.
    size_t read(const uint8_t* p, size_t n, int most, int symbols) {
        if (!n) bad();
        size_t bit = 4;
        auto bits = [&](int k) { size_t b = bit >> 3; return (uint32_t)(b < n ? load(p + b, n - b) >> (bit & 7) : 0) & ((1u << k) - 1); };
        int accuracy = (p[0] & 15) + 5, count = 0;
        if (accuracy > most) bad();
        int16_t freq[256] = {};
        int left = 1 << accuracy;
        while (left > 0) {
            if (count >= symbols) bad();
            int k = top((uint32_t)left + 1) + 1;
            uint32_t v = bits(k), low = (1u << (k - 1)) - 1, threshold = (1u << k) - 1 - (uint32_t)(left + 1);
            if ((v & low) < threshold) { bit += k - 1; v &= low; }
            else { bit += k; if (v > low) v -= threshold; }
            int f = (int)v - 1;
            left -= f < 0 ? -f : f;
            freq[count++] = (int16_t)f;
            if (!f) for (;;) {
                uint32_t r = bits(2);
                bit += 2;
                count += (int)r;
                if (count > symbols) bad();
                if (r != 3) break;
            }
        }
        if (left || (bit + 7) / 8 > n) bad();
        build(freq, count, accuracy);
        return (bit + 7) / 8;
    }
};

struct Huffman {
    struct Cell { uint8_t symbol, bits; };
    std::vector<Cell> t;
    int log = 0;
    size_t read(const uint8_t* p, size_t n) {
        if (!n) bad();
        uint8_t w[256] = {};
        int count = 0;
        size_t used;
        if (p[0] >= 128) {
            count = p[0] - 127;
            used = 1 + (size_t)(count + 1) / 2;
            if (used > n) bad();
            for (int i = 0; i < count; i++) w[i] = i & 1 ? p[1 + i / 2] & 15 : p[1 + i / 2] >> 4;
        } else {
            used = 1 + (size_t)p[0];
            if (used > n) bad();
            Fse f;
            size_t h = f.read(p + 1, p[0], 6, 256);
            Back b;
            b.open(p + 1 + h, p[0] - h);
            uint32_t s[2];
            for (auto& x : s) x = (uint32_t)b.take(f.log);
            for (int k = 0;; k ^= 1) {
                const Fse::Cell& c = f.t[s[k]];
                if (count >= 254) bad();
                w[count++] = c.symbol;
                if (b.at < c.bits) { w[count++] = f.t[s[k ^ 1]].symbol; break; }
                s[k] = c.base + (uint32_t)b.take(c.bits);
            }
        }
        uint32_t sum = 0;
        for (int i = 0; i < count; i++) { if (w[i] > 12) bad(); if (w[i]) sum += 1u << (w[i] - 1); }
        if (!sum) bad();
        log = top(sum) + 1;
        uint32_t rest = (1u << log) - sum;
        if (log > 12 || (rest & (rest - 1))) bad();
        w[count++] = (uint8_t)(top(rest) + 1);
        t.assign((size_t)1 << log, Cell());
        size_t at = 0;
        for (int k = 1; k <= log; k++)
            for (int i = 0; i < count; i++)
                if (w[i] == k) for (uint32_t e = 1u << (k - 1); e; e--) t.at(at++) = Cell{(uint8_t)i, (uint8_t)(log + 1 - k)};
        return used;
    }
    void decode(const uint8_t* p, size_t n, uint8_t* out, size_t size) const {
        Back b;
        b.open(p, n);
        for (size_t i = 0; i < size; i++) { const Cell& c = t[b.peek(log)]; out[i] = c.symbol; b.at -= c.bits; }
        if (b.at) bad();
    }
};

struct Reader {
    Huffman huffman;
    Fse ll, of, ml;
    uint32_t last[3];
    std::vector<uint8_t> literals;

    void block(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t start) {
        // Literals
        if (!n) bad();
        const uint8_t* const end = p + n;
        auto have = [&](size_t k) { if ((size_t)(end - p) < k) bad(); };
        const int kind = p[0] & 3, form = p[0] >> 2 & 3;
        if (kind < 2) {
            size_t size, h;
            if (!(form & 1)) { size = p[0] >> 3; h = 1; }
            else if (form == 1) { have(2); size = p[0] >> 4 | p[1] << 4; h = 2; }
            else { have(3); size = p[0] >> 4 | p[1] << 4 | p[2] << 12; h = 3; }
            p += h;
            have(kind ? 1 : size);
            if (kind) { literals.assign(size, p[0]); p++; } else { literals.assign(p, p + size); p += size; }
        } else {
            const int bits = form < 2 ? 10 : form == 2 ? 14 : 18;
            const size_t h = form < 2 ? 3 : form == 2 ? 4 : 5;
            have(h);
            uint64_t v = load(p, h) >> 4;
            size_t size = v & ((1u << bits) - 1), packed = v >> bits & ((1u << bits) - 1);
            p += h;
            have(packed);
            const uint8_t *q = p, *stop = p + packed;
            p = stop;
            if (kind == 2) q += huffman.read(q, stop - q);
            else if (huffman.t.empty()) bad();
            literals.resize(size);
            if (!form) huffman.decode(q, stop - q, literals.data(), size);
            else {
                if (stop - q < 6) bad();
                size_t s[4] = {(size_t)(q[0] | q[1] << 8), (size_t)(q[2] | q[3] << 8), (size_t)(q[4] | q[5] << 8), 0}, each = (size + 3) / 4;
                q += 6;
                if (s[0] + s[1] + s[2] > (size_t)(stop - q) || each * 3 > size) bad();
                s[3] = stop - q - s[0] - s[1] - s[2];
                for (int i = 0; i < 4; i++) { huffman.decode(q, s[i], literals.data() + each * i, i < 3 ? each : size - each * 3); q += s[i]; }
            }
        }
        // Sequences
        have(1);
        size_t count = *p++;
        if (count >= 128) {
            if (count < 255) { have(1); count = (count - 128) << 8 | *p++; }
            else { have(2); count = p[0] + (p[1] << 8) + 0x7F00; p += 2; }
        }
        if (!count) { out.insert(out.end(), literals.begin(), literals.end()); return; }
        have(1);
        const int modes = *p++;
        static const int16_t LL[] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
        static const int16_t ML[] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
        static const int16_t OF[] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
        auto table = [&](Fse& f, int mode, const int16_t* usual, int symbols, int log, int most) {
            if (mode == 0) f.build(usual, symbols, log);
            else if (mode == 1) { have(1); f.one(*p++); }
            else if (mode == 2) p += f.read(p, end - p, most, 256);
            else if (f.t.empty()) bad();
        };
        table(ll, modes >> 6, LL, 36, 6, 9);
        table(of, modes >> 4 & 3, OF, 29, 5, 8);
        table(ml, modes >> 2 & 3, ML, 53, 6, 9);
        static const uint32_t llBase[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
        static const uint8_t llBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        static const uint32_t mlBase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
        static const uint8_t mlBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        Back b;
        b.open(p, end - p);
        uint32_t sl = (uint32_t)b.take(ll.log), so = (uint32_t)b.take(of.log), sm = (uint32_t)b.take(ml.log);
        size_t used = 0;
        for (size_t i = 0; i < count; i++) {
            const Fse::Cell &cl = ll.t[sl], &co = of.t[so], &cm = ml.t[sm];
            if (cl.symbol > 35 || cm.symbol > 52 || co.symbol > 31) bad();
            uint64_t value = (1ull << co.symbol) + b.take(co.symbol);
            size_t match = mlBase[cm.symbol] + (size_t)b.take(mlBits[cm.symbol]), lit = llBase[cl.symbol] + (size_t)b.take(llBits[cl.symbol]);
            uint64_t offset;
            if (value > 3) { offset = value - 3; last[2] = last[1]; last[1] = last[0]; last[0] = (uint32_t)offset; }
            else {
                int k = (int)value - 1 + !lit;
                offset = k == 3 ? (uint64_t)last[0] - 1 : last[k];
                if (k > 1) last[2] = last[1];
                if (k > 0) last[1] = last[0];
                last[0] = (uint32_t)offset;
            }
            if (i + 1 < count) {
                sl = cl.base + (uint32_t)b.take(cl.bits);
                sm = cm.base + (uint32_t)b.take(cm.bits);
                so = co.base + (uint32_t)b.take(co.bits);
            }
            if (lit > literals.size() - used) bad();
            out.insert(out.end(), literals.begin() + used, literals.begin() + used + lit);
            used += lit;
            if (!offset || offset > out.size() - start) bad();
            size_t at = out.size();
            out.resize(at + match);
            uint8_t* to = out.data() + at;
            const uint8_t* from = to - offset;
            if (offset >= match) memcpy(to, from, match); else for (size_t k = 0; k < match; k++) to[k] = from[k];
        }
        if (b.at) bad();
        out.insert(out.end(), literals.begin() + used, literals.end());
    }
};

// Adds the frame at `p` to `out`. Returns the bytes the frame takes. `enough`: to stop (and return 0) once it has given
// that many bytes.
inline size_t frame(const uint8_t* p, size_t n, std::vector<uint8_t>& out, size_t enough = 0) {
    if (n < 6 || memcmp(p, "\x28\xB5\x2F\xFD", 4)) bad();
    const uint8_t d = p[4];
    static const int dict[] = {0, 1, 2, 4}, size[] = {0, 2, 4, 8};
    const bool single = d & 32;
    const int sizeBytes = !(d >> 6) && single ? 1 : size[d >> 6];
    size_t at = 5 + !single + dict[d & 3];
    if ((d & 8) || at + sizeBytes > n) bad();
    uint64_t total = sizeBytes ? load(p + at, sizeBytes) + (sizeBytes == 2 ? 256 : 0) : 0;
    at += sizeBytes;
    const size_t start = out.size();
    if (total > 1ull << 32) bad();
    if (!enough) out.reserve(start + (size_t)total);
    Reader r;
    r.last[0] = 1; r.last[1] = 4; r.last[2] = 8;
    for (bool end = false; !end;) {
        if (at + 3 > n) bad();
        uint32_t h = p[at] | p[at + 1] << 8 | p[at + 2] << 16, kind = h >> 1 & 3, len = h >> 3;
        end = h & 1;
        at += 3;
        if (kind == 3 || (kind == 1 ? 1 : len) > n - at) bad();
        if (kind == 0) { out.insert(out.end(), p + at, p + at + len); at += len; }
        else if (kind == 1) { out.insert(out.end(), len, p[at]); at++; }
        else { r.block(p + at, len, out, start); at += len; }
        if (enough && out.size() - start >= enough) return 0;
    }
    if (sizeBytes && out.size() - start != total) bad();
    if (d & 4) at += 4;  // checksum
    if (at > n) bad();
    return at;
}
}  // namespace zstd
