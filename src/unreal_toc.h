// Unreal Engine 5 containers (read only): a .utoc is the index of one or more .ucas files ("IoStore"). The shaders are
// there since 5.0: one chunk per library (type 8) that lists them, and one chunk per group of shaders (type 9).
#pragma once
#include "dxbc.h"
#include "oodle.h"
#include "unreal_pak.h"

namespace unreal {
struct Toc {
    enum { LIBRARY = 8, GROUP = 9 };
    struct Chunk { std::string id; uint64_t at, size; };          // id: 12 bytes, the last one is the type
    struct Block { uint64_t at; uint32_t size, plain; uint8_t method; };
    std::filesystem::path path;
    std::vector<Chunk> chunks;
    std::vector<Block> blocks;
    std::vector<std::string> methods;
    uint32_t version = 0, blockSize = 0;
    uint64_t partSize = 0;
    bool encrypted = false;
    bool fetched = false;           // made by unreal_downloads.h
    const aes::Key* key = nullptr;  // for encrypted games
    bool aside = false;             // its key is not the one the worker gets: its shaders are unpacked first
    // Unreal 6 can also lock with a counter (AES-CTR): every block has 12 bytes of its own, and the names of the chunks
    // are locked too. As CUE4Parse (Apache 2.0) documents it.
    bool counted = false;
    std::string keyId;              // which key it asks for, 32 digits
    std::string own, names_;        // the 12 bytes of every block, and the two of the index; the names, still locked
    Bytes start;                    // the first bytes of the list of files, still locked
    std::vector<std::filesystem::path> parts;  // the .ucas files
    std::vector<std::unique_ptr<Pak>> open_;   // only to read from them

    void open(const std::filesystem::path& file) {
        path = file;
        Pak f;
        f.f.open(file, std::ios::binary);
        if (!f.f) throw std::runtime_error("cannot open");
        f.length = std::filesystem::file_size(file);
        if (f.length > 1u << 30) throw std::runtime_error("index too big");
        Bytes d = f.read(0, f.length);
        Reader r(d.data(), d.size());
        r.need(144);
        if (memcmp(d.data(), "-==--==--==--==-", 16)) throw std::runtime_error("unknown .utoc format");
        version = d[16];
        if (version < 2 || version > 16) throw std::runtime_error("unsupported .utoc version " + std::to_string(version));
        r.skip(20);
        uint32_t head = r.get<uint32_t>(), count = r.get<uint32_t>(), blockCount = r.get<uint32_t>(), blockWidth = r.get<uint32_t>();
        uint32_t names = r.get<uint32_t>(), nameWidth = r.get<uint32_t>();
        blockSize = r.get<uint32_t>();
        r.skip(4);
        uint32_t partCount = r.get<uint32_t>();
        encrypted = d[80] & 2;
        counted = encrypted && version >= 12 && d[81] == 2;
        if (encrypted && version >= 10 && d[81] > 2) throw std::runtime_error("encrypted in a way that is not known: " + std::to_string(d[81]));
        char id32[33];
        snprintf(id32, sizeof id32, "%08X%08X%08X%08X", dxbc::u32(&d[64]), dxbc::u32(&d[68]), dxbc::u32(&d[72]), dxbc::u32(&d[76]));
        keyId = id32;
        const uint32_t list = dxbc::u32(&d[48]), pieces = counted ? dxbc::u32(&d[104]) : 0, idsSize = counted ? dxbc::u32(&d[108]) : 0;
        if (counted && (pieces != blockCount || idsSize != ((12ull * count + 15) & ~15ull))) throw std::runtime_error("unknown .utoc format");
        uint32_t seeds = 0, overflow = 0;
        memcpy(&partSize, &d[88], 8);
        if (version >= 4) memcpy(&seeds, &d[84], 4);
        if (version >= 5) memcpy(&overflow, &d[96], 4);
        if (!partSize || partCount < 1) { partSize = ~0ull; partCount = 1; }
        if (blockWidth != 12 || !blockSize || names > 16 || nameWidth > 256) throw std::runtime_error("unknown .utoc format");
        r.at = 0;
        r.skip(head);
        const uint64_t idsWidth = counted ? idsSize : 12ull * count;
        r.need(idsWidth + 10ull * count + (counted ? 12ull * pieces + 24 : 0) + 4ull * seeds + 4ull * overflow + 12ull * blockCount + (uint64_t)names * nameWidth);
        const uint8_t* id = r.d + r.at;
        r.skip(idsWidth);
        if (counted) names_.assign((const char*)id, idsSize);
        auto big = [](const uint8_t* p) { uint64_t v = 0; for (int i = 0; i < 5; i++) v = v << 8 | p[i]; return v; };
        auto small = [](const uint8_t* p, int n) { uint64_t v = 0; for (int i = n; i--;) v = v << 8 | p[i]; return v; };
        for (uint32_t i = 0; i < count; i++) chunks.push_back({std::string((const char*)id + 12 * (size_t)i, 12), big(r.d + r.at + 10 * (size_t)i), big(r.d + r.at + 10 * (size_t)i + 5)});
        r.skip(10ull * count + 4ull * seeds + 4ull * overflow);
        for (uint32_t i = 0; i < blockCount; i++) {
            const uint8_t* b = r.d + r.at + 12 * (size_t)i;
            blocks.push_back({small(b, 5), (uint32_t)small(b + 5, 3), (uint32_t)small(b + 8, 3), b[11]});
        }
        r.skip(12ull * blockCount);
        if (counted) { own.assign((const char*)r.d + r.at, 12 * ((size_t)pieces + 2)); r.skip(own.size()); }
        for (uint32_t i = 0; i < names; i++, r.skip(nameWidth)) methods.emplace_back((const char*)r.d + r.at, strnlen((const char*)r.d + r.at, nameWidth));
        if (encrypted && !counted && list >= 16) try {  // signatures come before the list of files
            if (d[80] & 4) { uint32_t n = r.get<uint32_t>(); r.skip(2ull * n + 20ull * blockCount); }
            r.need(16);
            start.assign(r.d + r.at, r.d + r.at + 16);
        } catch (std::runtime_error&) {}
        if (key && counted) unlock(*key);
        for (uint32_t i = 0; i < partCount; i++) {
            std::filesystem::path p = file;
            p.replace_extension();
            if (i) p += "_s" + std::to_string(i);
            p += ".ucas";
            parts.push_back(p);
        }
        open_.resize(parts.size());
    }

    // Tries a key on what tells if it is the right one: the kinds of the chunks, or the beginning of the list of files.
    bool unlock(const aes::Key& k) {
        if (!encrypted) return true;
        if (counted) {
            std::string s = names_;
            k.counter((uint8_t*)&s[0], s.size(), (const uint8_t*)&own[own.size() - 24]);
            for (size_t i = 0; i < chunks.size(); i++) if (!s[12 * i + 11] || (uint8_t)s[12 * i + 11] > 20) return false;
            for (size_t i = 0; i < chunks.size(); i++) chunks[i].id = s.substr(12 * i, 12);
        } else {
            if (start.empty()) return false;
            Bytes b = start;
            k.decrypt(b.data(), b.size());
            if (dxbc::u32(b.data()) < 2 || dxbc::u32(b.data()) > 1024 || memcmp(&b[4], "../", 3)) return false;
        }
        key = &k;
        return true;
    }

    typedef std::vector<std::unique_ptr<Pak>> Files;  // each thread needs its own
    Bytes stored(uint64_t at, uint64_t size, size_t block, Files* mine = nullptr) {
        size_t n = (size_t)(at / partSize);
        if (n >= parts.size()) throw std::runtime_error("position outside the container");
        if (mine) mine->resize(parts.size());
        auto& p = mine ? (*mine)[n] : open_[n];
        if (!p) {
            p.reset(new Pak);
            p->key = key;
            p->f.open(parts[n], std::ios::binary);
            if (!p->f) { p.reset(); throw std::runtime_error("a .ucas file is missing"); }
            p->length = std::filesystem::file_size(parts[n]);
        }
        if (counted) {
            if (!key) throw std::runtime_error("encrypted");
            Bytes b = p->read(at % partSize, size);
            key->counter(b.data(), b.size(), (const uint8_t*)&own[12 * block]);
            return b;
        }
        return encrypted ? p->readLocked(at % partSize, size, 0) : p->read(at % partSize, size);
    }

    // The blocks of a chunk; false if it does not start where a block does, or goes past the end.
    bool range(const Chunk& c, size_t& first, size_t& last) const {
        first = (size_t)(c.at / blockSize);
        last = c.size ? (size_t)((c.at + c.size - 1) / blockSize) : first;
        return c.size && c.at % blockSize == 0 && last < blocks.size();
    }
    // Where the chunk is in a .ucas, if it is there in one piece and not compressed.
    bool direct(const Chunk& c, size_t& part, uint64_t& at) const {
        size_t a, b;
        if (aside || counted || !range(c, a, b)) return false;
        for (size_t i = a; i <= b; i++)
            if (blocks[i].method || (i < b && (blocks[i].size != blockSize || blocks[i + 1].at != blocks[i].at + blockSize))) return false;
        part = (size_t)(blocks[a].at / partSize);
        at = blocks[a].at % partSize;
        return part < parts.size() && blocks[b].at / partSize == part;
    }
    Bytes get(const Chunk& c, Files* mine = nullptr, uint64_t most = 256u << 20) {
        size_t a, b;
        if (c.size > most || !range(c, a, b)) throw std::runtime_error("bad chunk");
        Bytes out;
        for (size_t i = a; i <= b; i++) {
            const Block& k = blocks[i];
            Bytes s = stored(k.at, k.size, i, mine);
            if (k.method) {
                if (k.method > methods.size() || (methods[k.method - 1] != "Oodle" && methods[k.method - 1] != "oodle")) throw std::runtime_error("compressed in a way that is not supported");
                Bytes o(k.plain);
                if (!oodle::unpack(s.data(), s.size(), o.data(), o.size())) throw std::runtime_error("a block could not be decompressed");
                s.swap(o);
            }
            out.insert(out.end(), s.begin(), s.end());
        }
        if (out.size() < c.size) throw std::runtime_error("truncated chunk");
        out.resize((size_t)c.size);
        return out;
    }
};

// Patches replace what they repeat: "name_0_P", "name_1_P"... are read by number, after everything that is not a patch.
inline long patchNumber(const std::filesystem::path& p) {
    auto u = p.stem().u8string();
    std::string n(u.begin(), u.end());
    for (char& c : n) c = (char)tolower((unsigned char)c);
    if (n.size() < 2 || n.compare(n.size() - 2, 2, "_p")) return 0;
    size_t end = n.size() - 2, at = end;
    while (at && isdigit((unsigned char)n[at - 1])) at--;
    return at == end || !at || n[at - 1] != '_' || end - at > 6 ? 1 : 2 + atol(n.substr(at, end - at).c_str());
}
// Content\Paks and, next to it, the folders where some games keep their patches (Neverness to Everness).
inline std::vector<std::filesystem::path> pakFolders(const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> out = {folder};
    std::error_code ec;
    for (const char* n : {"PatchPaks", "TagPatchPaks"}) if (std::filesystem::is_directory(folder.parent_path() / n, ec)) out.push_back(folder.parent_path() / n);
    // Silver Palace downloads most of its packages, the shaders too, to Saved\\PersistentDownloadDir\\Paks\\<package>
    const std::filesystem::path saved = folder.parent_path().parent_path() / "Saved";
    for (const auto& in : {saved / "Paks", saved / "StartupDownloadDir" / "Paks", saved / "PersistentDownloadDir" / "Paks"}) {
        std::vector<std::filesystem::path> more;
        for (std::filesystem::directory_iterator i(in, ec), end; !ec && i != end; i.increment(ec)) { std::error_code e; if (i->is_directory(e)) more.push_back(i->path()); }
        std::sort(more.begin(), more.end());
        out.insert(out.end(), more.begin(), more.end());
    }
    return out;
}
inline std::vector<std::filesystem::path> containers(const std::filesystem::path& folder) {
    std::vector<std::pair<long, std::filesystem::path>> list;
    for (auto& in : pakFolders(folder)) for (auto& x : std::filesystem::directory_iterator(in)) if (x.path().extension() == ".utoc") list.push_back({patchNumber(x.path()), x.path()});
    std::sort(list.begin(), list.end());
    std::vector<std::filesystem::path> out;
    for (auto& x : list) out.push_back(x.second);
    return out;
}

// The list of a library. Each shader is a piece of a group, and groups are compressed as a whole.
struct IoLib {
    struct Code { uint8_t stage; uint32_t group, at, size; };
    struct Group { std::string id; uint32_t first, count, plain, size, kind = 0; };  // kind: 1 = its shaders are incomplete (a table of the game has the rest)
    uint32_t version = 0;
    std::vector<std::string> hashes;
    std::vector<Code> shaders;
    std::vector<Group> groups;
    std::vector<std::pair<uint32_t, uint32_t>> maps;  // pieces of `index`
    std::vector<uint32_t> index;

    void open(const Bytes& b) {
        try { open(b, 20); } catch (std::runtime_error&) { *this = IoLib(); open(b, 8); }  // 5.8 and later
    }
    void open(const Bytes& b, unsigned width) {
        Reader r(b.data(), b.size());
        version = r.get<uint32_t>();
        auto many = [&](uint64_t width) { uint32_t n = r.get<uint32_t>(); r.need(n * width); return n; };
        uint32_t mapCount = many(width);
        r.skip((uint64_t)width * mapCount);
        for (uint32_t n = many(width); n--; r.skip(width)) hashes.emplace_back((const char*)r.d + r.at, width);
        for (uint32_t n = many(12); n--; r.skip(12)) groups.push_back({std::string((const char*)r.d + r.at, 12), 0, 0, 0, 0});
        for (uint32_t n = many(8); n--;) { uint32_t a = r.get<uint32_t>(); maps.push_back({a, r.get<uint32_t>()}); }
        for (uint32_t n = many(8); n--;) {
            uint64_t v = r.get<uint64_t>();
            shaders.push_back({(uint8_t)(v & 15), (uint32_t)(v >> 4 & 0x3fffffff), (uint32_t)(v >> 34), 0});
        }
        const bool wide = version >= 3;  // Unreal 6: one more number per group (Fortnite 44.10)
        uint32_t n = many(wide ? 20 : 16);
        if (n != groups.size() || shaders.size() != hashes.size() || maps.size() != mapCount) throw std::runtime_error("unknown shader library format");
        for (Group& g : groups) { g.first = r.get<uint32_t>(); g.count = r.get<uint32_t>(); g.plain = r.get<uint32_t>(); g.size = r.get<uint32_t>(); if (wide) g.kind = r.get<uint32_t>(); }
        for (uint32_t k = many(4); k--;) index.push_back(r.get<uint32_t>());
        for (auto& m : maps) if ((uint64_t)m.first + m.second > index.size()) throw std::runtime_error("bad shader map");
        for (uint32_t s : index) if (s >= shaders.size()) throw std::runtime_error("bad shader index");
        for (size_t i = 0; i < groups.size(); i++) {
            const Group& g = groups[i];
            if ((uint64_t)g.first + g.count > index.size()) throw std::runtime_error("bad shader group");
            for (uint32_t k = 0; k < g.count; k++) {
                Code& c = shaders[index[g.first + k]];
                uint32_t end = k + 1 < g.count ? shaders[index[g.first + k + 1]].at : g.plain;
                if (c.group != i || end < c.at || end > g.plain) throw std::runtime_error("bad shader group");
                c.size = end - c.at;
            }
        }
    }
};
}  // namespace unreal
