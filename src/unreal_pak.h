// Unreal Engine 4 containers (read only): .pak files and .ushaderbytecode libraries. Version of the .pak index: 10 to 12
// from 4.25 on; 3 to 8 before.
#pragma once
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "aes.h"
#include "inflate.h"

namespace unreal {
typedef std::vector<uint8_t> Bytes;

// Bounds-checked little-endian reader. Throws instead of reading outside the buffer.
struct Reader {
    const uint8_t* d; size_t n, at = 0;
    Reader(const uint8_t* p, size_t size) : d(p), n(size) {}
    void need(uint64_t k) const { if (k > n - at) throw std::runtime_error("truncated data"); }
    template <class T> T get() { need(sizeof(T)); T v; memcpy(&v, d + at, sizeof v); at += sizeof v; return v; }
    void skip(uint64_t k) { need(k); at += (size_t)k; }
    std::string str() {
        int32_t len = get<int32_t>();
        std::string s;
        if (len >= 0) { need(len); s.assign((const char*)d + at, len); at += len; }
        else {  // UTF-16; names we look for are ASCII
            uint64_t k = (uint64_t)(-(int64_t)len);
            need(k * 2);
            for (uint64_t i = 0; i < k; i++) { unsigned c = d[at] | d[at + 1] << 8; s += c < 128 ? (char)c : '?'; at += 2; }
        }
        while (!s.empty() && !s.back()) s.pop_back();
        return s;
    }
};

struct Entry {
    std::string name;
    uint64_t offset = 0, size = 0, plain = 0;  // offset of the entry header; stored size; real size
    uint32_t method = 0;                       // 0 = stored as is, else 1-based index into Pak::methods
    bool encrypted = false;
    std::string own;                          // Unreal 6 in counter mode: 12 bytes of its own
    std::vector<uint32_t> blocks;              // stored size of every compressed block
    uint32_t blockSize = 0, head = 53;         // head: of the entry header, without the list of blocks
    uint64_t sealed = UINT64_MAX;              // how much is encrypted, from the start, if it is not everything (Kuro)
    uint64_t data() const { return offset + head + (method ? 4 + 16 * (uint64_t)blocks.size() : 0); }
};

struct Pak {
    std::ifstream f;
    uint64_t length = 0;
    uint32_t version = 0, mark = 0;
    bool encryptedIndex = false, narrow = false, wukong = false;  // narrow: 4.22, with the method of every entry in one byte
    bool locked = false;            // the index is encrypted and `key` is missing or not the right one
    const aes::Key* key = nullptr;  // set before open() for encrypted games
    bool aside = false;             // its key is not the one the worker gets: what is locked is unpacked first
    std::string keyId;              // which key it asks for, 32 digits
    std::string mount;
    std::vector<std::string> methods;
    std::vector<Entry> files;

    Bytes read(uint64_t at, uint64_t size) {
        if (at > length || size > length - at) throw std::runtime_error("position outside the file");
        Bytes b((size_t)size);
        f.clear();
        f.seekg((std::streamoff)at);
        if (size && !f.read((char*)b.data(), (std::streamsize)size)) throw std::runtime_error("read error");
        return b;
    }

    // Part of something encrypted in blocks of 16 bytes that start at `phase` (modulo 16).
    Bytes readLocked(uint64_t at, uint64_t size, unsigned phase) {
        if (!key) throw std::runtime_error("encrypted");
        unsigned before = (unsigned)((at - phase) % 16);
        Bytes b = read(at - before, (size + before + 15) & ~(uint64_t)15);
        key->decrypt(b.data(), b.size());
        return Bytes(b.begin() + before, b.begin() + before + (size_t)size);
    }
    // Part of a file stored without compression.
    Bytes part(const Entry& e, uint64_t at, uint64_t size) {
        if (at > e.size || size > e.size - at) throw std::runtime_error("truncated file");
        return readEntry(e, at, size);
    }
    // Stored bytes of a file, decrypted. `at`: from the start of its data.
    Bytes readEntry(const Entry& e, uint64_t at, uint64_t size) {
        if (e.encrypted && counted) {
            if (!key || e.own.size() != 12) throw std::runtime_error("encrypted");
            Bytes b = read(e.data() + at, size);
            key->counter(b.data(), b.size(), (const uint8_t*)e.own.data(), at);
            return b;
        }
        const unsigned phase = (unsigned)(e.data() % 16);
        if (!e.encrypted || at >= e.sealed) return read(e.data() + at, size);
        if (size <= e.sealed - at) return readLocked(e.data() + at, size, phase);
        Bytes b = readLocked(e.data() + at, e.sealed - at, phase), rest = read(e.data() + e.sealed, size - (e.sealed - at));
        b.insert(b.end(), rest.begin(), rest.end());
        return b;
    }
    bool counted = false;    // Unreal 6: locked with a counter
    std::string own;         // the 12 bytes of the index, of the hashes of the names and of the list of files
    bool openIndex(Bytes& b, const Bytes& sha, int which = 0) {
        if (!encryptedIndex) return true;
        if (!key) return false;
        if (counted) key->counter(b.data(), b.size(), (const uint8_t*)&own[12 * which]);
        else key->decrypt(b.data(), b.size() & ~(size_t)15);
        // What the check covers in the newest versions is not known for sure: the beginning tells too.
        if (version >= 13 && (which ? true : b.size() > 13 && b[1] < 4 && !b[2] && !b[3] && !memcmp(&b[4], "../../../", 9))) return true;
        uint8_t h[20];
        aes::sha1(b.data(), b.size(), h);
        return !memcmp(h, sha.data(), 20);
    }

    // Kuro Games (Wuthering Waves) calls its own format 12: the same flags in another order, position and real size
    // exchanged, and one more byte that says how much of the file is encrypted. As CUE4Parse (Apache 2.0) documents it.
    bool kuro = false;
    static Entry decode(const Bytes& e, size_t at, bool kuro = false, bool counted = false) {
        if (at > e.size()) throw std::runtime_error("bad entry");
        Reader r(e.data() + at, e.size() - at);
        Entry x;
        uint32_t v = r.get<uint32_t>();
        if (kuro) {
            v = (v >> 16 & 0x3f) | (v & 0xffff) << 6 | (v >> 28 & 1) << 22 | (v >> 22 & 0x3f) << 23 | (v >> 30 & 3) << 29 | (v >> 29 & 1) << 31;
            const uint8_t how = r.get<uint8_t>();
            if (how == 1) x.sealed = 0x200000;
            else if (how == 2) x.sealed = 0x800;
            else if (how == 4) x.sealed = 0;
            else if (how) throw std::runtime_error("encrypted in a way that is not known: " + std::to_string(how));
        }
        x.method = v >> 23 & 0x3f;
        x.encrypted = v >> 22 & 1;
        uint32_t count = v >> 6 & 0xffff;
        x.blockSize = (v & 0x3f) == 0x3f ? r.get<uint32_t>() : (v & 0x3f) << 11;
        auto num = [&](int bit) { return v >> bit & 1 ? (uint64_t)r.get<uint32_t>() : r.get<uint64_t>(); };
        x.offset = num(31);
        x.plain = num(30);
        if (kuro) std::swap(x.offset, x.plain);
        if (counted && x.encrypted) { r.need(12); x.own.assign((const char*)r.d + r.at, 12); r.skip(12); }
        x.size = x.method ? num(29) : x.plain;
        if (count == 1 && x.plain < 65536) x.blockSize = (uint32_t)x.plain;  // 4.26 only writes it rounded down; the engine does this too
        if (count == 1 && !x.encrypted) x.blocks.push_back((uint32_t)x.size);
        else for (uint32_t i = 0; i < count; i++) x.blocks.push_back(r.get<uint32_t>());
        return x;
    }

    // The last bytes of the file: key id (16), index encrypted (1), mark (4), version (4), index position and size
    // (8 + 8), SHA-1 of the index (20), names of the compression methods (32 each). Some studios use their own mark
    // and version and another number of names (The Outlast Trials: A590ED1E, 12 and 4), with the rest as usual.
    // Returns the SHA-1.
    static uint32_t dxbcU32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
    Bytes footer(uint64_t& at, uint64_t& size) {
        const uint32_t unrealMark = 0x5A6F12E1;
        const size_t fixed = 61;
        if (length < fixed) throw std::runtime_error("file too short");
        // From version 14 on there is more at the end: the number of the package (4) and, in 15, how it is locked (1) and
        // the 12 bytes of three pieces. As CUE4Parse (Apache 2.0) documents it.
        for (uint32_t v : {15u, 14u, 13u}) {
            const uint64_t more = v == 15 ? 41 : v == 14 ? 4 : 0, total = fixed + 160 + more;
            if (length < total) continue;
            Bytes foot = read(length - total, total);
            if (dxbcU32(&foot[17]) != unrealMark || dxbcU32(&foot[21]) != v || foot[16] > 1) continue;
            char id[33];
            snprintf(id, sizeof id, "%08X%08X%08X%08X", dxbcU32(&foot[0]), dxbcU32(&foot[4]), dxbcU32(&foot[8]), dxbcU32(&foot[12]));
            keyId = id;
            encryptedIndex = foot[16]; version = v; mark = unrealMark; narrow = false;
            memcpy(&at, &foot[25], 8);
            memcpy(&size, &foot[33], 8);
            if (at > length - total || size > length - total - at) throw std::runtime_error("position outside the file");
            methods.clear();
            for (int i = 0; i < 5; i++) methods.emplace_back((const char*)&foot[61 + 32 * i], strnlen((const char*)&foot[61 + 32 * i], 32));
            if (v == 15) {
                if (foot[225] > 2) throw std::runtime_error("encrypted in a way that is not known: " + std::to_string(foot[225]));
                counted = foot[225] == 2;
                own.assign((const char*)&foot[226], 36);
            }
            return Bytes(foot.begin() + 41, foot.begin() + 61);
        }
        // Black Myth: Wukong (Unreal 5.0): two more bytes before the position of the index, and one more in the header of each
        // file. Also in CUE4Parse (Apache 2.0); seen here in its own packages.
        wukong = false;
        if (length >= fixed + 162) {
            const uint64_t total = fixed + 162;
            Bytes foot = read(length - total, total);
            const uint32_t v = dxbcU32(&foot[21]);
            memcpy(&at, &foot[27], 8);
            memcpy(&size, &foot[35], 8);
            if (dxbcU32(&foot[17]) == unrealMark && foot[16] <= 1 && v >= 10 && v <= 12 && size && at <= length - total && size <= length - total - at) {
                char id[33];
                snprintf(id, sizeof id, "%08X%08X%08X%08X", dxbcU32(&foot[0]), dxbcU32(&foot[4]), dxbcU32(&foot[8]), dxbcU32(&foot[12]));
                keyId = id;
                encryptedIndex = foot[16]; version = v; mark = unrealMark; narrow = false; wukong = true;
                methods.clear();
                for (int i = 0; i < 5; i++) methods.emplace_back((const char*)&foot[63 + 32 * i], strnlen((const char*)&foot[63 + 32 * i], 32));
                return Bytes(foot.begin() + 43, foot.begin() + 63);
            }
        }
        for (size_t names : {5, 4, 6, 3, 8, 7, 0}) {  // 0: before 4.22, which has 4; 5 from 4.23 on
            uint64_t total = fixed + names * 32;
            if (length < total) continue;
            Bytes foot = read(length - total, total);
            Reader r(foot.data(), foot.size());
            uint32_t own[4];
            for (uint32_t& v : own) v = r.get<uint32_t>();
            uint8_t enc = r.get<uint8_t>();
            uint32_t m = r.get<uint32_t>(), v = r.get<uint32_t>();
            at = r.get<uint64_t>(); size = r.get<uint64_t>();
            if (m == unrealMark && names == 5 && (v < 8 || v == 9 || v > 12)) throw std::runtime_error("unsupported index version: " + std::to_string(v));
            const bool old = m == unrealMark && (names ? v == 8 : v >= 3 && v < 8);
            if (v < 4 && old) enc = 0;
            if (enc > 1 || (!old && (v < 10 || v > 12)) || !size || at > length - total || size > length - total - at) continue;
            Bytes sha(foot.begin() + r.at, foot.begin() + r.at + 20);
            r.skip(20);
            std::vector<std::string> found;
            bool text = true;
            for (size_t i = 0; i < names; i++, r.skip(32)) {
                const char* s = (const char*)foot.data() + r.at;
                size_t k = strnlen(s, 32);
                for (size_t j = 0; j < 32; j++) text &= j < k ? s[j] > 32 && s[j] < 127 : !s[j];
                found.emplace_back(s, k);
            }
            if (!text) continue;
            char text32[33];
            snprintf(text32, sizeof text32, "%08X%08X%08X%08X", own[0], own[1], own[2], own[3]);
            keyId = text32;
            encryptedIndex = enc; version = v; mark = m; methods = found;
            narrow = old && names == 4;
            if (!names) methods = {"Zlib", "Gzip", "", "Oodle"};
            return sha;
        }
        throw std::runtime_error("unknown .pak format");
    }

    // The list of files from version 13 on: every folder says how much of its name is as in the one before.
    void sorted(const Bytes& b, const Bytes& entries) {
        Reader r(b.data(), b.size());
        r.skip(4);
        const uint32_t dirs = r.get<uint32_t>(), many = r.get<uint32_t>(), every = r.get<uint32_t>(), dirBytes = r.get<uint32_t>(), nameBytes = r.get<uint32_t>(), hashes = r.get<uint32_t>();
        r.skip(4);
        if (!every) throw std::runtime_error("unknown list of files");
        r.skip(12ull * hashes + 4ull * (((uint64_t)dirs + every - 1) / every + 1));
        const uint8_t* start = r.d + r.at; r.skip(4ull * dirs + 4);
        const uint8_t* at = r.d + r.at; r.skip(4ull * many + 4);
        const uint8_t* where = r.d + r.at; r.skip(4ull * many);
        r.need((uint64_t)dirBytes + nameBytes);
        Reader d(r.d + r.at, dirBytes);
        const char* text = (const char*)r.d + r.at + dirBytes;
        std::string dir;
        for (uint32_t i = 0; i < dirs; i++) {
            const uint32_t same = d.get<uint32_t>(), more = d.get<uint32_t>();
            d.need(more);
            if (same > dir.size()) throw std::runtime_error("unknown list of files");
            dir.resize(same);
            dir.append((const char*)d.d + d.at, more);
            d.skip(more);
            for (uint32_t k = dxbcU32(start + 4 * (size_t)i), end = dxbcU32(start + 4 * (size_t)i + 4); k < end; k++) {
                if (k >= many) throw std::runtime_error("unknown list of files");
                const uint32_t a = dxbcU32(at + 4 * (size_t)k), z = dxbcU32(at + 4 * (size_t)k + 4);
                const int32_t n = (int32_t)dxbcU32(where + 4 * (size_t)k);
                if (a > z || z > nameBytes) throw std::runtime_error("unknown list of files");
                if (n < 0) continue;  // not encoded: only used for odd entries
                Entry e = decode(entries, (size_t)n, false, counted);
                e.name = dir + std::string(text + a, z - a);
                files.push_back(std::move(e));
            }
        }
    }

    void open(const std::filesystem::path& path) {
        f.open(path, std::ios::binary);
        if (!f) throw std::runtime_error("cannot open");
        length = std::filesystem::file_size(path);
        uint64_t at = 0, size = 0;
        Bytes sha = footer(at, size);

        Bytes index = read(at, size);
        if (!openIndex(index, sha)) {
            // Neverness to Everness writes the position of its index one byte too far.
            bool good = false;
            if (key && version == 12 && at) { index = read(at - 1, size); good = openIndex(index, sha); }
            if (!good) { locked = true; return; }
        }
        Reader x(index.data(), index.size());
        mount = x.str();
        if (version < 10) {  // one entry after another, with everything in it
            for (uint32_t n = x.get<uint32_t>(); n--;) {
                Entry e;
                e.name = x.str();
                e.offset = x.get<uint64_t>(); e.size = x.get<uint64_t>(); e.plain = x.get<uint64_t>();
                e.method = narrow ? x.get<uint8_t>() : x.get<uint32_t>();
                e.head = narrow ? 50 : 53;
                x.skip(20);
                uint64_t expected = 0;
                bool odd = false;
                if (e.method) {
                    uint32_t many = x.get<uint32_t>();
                    x.need(16ull * many);
                    expected = e.data() + 16ull * many - (version >= 5 ? e.offset : 0);  // from version 5 on, counted from the entry
                    for (uint32_t i = 0; i < many; i++) {
                        uint64_t from = x.get<uint64_t>(), to = x.get<uint64_t>();
                        odd |= from != expected || to < from || to - from > 64u << 20;
                        e.blocks.push_back((uint32_t)(to - from));
                        expected = to;
                    }
                }
                e.encrypted = x.get<uint8_t>() & 1;
                e.blockSize = x.get<uint32_t>();
                if (e.encrypted && e.method) odd = false;  // each block is rounded up to 16 bytes
                if (!odd) files.push_back(std::move(e));
            }
            return;
        }
        x.skip(4 + 8);
        if (x.get<uint32_t>()) x.skip(8 + 8 + 20);
        if (!x.get<uint32_t>()) throw std::runtime_error("index has no names");
        uint64_t dirAt = x.get<uint64_t>(), dirSize = x.get<uint64_t>();
        x.need(20);
        Bytes dirSha(index.begin() + x.at, index.begin() + x.at + 20);
        x.skip(20);
        uint32_t encoded = x.get<uint32_t>();
        x.need(encoded);
        Bytes entries(index.begin() + x.at, index.begin() + x.at + encoded);

        Bytes names = read(dirAt, dirSize);
        if (!openIndex(names, dirSha, 2)) throw std::runtime_error("the list of names does not match the key");
        // Which of the two formats 12: the one whose entries say the same as the header before each file.
        if (version == 12 && mark == 0x5A6F12E1) {
            unsigned right[2] = {}, looked = 0;
            Reader d(names.data(), names.size());
            try {
                for (uint32_t dirs = d.get<uint32_t>(); dirs-- && looked < 16;) {
                    d.str();
                    for (uint32_t k = d.get<uint32_t>(); k--;) {
                        d.str();
                        int32_t where = d.get<int32_t>();
                        if (where < 0 || looked >= 16) continue;
                        looked++;
                        for (int way = 0; way < 2; way++) try {
                            Entry e = decode(entries, (size_t)where, way);
                            Bytes h = read(e.offset, 28);
                            Reader r(h.data(), h.size());
                            r.skip(8);
                            uint64_t stored = r.get<uint64_t>(), plain = r.get<uint64_t>();
                            right[way] += stored == e.size && plain == e.plain && r.get<uint32_t>() == e.method;
                        } catch (std::runtime_error&) {}
                    }
                }
            } catch (std::runtime_error&) {}
            kuro = right[1] > right[0];
        }
        if (version >= 13 && names.size() >= 32 && dxbcU32(names.data()) == 0x50464451) { sorted(names, entries); return; }
        Reader d(names.data(), names.size());
        for (uint32_t dirs = d.get<uint32_t>(); dirs--;) {
            std::string dir = d.str();
            for (uint32_t k = d.get<uint32_t>(); k--;) {
                std::string name = d.str();
                int32_t where = d.get<int32_t>();
                Entry e;
                if (where >= 0) try { e = decode(entries, (size_t)where, kuro, counted); } catch (std::runtime_error&) { if (!kuro) throw; continue; }
                else continue;  // not encoded: only used for odd entries
                if (wukong) e.head = 54;
                e.name = dir + name;
                files.push_back(std::move(e));
            }
        }
    }
};

// FSerializedShaderArchive, as written by 4.25-4.27.
struct ShaderLib {
    struct Code { uint64_t offset; uint32_t size, plain; uint8_t stage; };
    uint32_t version = 0, maps = 0, width = 20;  // width: of a hash
    std::vector<Code> shaders;
    uint64_t codeAt = 0;  // from the start of the library

    // `get(at, size)` returns bytes of the library.
    template <class F> void open(uint64_t total, F get) {
        try { open(total, get, 20); } catch (std::runtime_error&) { *this = ShaderLib(); open(total, get, 8); }  // 5.8 and later
    }
    template <class F> void open(uint64_t total, F get, uint32_t hash) {
        width = hash;
        uint64_t at = 0;
        auto u32 = [&] { Bytes b = get(at, 4); at += 4; return Reader(b.data(), 4).get<uint32_t>(); };
        auto skipArray = [&](uint64_t width) {
            uint32_t n = u32();
            if (n > (total - at) / width) throw std::runtime_error("bad shader table");
            at += n * width;
            return n;
        };
        version = u32();
        maps = skipArray(hash);
        uint32_t hashes = skipArray(hash);
        uint32_t mapEntries = skipArray(16), n = u32();
        if (mapEntries != maps || n != hashes || n > (total - at) / 17) throw std::runtime_error("unknown shader library format");
        Bytes t = get(at, 17ull * n);
        at += t.size();
        Reader r(t.data(), t.size());
        for (uint32_t i = 0; i < n; i++) {
            Code c;
            c.offset = r.get<uint64_t>(); c.size = r.get<uint32_t>(); c.plain = r.get<uint32_t>(); c.stage = r.get<uint8_t>();
            if (hash == 8 && c.stage & 16) { c.stage &= 15; c.plain = c.size; }  // stored as it is; the number is something else
            shaders.push_back(c);
        }
        skipArray(16);
        skipArray(4);
        codeAt = at;
    }
};

// The libraries before 4.25: [version u32][count u32] and, for each shader, its hash (20) and size, position, real size and
// stage, in an order that changed between versions. Then, the code. Every order is tried, and `good(code)` says whether what
// it finds is a shader.
template <class F, class Good> bool openOld(ShaderLib& lib, uint64_t total, F get, Good good) {
    for (unsigned lead : {4u, 0u, 8u}) {
        if (total < lead + 4) continue;
        Bytes b = get(lead, 4);
        const uint32_t n = Reader(b.data(), 4).get<uint32_t>();
        if (!n || n > 4000000) continue;
        for (unsigned order = 0; order < 6; order++) {
            const unsigned width = order < 4 ? 37 : 36;  // 4 and 5: without the stage
            const uint64_t begin = lead + 4, codeAt = begin + (uint64_t)n * width;
            if (codeAt >= total) continue;
            Bytes t = get(begin, codeAt - begin);
            for (bool relative : {true, false}) {
                ShaderLib out;
                out.codeAt = relative ? codeAt : 0;
                bool ok = true;
                for (uint32_t i = 0; ok && i < n; i++) {
                    Reader r(&t[(size_t)i * width + 20], width - 20);
                    ShaderLib::Code c{0, 0, 0, 0};
                    if (order == 0 || order == 4) { c.size = r.get<uint32_t>(); c.offset = r.get<uint64_t>(); c.plain = r.get<uint32_t>(); }
                    else if (order == 1 || order == 5) { c.offset = r.get<uint64_t>(); c.size = r.get<uint32_t>(); c.plain = r.get<uint32_t>(); }
                    else if (order == 2) { c.size = r.get<uint32_t>(); c.plain = r.get<uint32_t>(); c.offset = r.get<uint64_t>(); }
                    else { c.plain = r.get<uint32_t>(); c.size = r.get<uint32_t>(); c.offset = r.get<uint64_t>(); }
                    if (width == 37) c.stage = r.get<uint8_t>();
                    const uint64_t room = total - out.codeAt;
                    ok = c.stage < 16 && c.size && c.size <= c.plain && c.plain <= 64u << 20 && c.size <= room && c.offset <= room - c.size && (relative || c.offset >= codeAt);
                    out.shaders.push_back(c);
                }
                for (uint32_t i = 0; ok && i < 8; i++) {
                    const ShaderLib::Code& c = out.shaders[(size_t)((uint64_t)i * n / 8)];
                    if (good(c, get(out.codeAt + c.offset, c.size))) { lib = out; return true; }
                }
            }
        }
    }
    return false;
}
}  // namespace unreal
