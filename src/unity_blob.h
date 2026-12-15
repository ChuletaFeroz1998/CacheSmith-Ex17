// Unity 2019.3+ keeps a shader's compiled programs as LZ4 blocks inside the Shader object:
//   u32 n, n platform ids | offsets | compressed lengths | decompressed lengths | u32 size, bytes
// where each table is: u32 n, then n lists of (u32 count, count values).
// Star Rail uses its own variant, read by unpackStarRail below.
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace blob {

// LZ4 block decoder. True only if it consumes all input and fills the output exactly.
// Matches may reach back into `dict`, which acts as data placed just before the output.
inline bool lz4(const uint8_t* s, size_t sn, uint8_t* d, size_t dn, const uint8_t* dict = nullptr, size_t dictn = 0) {
    size_t i = 0, o = 0;
    auto extend = [&](size_t& len) {
        uint8_t b;
        do {
            if (i >= sn) return false;
            b = s[i++];
            len += b;
        } while (b == 255);
        return true;
    };
    while (i < sn) {
        uint8_t token = s[i++];
        size_t lit = token >> 4;
        if (lit == 15 && !extend(lit)) return false;
        if (lit > sn - i || lit > dn - o) return false;
        memcpy(d + o, s + i, lit);
        i += lit;
        o += lit;
        if (i == sn) break;  // the last sequence has no match
        if (sn - i < 2) return false;
        size_t back = s[i] | (s[i + 1] << 8);
        i += 2;
        size_t len = token & 15;
        if (len == 15 && !extend(len)) return false;
        len += 4;
        if (!back || back > o + dictn || len > dn - o) return false;
        for (size_t k = 0; k < len; k++, o++) d[o] = back <= o ? d[o - back] : dict[dictn + o - back];  // may overlap itself
    }
    return o == dn;
}

// Finds the tables in one exported Shader object (or a plain assets file holding several) and hands every decompressed block to `out`.
// Returns how many blocks came out; 0 means the object is not laid out this way.
template <class F> inline unsigned unpack(const uint8_t* d, size_t size, F out) {
    auto u32 = [&](size_t at) {
        uint32_t v;
        memcpy(&v, d + at, 4);
        return v;
    };
    std::vector<uint8_t> plain;
    unsigned total = 0;
    for (size_t p = 0; p + 8 <= size; p += 4) {
        uint32_t n = u32(p);
        if (n < 1 || n > 8 || p + 4 + 4 * (size_t)n > size) continue;
        bool ok = true;
        for (uint32_t i = 0; i < n && ok; i++) ok = u32(p + 4 + 4 * i) < 32;  // platform ids
        size_t q = p + 4 + 4 * n;
        std::vector<uint32_t> table[3];
        std::vector<uint32_t> shape[3];
        for (int t = 0; t < 3 && ok; t++) {
            if (q + 4 > size || u32(q) != n) { ok = false; break; }
            q += 4;
            for (uint32_t i = 0; i < n && ok; i++) {
                if (q + 4 > size) { ok = false; break; }
                uint32_t m = u32(q);
                q += 4;
                if (m > 4096 || q + 4 * (size_t)m > size) { ok = false; break; }
                shape[t].push_back(m);
                for (uint32_t k = 0; k < m; k++, q += 4) table[t].push_back(u32(q));
            }
        }
        if (!ok || table[0].empty() || shape[0] != shape[1] || shape[0] != shape[2] || q + 4 > size) continue;
        uint32_t length = u32(q);
        q += 4;
        if (length > size - q) continue;
        for (size_t i = 0; i < table[0].size() && ok; i++)
            ok = table[1][i] && table[2][i] && table[2][i] < (64u << 20) &&
                 (uint64_t)table[0][i] + table[1][i] <= length;
        if (!ok) continue;
        unsigned blocks = 0;
        for (size_t i = 0; i < table[0].size(); i++) {
            plain.resize(table[2][i]);
            if (!lz4(d + q + table[0][i], table[1][i], plain.data(), plain.size())) continue;
            out(plain.data(), plain.size());
            blocks++;
        }
        if (blocks) {
            total += blocks;
            p = ((q + length + 3) & ~(size_t)3) - 4;  // carry on after this object's blob
        }
    }
    return total;
}

// Star Rail stores, for each platform (same count of ids just before):
//   program offsets[], program lengths[], bytes program info, bytes dictionary,
//   code offsets[], compressed lengths[], decompressed lengths[], u64 compressed-bits[], bytes code
// Each code entry is an LZ4 block (using the dictionary) when its bit is set, plain bytes otherwise.
// The biggest shaders keep their code tables empty and store each program in an object of its own
// (see unpackLoose); their dictionary is added to `dicts` because those objects need it.
// Returns how many entries and dictionaries were found; 0 means the object is not laid out this way.
template <class F>
inline unsigned unpackStarRail(const uint8_t* d, size_t size, F out, std::vector<std::vector<uint8_t>>* dicts = nullptr) {
    struct Span { size_t at, count; };
    struct Info { Span dict, offset, packed, plain, bits, code; };
    auto u32 = [&](size_t at) {
        uint32_t v;
        memcpy(&v, d + at, 4);
        return v;
    };
    std::vector<uint8_t> plain;
    unsigned total = 0;
    for (size_t p = 0; p + 8 <= size; p += 4) {
        uint32_t n = u32(p);
        if (n < 1 || n > 8 || p + 8 + 4 * (size_t)n > size) continue;
        bool ok = true;
        for (uint32_t i = 0; i < n && ok; i++) ok = u32(p + 4 + 4 * i) < 32;  // platform ids
        size_t q = p + 4 + 4 * n;
        if (!ok || u32(q) != n) continue;
        q += 4;
        auto array = [&](Span& s, size_t width) {
            if (q + 4 > size) return false;
            s.count = u32(q);
            q += 4;
            if (s.count > (size - q) / width) return false;
            s.at = q;
            q = (q + s.count * width + 3) & ~(size_t)3;
            return q <= size;
        };
        std::vector<Info> infos(n);
        size_t entries = 0, apart = 0;
        for (Info& f : infos) {
            Span programOffsets, programLengths, programInfo;
            ok = array(programOffsets, 4) && array(programLengths, 4) && array(programInfo, 1) && array(f.dict, 1) &&
                 array(f.offset, 4) && array(f.packed, 4) && array(f.plain, 4) && array(f.bits, 8) && array(f.code, 1) &&
                 programOffsets.count == programLengths.count && f.offset.count == f.packed.count &&
                 f.offset.count == f.plain.count && f.bits.count * 64 >= f.offset.count;
            for (size_t i = 0; ok && i < f.offset.count; i++)
                ok = (uint64_t)u32(f.offset.at + 4 * i) + u32(f.packed.at + 4 * i) <= f.code.count &&
                     u32(f.plain.at + 4 * i) < (64u << 20);
            if (!ok) break;
            entries += f.offset.count;
            if (!f.offset.count && f.dict.count && programOffsets.count) apart++;
        }
        if (!ok || (!entries && !apart)) continue;
        unsigned blocks = 0;
        for (const Info& f : infos) {
            if (!f.offset.count && f.dict.count && dicts) {
                dicts->emplace_back(d + f.dict.at, d + f.dict.at + f.dict.count);
                blocks++;
            }
            for (size_t i = 0; i < f.offset.count; i++) {
                const uint8_t* src = d + f.code.at + u32(f.offset.at + 4 * i);
                uint32_t packed = u32(f.packed.at + 4 * i), full = u32(f.plain.at + 4 * i);
                if (!((d[f.bits.at + i / 8] >> (i % 8)) & 1)) {
                    out(src, packed);
                    blocks++;
                    continue;
                }
                plain.resize(full);
                if (!full || !lz4(src, packed, plain.data(), full, d + f.dict.at, f.dict.count)) continue;
                out(plain.data(), plain.size());
                blocks++;
            }
        }
        if (blocks) {
            total += blocks;
            p = q - 4;  // carry on after this object
        }
    }
    return total;
}

// LZ4 block whose decompressed size is not stored anywhere.
inline bool lz4Open(const uint8_t* s, size_t sn, const uint8_t* dict, size_t dictn, std::vector<uint8_t>& d) {
    const size_t limit = 16u << 20;
    d.clear();
    size_t i = 0;
    auto extend = [&](size_t& len) {
        uint8_t b;
        do {
            if (i >= sn) return false;
            b = s[i++];
            len += b;
        } while (b == 255);
        return true;
    };
    while (i < sn) {
        uint8_t token = s[i++];
        size_t lit = token >> 4;
        if (lit == 15 && !extend(lit)) return false;
        if (lit > sn - i || d.size() + lit > limit) return false;
        d.insert(d.end(), s + i, s + i + lit);
        i += lit;
        if (i == sn) return true;
        if (sn - i < 2) return false;
        size_t back = s[i] | (s[i + 1] << 8);
        i += 2;
        size_t len = token & 15;
        if (len == 15 && !extend(len)) return false;
        len += 4;
        if (!back || back > d.size() + dictn || d.size() + len > limit) return false;
        for (size_t k = 0; k < len; k++) d.push_back(back <= d.size() ? d[d.size() - back] : dict[dictn + d.size() - back]);
    }
    return true;
}

// One program stored as its own object: u32 size, LZ4 block, a few trailing bytes. Which shader's
// dictionary it needs is not written in it, so each is tried until `good` accepts the result.
template <class F> inline bool unpackLoose(const uint8_t* d, size_t size, std::vector<std::vector<uint8_t>>& dicts, F good) {
    if (size < 8) return false;
    uint32_t n;
    memcpy(&n, d, 4);
    if (!n || n > size - 4 || size - 4 - n > 32) return false;
    std::vector<uint8_t> plain;
    for (size_t i = 0; i < dicts.size(); i++) {
        if (!lz4Open(d + 4, n, dicts[i].data(), dicts[i].size(), plain) || !good(plain.data(), plain.size())) continue;
        std::swap(dicts[0], dicts[i]);  // neighbours usually belong to the same shader
        return true;
    }
    return false;
}

}  // namespace blob
