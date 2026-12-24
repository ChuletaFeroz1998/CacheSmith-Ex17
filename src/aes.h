// AES-256 (ECB, and the counter mode of Unreal 6) and SHA-1, what Unreal uses to lock .pak files and to check their index.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace aes {

struct Key {
    uint8_t round[15][16];  // for the equivalent inverse cipher, in the order they are used
    uint8_t ahead[15][16];  // to encrypt, for the counter mode
    bool set = false;

    static uint8_t mul(uint8_t a, uint8_t b) {
        uint8_t r = 0;
        for (; b; b >>= 1, a = (uint8_t)(a << 1 ^ (a >> 7) * 0x1b)) if (b & 1) r ^= a;
        return r;
    }
    struct Tables {
        uint8_t box[256], inv[256], m[4][256];
        Tables() {
            uint8_t p = 1, q = 1;
            do {  // p runs through every value, q is its inverse
                p = (uint8_t)(p ^ p << 1 ^ (p >> 7) * 0x1b);
                q ^= q << 1; q ^= q << 2; q ^= q << 4;
                if (q & 0x80) q ^= 0x09;
                auto rot = [&](int n) { return (uint8_t)(q << n | q >> (8 - n)); };
                box[p] = (uint8_t)(q ^ rot(1) ^ rot(2) ^ rot(3) ^ rot(4) ^ 0x63);
            } while (p != 1);
            box[0] = 0x63;
            for (int i = 0; i < 256; i++) inv[box[i]] = (uint8_t)i;
            static const uint8_t k[4] = {14, 11, 13, 9};
            for (int j = 0; j < 4; j++) for (int i = 0; i < 256; i++) m[j][i] = mul((uint8_t)i, k[j]);
        }
    };
    static const Tables& t() { static const Tables x; return x; }
    static void unmix(uint8_t* s) {
        const Tables& x = t();
        for (int c = 0; c < 16; c += 4) {
            uint8_t a = s[c], b = s[c + 1], d = s[c + 2], e = s[c + 3];
            s[c] = x.m[0][a] ^ x.m[1][b] ^ x.m[2][d] ^ x.m[3][e];
            s[c + 1] = x.m[3][a] ^ x.m[0][b] ^ x.m[1][d] ^ x.m[2][e];
            s[c + 2] = x.m[2][a] ^ x.m[3][b] ^ x.m[0][d] ^ x.m[1][e];
            s[c + 3] = x.m[1][a] ^ x.m[2][b] ^ x.m[3][d] ^ x.m[0][e];
        }
    }
    void load(const uint8_t* key) {
        uint8_t w[60][4];
        memcpy(w, key, 32);
        uint8_t rcon = 1;
        for (int i = 8; i < 60; i++) {
            uint8_t v[4];
            memcpy(v, w[i - 1], 4);
            if (i % 8 == 0) {
                uint8_t first = v[0];
                v[0] = t().box[v[1]] ^ rcon; v[1] = t().box[v[2]]; v[2] = t().box[v[3]]; v[3] = t().box[first];
                rcon = mul(rcon, 2);
            } else if (i % 8 == 4) for (uint8_t& b : v) b = t().box[b];
            for (int j = 0; j < 4; j++) w[i][j] = w[i - 8][j] ^ v[j];
        }
        memcpy(ahead, w, sizeof ahead);
        for (int r = 0; r < 15; r++) {
            memcpy(round[r], w[(14 - r) * 4], 16);
            if (r && r < 14) unmix(round[r]);
        }
        set = true;
    }
    void encrypt(uint8_t* d) const {  // one block
        const Tables& x = t();
        auto twice = [](uint8_t a) { return (uint8_t)(a << 1 ^ (a >> 7) * 0x1b); };
        for (int i = 0; i < 16; i++) d[i] ^= ahead[0][i];
        for (int r = 1; r < 15; r++) {
            uint8_t s[16];
            for (int i = 0; i < 16; i++) s[i] = x.box[d[(i + 4 * (i % 4)) % 16]];
            if (r < 14) for (int c = 0; c < 16; c += 4) {
                uint8_t a = s[c], b = s[c + 1], e = s[c + 2], f = s[c + 3], all = a ^ b ^ e ^ f;
                s[c] ^= all ^ twice(a ^ b); s[c + 1] ^= all ^ twice(b ^ e); s[c + 2] ^= all ^ twice(e ^ f); s[c + 3] ^= all ^ twice(f ^ a);
            }
            for (int i = 0; i < 16; i++) d[i] = s[i] ^ ahead[r][i];
        }
    }
    // Counter mode as Unreal 6 uses it: 12 bytes of its own for every piece, and the number of the block, big end first.
    // As CUE4Parse (Apache 2.0) documents it.
    // `from`: how far from the beginning of the piece the data is.
    void counter(uint8_t* d, size_t n, const uint8_t* own, uint64_t from = 0) const {
        size_t skip = (size_t)(from % 16);
        for (uint32_t k = (uint32_t)(from / 16); n; k++, skip = 0) {
            uint8_t b[16];
            memcpy(b, own, 12);
            for (int i = 0; i < 4; i++) b[12 + i] = (uint8_t)(k >> (24 - 8 * i));
            encrypt(b);
            size_t m = n < 16 - skip ? n : 16 - skip;
            for (size_t i = 0; i < m; i++) d[i] ^= b[skip + i];
            d += m; n -= m;
        }
    }
    void soft(uint8_t* d, size_t n) const {
        for (; n >= 16; n -= 16, d += 16) {
            for (int i = 0; i < 16; i++) d[i] ^= round[0][i];
            for (int r = 1; r < 15; r++) {
                uint8_t s[16];
                for (int i = 0; i < 16; i++) s[(i + 4 * (i % 4)) % 16] = t().inv[d[i]];
                if (r < 14) unmix(s);
                for (int i = 0; i < 16; i++) d[i] = s[i] ^ round[r][i];
            }
        }
    }
#if defined(__x86_64__)
    __attribute__((target("aes,sse2"))) void hard(uint8_t* d, size_t n) const {
        __m128i k[15];
        for (int i = 0; i < 15; i++) k[i] = _mm_loadu_si128((const __m128i*)round[i]);
        for (; n >= 128; n -= 128, d += 128) {  // eight at a time keeps the unit busy
            __m128i b[8];
            for (int j = 0; j < 8; j++) b[j] = _mm_xor_si128(_mm_loadu_si128((const __m128i*)d + j), k[0]);
            for (int r = 1; r < 14; r++) for (int j = 0; j < 8; j++) b[j] = _mm_aesdec_si128(b[j], k[r]);
            for (int j = 0; j < 8; j++) _mm_storeu_si128((__m128i*)d + j, _mm_aesdeclast_si128(b[j], k[14]));
        }
        for (; n >= 16; n -= 16, d += 16) {
            __m128i b = _mm_xor_si128(_mm_loadu_si128((const __m128i*)d), k[0]);
            for (int r = 1; r < 14; r++) b = _mm_aesdec_si128(b, k[r]);
            _mm_storeu_si128((__m128i*)d, _mm_aesdeclast_si128(b, k[14]));
        }
    }
#endif
    void decrypt(uint8_t* d, size_t n) const {  // whole blocks only
#if defined(__x86_64__)
        static const bool fast = [] { unsigned a, b, c = 0, e; return __get_cpuid(1, &a, &b, &c, &e) && (c >> 25 & 1); }();
        if (fast) { hard(d, n); return; }
#endif
        soft(d, n);
    }
};

// Takes "0x" + 64 hex digits (the 0x is optional) or the same 32 bytes in base64. Spaces around it are ignored.
inline bool parse(std::string s, uint8_t (&out)[32]) {
    while (!s.empty() && (unsigned char)s.back() <= ' ') s.pop_back();
    size_t skip = 0;
    while (skip < s.size() && (unsigned char)s[skip] <= ' ') skip++;
    s.erase(0, skip);
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.erase(0, 2);
    if (s.size() == 64) {
        for (int i = 0; i < 64; i++) {
            char c = s[i];
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v < 0) return false;
            out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
        }
        return true;
    }
    if (s.size() == 44 && s[43] == '=') {
        static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        uint32_t bits = 0;
        int have = 0, n = 0;
        for (int i = 0; i < 43; i++) {
            const char* p = strchr(abc, s[i]);
            if (!p) return false;
            bits = bits << 6 | (uint32_t)(p - abc);
            have += 6;
            if (have >= 8 && n < 32) { have -= 8; out[n++] = (uint8_t)(bits >> have); }
        }
        return n == 32;
    }
    return false;
}

// Every key in a text, whatever is around them: one per line, lists with names and identifiers, JSON...
inline std::vector<std::array<uint8_t, 32>> parseAll(const std::string& s) {
    std::vector<std::array<uint8_t, 32>> out;
    auto part = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '+' || c == '/' || c == '='; };
    for (size_t i = 0; i < s.size();) {
        if (!part(s[i])) { i++; continue; }
        size_t j = i;
        while (j < s.size() && part(s[j])) j++;
        std::string word = s.substr(i, j - i);
        i = j;
        if (word[0] == '=') word.erase(0, 1);  // name=key
        size_t eq = word.find('=');
        if (eq != std::string::npos && eq + 1 < word.size()) word.erase(0, eq + 1);
        uint8_t raw[32];
        if (!parse(word, raw)) continue;
        std::array<uint8_t, 32> k;
        memcpy(k.data(), raw, 32);
        if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(k);
    }
    return out;
}

inline void sha1(const uint8_t* d, size_t n, uint8_t (&out)[20]) {
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    auto rot = [](uint32_t x, int k) { return x << k | x >> (32 - k); };
    auto block = [&](const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rot(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], e = h[3], f = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t g = i < 20 ? ((b & c) | (~b & e)) + 0x5a827999 : i < 40 ? (b ^ c ^ e) + 0x6ed9eba1
                         : i < 60 ? ((b & c) | (b & e) | (c & e)) + 0x8f1bbcdc : (b ^ c ^ e) + 0xca62c1d6;
            uint32_t v = rot(a, 5) + g + f + w[i];
            f = e; e = c; c = rot(b, 30); b = a; a = v;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += e; h[4] += f;
    };
    size_t i = 0;
    for (; i + 64 <= n; i += 64) block(d + i);
    uint8_t last[128] = {};
    size_t rest = n - i, size = rest < 56 ? 64 : 128;
    if (rest) memcpy(last, d + i, rest);
    last[rest] = 0x80;
    uint64_t bits = (uint64_t)n * 8;
    for (int k = 0; k < 8; k++) last[size - 1 - k] = (uint8_t)(bits >> (8 * k));
    block(last);
    if (size == 128) block(last + 64);
    for (int k = 0; k < 20; k++) out[k] = (uint8_t)(h[k / 4] >> (24 - 8 * (k % 4)));
}
}  // namespace aes
