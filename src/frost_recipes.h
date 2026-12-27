// What Battlefield V writes down of what it has used, in %LOCALAPPDATA%\Battlefield V\shaders\<number>.cache, one file for each of its
// shader databases, to create it all again the next time it loads: no shaders and nothing compiled, only which ones. "RVMshadr",
// the identifier of the database (16 bytes), 16 that change with the version, and then entries: 0 and 24 bytes, 1 and 8 bytes, or 2
// and a pipeline: u64 its name, six u32, and then each shader as the CityHash64 of its bytes and its size (vertex, pixel, domain,
// hull, geometry; or one of compute) and the description for DirectX 12. Here it is only read, to know whether any is missing from the plan.
#pragma once
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace recipes {
inline uint64_t u64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

// CityHash64 (Google's, MIT license: github.com/google/cityhash), written again here only for what is longer than 64 bytes: a shader always is.
inline uint64_t city(const uint8_t* s, size_t len) {
    if (len <= 64) return 0;
    const uint64_t k1 = 0xb492b66fbe98f273ull;
    auto turn = [](uint64_t v, int n) { return v >> n | v << (64 - n); };
    auto join = [](uint64_t a, uint64_t b) {
        const uint64_t m = 0x9ddfea08eb382d69ull;
        uint64_t x = (a ^ b) * m;
        x ^= x >> 47;
        uint64_t y = (b ^ x) * m;
        y ^= y >> 47;
        return y * m;
    };
    struct Two { uint64_t a, b; };
    auto weak = [&](const uint8_t* p, uint64_t a, uint64_t b) {
        const uint64_t w = u64(p), x = u64(p + 8), y = u64(p + 16), z = u64(p + 24);
        a += w;
        b = turn(b + a + z, 21);
        const uint64_t c = a;
        a += x + y;
        b += turn(a, 44);
        return Two{a + z, b + c};
    };
    uint64_t x = u64(s + len - 40), y = u64(s + len - 16) + u64(s + len - 56), z = join(u64(s + len - 48) + len, u64(s + len - 24));
    Two v = weak(s + len - 64, len, z), w = weak(s + len - 32, y + k1, x);
    x = x * k1 + u64(s);
    for (len = (len - 1) & ~(size_t)63; len; len -= 64, s += 64) {
        x = turn(x + y + v.a + u64(s + 8), 37) * k1;
        y = turn(y + v.b + u64(s + 48), 42) * k1;
        x ^= w.b;
        y += v.a + u64(s + 40);
        z = turn(z + w.a, 33) * k1;
        v = weak(s, v.b * k1, x + w.a);
        w = weak(s + 32, z + w.b, y + u64(s + 16));
        std::swap(z, x);
    }
    return join(join(v.a, w.a) + (y ^ y >> 47) * k1 + z, join(v.b, w.b) + x);
}

struct Used { uint32_t size, stage, times; };  // stage: 0 vertex, 1 pixel, 2 domain, 3 hull, 4 geometry, 5 compute
struct List { std::map<uint64_t, Used> shaders; size_t files = 0, odd = 0, pipelines = 0; };

inline void read(const std::vector<uint8_t>& b, List& out) {
    if (b.size() < 40 || memcmp(b.data(), "RVMshadr", 8)) { out.odd++; return; }
    out.files++;
    auto add = [&](size_t at, uint32_t stage) {
        const uint64_t size = u64(&b[at + 8]);
        if (!size) return;
        Used& u = out.shaders.emplace(u64(&b[at]), Used{(uint32_t)size, stage, 0}).first->second;
        u.times++;
    };
    static const uint8_t none[16] = {};
    const size_t FIXED = 0x2a9;
    for (size_t o = 40; o < b.size();) {
        const size_t left = b.size() - o;
        if (b[o] == 0 && left >= 25) o += 25;
        else if (b[o] == 1 && left >= 9) o += 9;
        else if (b[o] == 2 && left >= 81 && !memcmp(&b[o + 29], none, 4) && !memcmp(&b[o + 49], none, 8) && !memcmp(&b[o + 65], none, 16)) {
            add(o + 33, 5);
            out.pipelines++;
            o += 81;
        } else if (b[o] == 2 && left >= FIXED) {
            for (size_t k = 0; k < 5; k++) if (u64(&b[o + 41 + 16 * k]) > 1u << 24) { out.odd++; return; }
            for (size_t k = 0; k < 5; k++) add(o + 33 + 16 * k, (uint32_t)k);
            out.pipelines++;
            o += FIXED;
            for (;;) {  // what the vertices bring: a name for each, after its length and 24 bytes
                if (b.size() - o < 40) break;
                const uint64_t n = u64(&b[o]);
                if (n < 2 || n > 40 || n > b.size() - o - 32 || b[o + 31 + (size_t)n] || b[o + 32] < '0' || b[o + 32] > 'z') break;
                o += 32 + (size_t)n;
            }
        } else { out.odd++; return; }
    }
}
inline List all(const std::filesystem::path& folder) {
    List out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".cache") continue;
        std::ifstream f(it->path(), std::ios::binary | std::ios::ate);
        const std::streamoff size = f ? (std::streamoff)f.tellg() : 0;
        if (size <= 0 || size > 1 << 30) { out.odd++; continue; }
        std::vector<uint8_t> b((size_t)size);
        f.seekg(0);
        if (f.read((char*)b.data(), size)) read(b, out);
        else out.odd++;
    }
    return out;
}
}  // namespace recipes
