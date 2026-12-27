// NieR:Automata: PlatinumGames' own engine, DirectX 11. Its files are in data\*.cpk, CRI's archives:
//   "CPK " and u32 255, u64 size, a table; at the TocOffset it says, "TOC ", the same, and a table with a row for each file:
//   DirName, FileName, FileSize (stored), ExtractSize, FileOffset (from the smallest of TocOffset and ContentOffset).
// A table is "@UTF", big endian: size, rows, strings, data, name (u32), columns, row length (u16), number of rows (u32). It may be
// scrambled with a fixed series of bytes. A file may be compressed (CRILAYLA: read backwards, copies of at least 3 bytes, and the
// first 256 bytes as they are at the end). The shaders, compiled, are in shader.dat, shader2.dat, shadereff.dat, shadereffcs.dat and
// autoshadereff.dat, one after another inside PlatinumGames' DAT.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include "dxbc.h"
#include "inflate.h"

namespace nier {
typedef std::vector<uint8_t> Data;
struct Table {
    struct Value { uint64_t n = 0; std::string s; };
    std::vector<std::map<std::string, Value>> rows;
    explicit Table(Data d) {
        auto bad = [] { throw std::runtime_error("one of its archives (.cpk) is damaged"); };
        if (d.size() < 40) bad();
        if (memcmp(d.data(), "@UTF", 4)) { uint8_t x = 0x5f; for (uint8_t& c : d) { c ^= x; x = (uint8_t)(x * 0x15); } }
        if (memcmp(d.data(), "@UTF", 4)) bad();
        const uint8_t* b = d.data() + 8;
        const size_t size = d.size() - 8;
        auto big = [&](size_t at, unsigned n) { if (at + n > size) bad(); uint64_t v = 0; while (n--) v = v << 8 | b[at++]; return v; };
        const size_t from = (size_t)big(0, 4), names = (size_t)big(4, 4), columns = (size_t)big(16, 2), length = (size_t)big(18, 2), count = (size_t)big(20, 4);
        auto text = [&](size_t at) { at += names; if (at >= size) bad(); const void* e = memchr(b + at, 0, size - at); if (!e) bad(); return std::string((const char*)b + at, (const char*)e); };
        auto value = [&](unsigned type, size_t& at) {
            static const uint8_t bytes[12] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 4, 8};
            if (type > 11) bad();
            Value v;
            v.n = big(at, bytes[type]);
            at += bytes[type];
            if (type == 10) v.s = text((size_t)v.n);
            return v;
        };
        struct Column { std::string name; unsigned kind, type; Value v; };
        std::vector<Column> cs;
        size_t at = 24;
        for (size_t i = 0; i < columns; i++) {
            unsigned flags = (unsigned)big(at++, 1);
            if (!flags) { at += 3; flags = (unsigned)big(at++, 1); }
            Column c = {text((size_t)big(at, 4)), flags & 0xf0, flags & 15, {}};
            at += 4;
            if (c.kind == 0x30) c.v = value(c.type, at);
            cs.push_back(std::move(c));
        }
        if (count > 4000000 || from + count * length > size) bad();
        for (size_t i = 0; i < count; i++) {
            size_t p = from + i * length;
            rows.emplace_back();
            for (auto& c : cs) rows.back()[c.name] = c.kind == 0x50 ? value(c.type, p) : c.v;
        }
    }
    static uint64_t number(const std::map<std::string, Value>& r, const char* n) { auto x = r.find(n); return x == r.end() ? 0 : x->second.n; }
    static std::string text(const std::map<std::string, Value>& r, const char* n) { auto x = r.find(n); return x == r.end() ? std::string() : x->second.s; }
};
inline Data unpack(const Data& d) {
    if (d.size() < 16 || memcmp(d.data(), "CRILAYLA", 8)) return d;
    const size_t plain = dxbc::u32(&d[8]), stored = dxbc::u32(&d[12]);
    if (plain > 1u << 30 || stored + 16 + 256 > d.size()) throw std::runtime_error("a compressed file is damaged");
    Data o(plain + 256);
    memcpy(o.data(), &d[16 + stored], 256);
    const uint8_t* s = &d[16];
    size_t p = stored, w = plain;  // both go down
    uint64_t buffer = 0;
    unsigned have = 0;
    auto bits = [&](unsigned n) {
        while (have < n) { if (!p) throw std::runtime_error("a compressed file is damaged"); buffer = buffer << 8 | s[--p]; have += 8; }
        have -= n;
        return (uint32_t)(buffer >> have & ((1u << n) - 1));
    };
    uint8_t* out = &o[256];
    while (w) {
        if (!bits(1)) { out[--w] = (uint8_t)bits(8); continue; }
        const size_t back = bits(13) + 3;
        size_t n = 3;
        bool more = true;
        for (unsigned k : {2u, 3u, 5u}) { const uint32_t v = bits(k); n += v; if (v != (1u << k) - 1) { more = false; break; } }
        while (more) { const uint32_t v = bits(8); n += v; more = v == 255; }
        if (w - 1 + back >= plain) throw std::runtime_error("a compressed file is damaged");
        for (; n && w; n--) { w--; out[w] = out[w + back]; }
    }
    return o;
}
inline Data piece(std::ifstream& f, uint64_t at, size_t n) {
    Data d(n);
    f.clear(); f.seekg((std::streamoff)at);
    if (n && !f.read((char*)d.data(), (std::streamsize)n)) throw std::runtime_error("one of its archives (.cpk) could not be read");
    return d;
}
inline Table table(std::ifstream& f, uint64_t at, const char* mark) {
    const Data h = piece(f, at, 16);
    if (memcmp(h.data(), mark, 4)) throw std::runtime_error("one of its archives (.cpk) has a format this app does not know");
    const uint64_t n = dxbc::u32(&h[8]) | (uint64_t)dxbc::u32(&h[12]) << 32;
    if (n > 1u << 28) throw std::runtime_error("one of its archives (.cpk) is damaged");
    return Table(piece(f, at + 16, (size_t)n));
}
// Writes each different shader to `pack` as size + DXBC, the way worker.h reads them. Returns how many. `report`: a line for each file.
inline unsigned extract(const std::filesystem::path& folder, FILE* pack, const std::function<void(unsigned, unsigned)>& progress, std::string& report, std::set<std::string>* known = nullptr) {
    std::vector<std::filesystem::path> list;
    for (auto& x : std::filesystem::directory_iterator(folder)) if (x.path().extension() == L".cpk") list.push_back(x.path());
    std::sort(list.begin(), list.end());
    std::set<std::string> seen;
    unsigned done = 0;
    for (auto& path : list) {
        progress(done++, (unsigned)list.size());
        std::ifstream f(path, std::ios::binary);
        const Table head = table(f, 0, "CPK ");
        if (head.rows.empty()) continue;
        const uint64_t toc = Table::number(head.rows[0], "TocOffset"), content = Table::number(head.rows[0], "ContentOffset"), base = content ? std::min(toc, content) : toc;
        if (!toc) continue;
        for (auto& r : table(f, toc, "TOC ").rows) {
            const std::string name = Table::text(r, "FileName");
            std::string low = name;
            for (char& c : low) c = (char)tolower((unsigned char)c);
            if (low.find("shader") == std::string::npos || low.size() < 4 || low.compare(low.size() - 4, 4, ".dat")) continue;
            const uint64_t size = Table::number(r, "FileSize");
            if (size > 1u << 29) continue;
            const Data d = unpack(piece(f, base + Table::number(r, "FileOffset"), (size_t)size));
            unsigned all = 0, fresh = 0;
            for (size_t i = 0; i + 36 <= d.size();) {
                const void* q = memchr(&d[i], 'D', d.size() - i - 35);
                if (!q) break;
                i = (const uint8_t*)q - d.data();
                const uint8_t* c = &d[i];
                const uint32_t n = memcmp(c, "DXBC", 4) || dxbc::u32(c + 20) != 1 ? 0 : dxbc::u32(c + 24);
                if (n < 64 || n > d.size() - i) { i++; continue; }
                all++;
                if (seen.insert(std::string((const char*)c + 4, 16)).second) {
                    fresh++;
                    if (fwrite(&n, 4, 1, pack) != 1 || fwrite(c, 1, n, pack) != n) throw std::runtime_error("disk full");
                }
                i += n;
            }
            if (all) report += path.filename().string() + ", " + name + ": " + std::to_string(all) + " shaders, " + std::to_string(fresh) + " new\n";
        }
    }
    const unsigned count = (unsigned)seen.size();
    if (known) known->swap(seen);
    return count;
}

// Looks in every file of every archive (21 GB), also inside what is packed with zlib in a DAT, for shaders that are not in `known`.
struct Found { unsigned archives = 0, files = 0, withShaders = 0, shaders = 0, missing = 0, bad = 0; };
inline Found look(const std::filesystem::path& folder, const std::set<std::string>& known, const std::function<bool(unsigned, unsigned)>& progress, std::string& report) {
    struct Job { std::filesystem::path path; std::string name; uint64_t at, size; };
    std::vector<Job> jobs;
    Found r;
    for (auto& x : std::filesystem::directory_iterator(folder)) {
        if (x.path().extension() != L".cpk") continue;
        r.archives++;
        try {
            std::ifstream f(x.path(), std::ios::binary);
            const Table head = table(f, 0, "CPK ");
            const uint64_t toc = Table::number(head.rows.at(0), "TocOffset"), content = Table::number(head.rows[0], "ContentOffset"), base = content ? std::min(toc, content) : toc;
            for (auto& row : table(f, toc, "TOC ").rows) jobs.push_back({x.path(), Table::text(row, "DirName") + "/" + Table::text(row, "FileName"), base + Table::number(row, "FileOffset"), Table::number(row, "FileSize")});
        } catch (std::exception&) { r.bad++; report += x.path().filename().string() + ": not read\n"; }
    }
    std::mutex m;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    std::atomic<int> alive{(int)std::min(16u, std::max(1u, std::thread::hardware_concurrency()))};
    std::set<std::string> missing;
    std::vector<std::thread> threads;
    for (int n = alive; n--;) threads.emplace_back([&] {
        std::filesystem::path now;
        std::ifstream f;
        Data plain;
        for (size_t i; !stop && (i = next++) < jobs.size(); done++) {
            const Job& j = jobs[i];
            unsigned here = 0, fresh = 0;
            bool bad = false;
            auto search = [&](const uint8_t* d, size_t size) {
                for (size_t k = 0; k + 36 <= size;) {
                    const void* q = memchr(d + k, 'D', size - k - 35);
                    if (!q) break;
                    k = (const uint8_t*)q - d;
                    const uint32_t n = memcmp(d + k, "DXBC", 4) || dxbc::u32(d + k + 20) != 1 ? 0 : dxbc::u32(d + k + 24);
                    if (n < 64 || n > size - k) { k++; continue; }
                    here++;
                    std::string digest((const char*)d + k + 4, 16);
                    if (!known.count(digest)) { std::lock_guard<std::mutex> l(m); fresh += missing.insert(digest).second; }
                    k += n;
                }
            };
            try {
                if (j.size > 1u << 30) throw std::runtime_error("too big");
                if (now != j.path) { f.close(); f.clear(); f.open(j.path, std::ios::binary); now = j.path; }
                const Data d = unpack(piece(f, j.at, (size_t)j.size));
                search(d.data(), d.size());
                if (d.size() > 32 && !memcmp(d.data(), "DAT", 4)) {
                    const uint32_t n = dxbc::u32(&d[4]), where = dxbc::u32(&d[8]), names = dxbc::u32(&d[16]), sizes = dxbc::u32(&d[20]);
                    if (n < 100000 && where + 4ull * n <= d.size() && sizes + 4ull * n <= d.size() && names + 4ull <= d.size()) for (uint32_t k = 0; k < n; k++) {
                        const uint64_t a = dxbc::u32(&d[where + 4 * k]), s = dxbc::u32(&d[sizes + 4 * k]);
                        if (s < 8 || a + s > d.size() || d[a] != 0x78 || ((d[a] << 8 | d[a + 1]) % 31)) continue;  // not zlib
                        size_t end = 0;
                        plain.clear();
                        zlib::open(&d[a] + 2, (size_t)s - 2, plain, 256u << 20, end);
                        search(plain.data(), plain.size());
                    }
                }
            } catch (std::exception&) { bad = true; }
            std::lock_guard<std::mutex> l(m);
            r.files++; r.bad += bad; r.shaders += here; r.missing += fresh; r.withShaders += here != 0;
            if (here || bad) report += j.path.filename().string() + ", " + j.name + (bad ? ": not read\n" : ": " + std::to_string(here) + " shaders, " + std::to_string(fresh) + " not in the list\n");
        }
        alive--;
    });
    while (alive) { if (!progress((unsigned)done, (unsigned)jobs.size())) stop = true; std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
    for (auto& t : threads) t.join();
    return r;
}
}  // namespace nier
