// The .xnb files of XNA games (Terraria): "XNB", platform, version, flags, u32 size of the file; with flag 0x80, u32 size of the
// content and then LZX data in frames: [u16 packed, big endian] for 32 KB, or [0xFF] [u16 size] [u16 packed].
// The window is of 64 KB and is kept from one frame to the next.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>
namespace xnb {
typedef std::vector<uint8_t> Bytes;
class Lzx {
    static const size_t MAIN = 256 + 8 * 32, LENGTHS = 249;
    struct Tree {  // canonical codes, the shortest first
        uint16_t count[17] = {}, symbol[MAIN] = {};
        void make(const uint8_t* l, size_t n) {
            memset(count, 0, sizeof count);
            for (size_t i = 0; i < n; i++) count[l[i]]++;
            count[0] = 0;
            uint16_t at[18] = {};
            for (int i = 1; i < 17; i++) at[i + 1] = (uint16_t)(at[i] + count[i]);
            for (size_t i = 0; i < n; i++) if (l[i]) symbol[at[l[i]]++] = (uint16_t)i;
        }
    };
    uint8_t mainL[MAIN] = {}, lengthL[LENGTHS] = {};
    Tree mainT, lengthT, aligned;
    size_t r0 = 1, r1 = 1, r2 = 1, left = 0;
    unsigned type = 0;
    bool started = false;
    const uint8_t *p = nullptr, *end = nullptr;
    uint32_t held = 0;
    int have = 0;
    unsigned bit() {
        if (!have) { if (p >= end + 8) throw std::runtime_error("LZX: cut"); held = p + 1 < end ? p[0] | p[1] << 8 : 0; p += 2; have = 16; }
        return held >> --have & 1;
    }
    uint32_t bits(int n) { uint32_t v = 0; while (n--) v = v << 1 | bit(); return v; }
    unsigned next(const Tree& t) {
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 17; l++) {
            code |= (int)bit();
            if (code - t.count[l] < first) return t.symbol[index + code - first];
            index += t.count[l];
            first = (first + t.count[l]) << 1;
            code <<= 1;
        }
        throw std::runtime_error("LZX: bad code");
    }
    void lengths(uint8_t* l, size_t a, size_t z) {
        uint8_t pre[20];
        for (auto& x : pre) x = (uint8_t)bits(4);
        Tree t;
        t.make(pre, 20);
        while (a < z) {
            unsigned s = next(t), n = 1, v = 0;
            if (s == 17) n = bits(4) + 4;
            else if (s == 18) n = bits(5) + 20;
            else if (s == 19) { n = bits(1) + 4; v = (l[a] + 17 - next(t)) % 17; }
            else v = (l[a] + 17 - s) % 17;
            for (; n && a < z; n--) l[a++] = (uint8_t)v;
        }
    }
public:
    void frame(const uint8_t* data, size_t packed, size_t size, Bytes& out) {
        p = data; end = data + packed; have = 0;
        if (!started) { if (bit()) bits(32); started = true; }
        const size_t stop = out.size() + size;
        while (out.size() < stop) {
            if (!left) {
                type = bits(3);
                left = bits(24);
                if (type != 1 && type != 2) throw std::runtime_error("LZX: kind of block");
                if (type == 2) { uint8_t l[8]; for (auto& x : l) x = (uint8_t)bits(3); aligned.make(l, 8); }
                lengths(mainL, 0, 256);
                lengths(mainL, 256, MAIN);
                mainT.make(mainL, MAIN);
                lengths(lengthL, 0, LENGTHS);
                lengthT.make(lengthL, LENGTHS);
                if (!left) throw std::runtime_error("LZX: empty block");
            }
            unsigned s = next(mainT);
            if (s < 256) { out.push_back((uint8_t)s); left--; continue; }
            s -= 256;
            size_t l = s & 7, o = s >> 3, d;
            if (l == 7) l += next(lengthT);
            l += 2;
            if (o > 2) {
                const int extra = o < 4 ? 0 : (int)(o - 2) / 2;
                size_t base = o < 4 ? o : (size_t)(2 + (o & 1)) << (o / 2 - 1);
                if (type == 2 && extra >= 3) { d = (size_t)bits(extra - 3) << 3; d += next(aligned); } else d = bits(extra);
                d += base - 2;
                r2 = r1; r1 = r0; r0 = d;
            } else if (!o) d = r0;
            else if (o == 1) { d = r1; r1 = r0; r0 = d; }
            else { d = r2; r2 = r0; r0 = d; }
            if (d > out.size() || !d || l > left || l > stop - out.size()) throw std::runtime_error("LZX: bad copy");
            for (size_t k = l; k; k--) out.push_back(out[out.size() - d]);
            left -= l;
        }
    }
};
// The content of a file, if it is of shaders; empty if it is of something else. Throws if it is not understood.
inline Bytes effect(const Bytes& b) {
    auto named = [](const Bytes& o) { static const char n[] = "EffectReader"; auto e = o.begin() + std::min<size_t>(o.size(), 4096); return std::search(o.begin(), e, n, n + sizeof n - 1) != e; };
    if (b.size() < 14 || memcmp(b.data(), "XNB", 3)) return {};
    if (!(b[5] & 0xC0)) return named(b) ? b : Bytes();
    if (b[5] & 0x40) return {};  // LZ4: of MonoGame, not of XNA
    uint32_t size;
    memcpy(&size, &b[10], 4);
    if (size > 256u << 20) throw std::runtime_error("XNB: size");
    Bytes out;
    Lzx z;
    for (size_t at = 14; out.size() < size;) {
        if (at + 5 > b.size()) throw std::runtime_error("XNB: cut");
        size_t whole = 0x8000, packed;
        if (b[at] == 0xFF) { whole = b[at + 1] << 8 | b[at + 2]; packed = b[at + 3] << 8 | b[at + 4]; at += 5; }
        else { packed = b[at] << 8 | b[at + 1]; at += 2; }
        if (!packed || !whole || packed > b.size() - at) throw std::runtime_error("XNB: frame");
        const bool first = out.empty();
        z.frame(&b[at], packed, whole, out);
        at += packed;
        if (first && !named(out)) return {};
    }
    return out;
}
}  // namespace xnb
