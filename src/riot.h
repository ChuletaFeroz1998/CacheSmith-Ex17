// League of Legends: Riot's own engine, DirectX 11. All its compiled shaders are in one archive (.wad, version 3):
// a 272-byte header whose last 4 bytes are the count, then 32 bytes for each file: hash of its name, position, stored
// size, real size, type (low 4 bits: 0 = as is, 3 = Zstandard). The shader files are a list of size + DXBC; the others
// say which defines each one is for. The few in Bootstrap.windows.wad.client are all here too.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include "dxbc.h"
#include "zstd.h"

namespace riot {
static const wchar_t ARCHIVE[] = L"Game\\DATA\\FINAL\\ShaderCache.dx11.wad.client";

// Writes each different shader to `pack` as size + DXBC, the way worker.h reads them. Returns how many.
// `known`: if given, gets the digests of the shaders.
inline unsigned extract(const std::vector<uint8_t>& wad, FILE* pack, const std::function<bool(unsigned, unsigned, unsigned)>& progress, std::set<std::string>* known = nullptr) {
    if (wad.size() < 272 || memcmp(wad.data(), "RW\x03", 3)) throw std::runtime_error("the shader archive has a format this app does not know");
    const uint32_t n = dxbc::u32(&wad[268]);
    if (n > (wad.size() - 272) / 32) throw std::runtime_error("the shader archive is damaged");
    std::set<std::string> seen;
    std::vector<uint8_t> b;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = &wad[272 + 32 * (size_t)i];
        const uint32_t at = dxbc::u32(e + 8), stored = dxbc::u32(e + 12), real = dxbc::u32(e + 16), type = e[20] & 15;
        if ((uint64_t)at + stored > wad.size()) throw std::runtime_error("the shader archive is damaged");
        b.clear();
        if (type == 0) b.assign(&wad[at], &wad[at] + stored);
        else if (type == 3) { b.reserve(real); for (size_t p = 0; p < stored;) p += zstd::frame(&wad[at] + p, stored - p, b); }
        else continue;
        for (size_t p = 0; p + 36 <= b.size();) {
            const uint8_t* c = &b[p + 4];
            if (memcmp(c, "DXBC", 4)) break;  // a list of defines
            const uint32_t size = dxbc::u32(c + 24);
            if (size < 32 || size > b.size() - p - 4) throw std::runtime_error("a group of shaders is damaged");
            if (seen.insert(std::string((const char*)c + 4, 16)).second)
                if (fwrite(&size, 4, 1, pack) != 1 || fwrite(c, 1, size, pack) != size) throw std::runtime_error("disk full: the shaders take 1.7 GB while they are compiled");
            const uint32_t step = dxbc::u32(&b[p]);  // counts one byte more than the shader
            if (step < size) throw std::runtime_error("a group of shaders is damaged");
            p += 4 + (size_t)step;
        }
        if (!progress(i + 1, n, (unsigned)seen.size())) return 0;
    }
    const unsigned count = (unsigned)seen.size();
    if (known) known->swap(seen);
    return count;
}

// Looks for shaders in any archive of the game. Type 4 (several pieces) is only used for textures; those are not opened.
struct Found { unsigned files = 0, withShaders = 0, shaders = 0, missing = 0, pieces = 0, bad = 0; };  // missing: not in `known`
inline Found look(const uint8_t* wad, size_t size, const std::set<std::string>& known, std::set<std::string>& missing, const std::function<void()>& step) {
    Found r;
    if (size < 272 || memcmp(wad, "RW\x03", 3)) { r.bad++; return r; }
    const uint32_t n = dxbc::u32(wad + 268);
    if (n > (size - 272) / 32) { r.bad++; return r; }
    std::vector<uint8_t> b;
    for (uint32_t i = 0; i < n; i++) {
        if (i % 64 == 0) step();
        const uint8_t* e = wad + 272 + 32 * (size_t)i;
        const uint32_t at = dxbc::u32(e + 8), stored = dxbc::u32(e + 12), type = e[20] & 15;
        if ((uint64_t)at + stored > size) { r.bad++; continue; }
        r.files++;
        const uint8_t* p = wad + at;
        size_t have = stored;
        if (type == 4) { r.pieces++; continue; }
        if (type == 3) {
            b.clear();
            try { for (size_t q = 0; q < stored;) q += zstd::frame(wad + at + q, stored - q, b); } catch (std::exception&) { r.bad++; continue; }
            p = b.data();
            have = b.size();
        } else if (type) { r.bad++; continue; }
        bool any = false;
        for (const uint8_t *q = p, *end = p + have; q + 32 < end; q++) {
            q = (const uint8_t*)memchr(q, 'D', end - q - 32);
            if (!q) break;
            if (memcmp(q, "DXBC", 4) || dxbc::u32(q + 20) != 1 || dxbc::u32(q + 24) < 64 || dxbc::u32(q + 24) > (size_t)(end - q)) continue;
            any = true;
            r.shaders++;
            std::string digest((const char*)q + 4, 16);
            if (!known.count(digest) && missing.insert(digest).second) r.missing++;
        }
        r.withShaders += any;
    }
    return r;
}
}
