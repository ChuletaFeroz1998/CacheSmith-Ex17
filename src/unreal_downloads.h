// What a game with Unreal's "on demand" content (Fortnite) has downloaded while playing. The lists of what there is to
// download are next to its files (.uondemandtoc, not encrypted); what is already here, in Saved\PersistentDownloadDir:
// a journal ("cas.jrn", and "cas.snp" once it is summed up) says in which block file each piece is, by its hash.
// Read-only, and nothing is downloaded.
#pragma once
#include <memory>
#include <unordered_map>
#include "unreal_toc.h"

namespace unreal {
struct Downloads {
    typedef std::unordered_map<std::string, uint64_t> Places;  // 12-byte hash -> block << 32 | position
    static Bytes whole(const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f) throw std::runtime_error("cannot be opened");
        std::error_code ec;
        const uint64_t n = std::filesystem::file_size(p, ec);
        if (ec || n > 512u << 20) throw std::runtime_error("too big");
        Bytes b((size_t)n);
        f.read((char*)b.data(), (std::streamsize)n);
        if ((uint64_t)f.gcount() != n) throw std::runtime_error("cannot be read");
        return b;
    }
    // Version 6 on (Unreal 5.9); 11 in Fortnite 44.10, with 12 bytes per block and 16 more at the end of each state.
    static bool summary(const Bytes& b, unsigned block, unsigned tail, Places& out) {
        try {
            Reader r(b.data(), b.size());
            r.skip(32);
            const uint32_t states = r.get<uint32_t>();
            if (states > 16) return false;
            for (uint32_t s = 0; s < states; s++) {
                std::vector<std::pair<std::string, uint64_t>> found;
                r.skip((uint64_t)r.get<uint32_t>() * block);
                const uint32_t n = r.get<uint32_t>();
                r.need(20ull * n);
                for (uint32_t i = 0; i < n; i++) {
                    std::string hash((const char*)r.d + r.at, 12);
                    r.skip(12);
                    const uint64_t in = r.get<uint32_t>();
                    found.push_back({hash, in << 32 | r.get<uint32_t>()});
                }
                r.skip(14ull * r.get<uint32_t>());
                r.skip(4);
                if (r.get<uint8_t>() == 0) for (auto& x : found) out[x.first] = x.second;  // 0: the general one
                r.skip(tail);
            }
            return r.n - r.at == 16 && !memcmp(r.d + r.at, "+SNAPSHOTFOOTER+", 16);
        } catch (std::runtime_error&) { return false; }
    }
    static Places places(const std::filesystem::path& cache) {
        Places out;
        std::error_code ec;
        if (std::filesystem::exists(cache / "cas.snp", ec)) {
            // What each version keeps besides the places is not all known: the way that ends exactly at the mark is the right one.
            const Bytes b = whole(cache / "cas.snp");
            if (b.size() < 48 || memcmp(b.data(), "+SNAPSHOTHEADER+", 16)) throw std::runtime_error("cas.snp: unknown format");
            bool good = false;
            for (unsigned way = 0; way < 6 && !good; way++) { out.clear(); good = summary(b, way % 2 ? 20 : 12, 8 * (way / 2 ^ 2), out); }
            if (!good) { out.clear(); throw std::runtime_error("cas.snp: unknown format, version " + std::to_string(dxbc::u32(&b[16]))); }
        }
        const Bytes b = whole(cache / "cas.jrn");
        if (b.size() < 32 || memcmp(b.data(), "CASJOURNALHEADER", 16)) throw std::runtime_error("cas.jrn: unknown format");
        for (size_t at = 32; at + 24 <= b.size(); at += 24) {
            const uint8_t* e = &b[at];
            if (!memcmp(e, "CASJOURNALFOOTER", 16)) { at -= 8; continue; }  // 16 bytes; more may come after it
            if (e[1]) continue;
            if (e[0] == 1) out[std::string((const char*)e + 12, 12)] = (uint64_t)dxbc::u32(e + 4) << 32 | dxbc::u32(e + 8);
            else if (e[0] == 3) {  // a block that is no longer there
                const uint32_t gone = dxbc::u32(e + 4);
                for (auto it = out.begin(); it != out.end();) it->second >> 32 == gone ? it = out.erase(it) : ++it;
            }
        }
        return out;
    }

    // The groups of shaders of one list that are here and `known` does not have, as a container. `total`: all in the list.
    template <class Known> static std::unique_ptr<Toc> open(const std::filesystem::path& list, const std::filesystem::path& cache, const Places& here, Known known, unsigned& total) {
        const Bytes b = whole(list);
        Reader r(b.data(), b.size());
        r.need(128);
        if (memcmp(b.data(), "UE ON-DEMAND TOC", 16) || b[16] != 1 || b[17] || b[18] != 2 || b[19]) throw std::runtime_error("unknown format");
        const uint32_t names = dxbc::u32(&b[72]), containers = dxbc::u32(&b[76]);
        const uint64_t base = 128 + (uint64_t)names + 128ull * containers;
        r.skip(base);
        std::unique_ptr<Toc> t(new Toc);
        t->path = list;
        t->fetched = true;
        t->blockSize = 65536;
        t->partSize = 1ull << 32;
        t->methods = {"Oodle"};
        const uint32_t format = dxbc::u32(&b[64]), formatSize = dxbc::u32(&b[68]);
        if ((uint64_t)format + formatSize > names || (formatSize && std::string((const char*)&b[128 + format], formatSize) != "Oodle")) throw std::runtime_error("compressed in a way that is not supported");
        std::unordered_map<uint32_t, uint32_t> files;
        for (uint32_t c = 0; c < containers; c++) {
            const uint8_t* e = &b[128 + names + 128 * (size_t)c];
            const uint32_t chunks = dxbc::u32(e + 44), blockCount = dxbc::u32(e + 48), blockSize = dxbc::u32(e + 52), flags = dxbc::u32(e + 88), parts = dxbc::u32(e + 92);
            if (flags & 2 || blockSize != t->blockSize) continue;  // encrypted
            Reader q(b.data(), b.size());
            q.skip(base + dxbc::u32(e + 36) + 24ull * parts);
            const uint8_t* ids = q.d + q.at; q.skip(12ull * chunks);
            const uint8_t* entries = q.d + q.at; q.skip(36ull * chunks);
            const uint8_t* sizes = q.d + q.at; q.skip(4ull * blockCount);
            for (uint32_t i = 0; i < chunks; i++) {
                if (ids[12 * (size_t)i + 11] != Toc::GROUP) continue;
                total++;
                const uint8_t* x = entries + 36 * (size_t)i;
                auto it = here.find(std::string((const char*)x, 12));
                std::string id((const char*)ids + 12 * (size_t)i, 12);
                if (it == here.end() || known(id)) continue;
                const uint32_t raw = dxbc::u32(x + 20), encoded = dxbc::u32(x + 24), info = dxbc::u32(x + 28), more = dxbc::u32(x + 32);
                const uint32_t first = info & 0x7fffffff, count = info >> 31 ? more : 1;
                if (!raw || count != (raw + (uint64_t)blockSize - 1) / blockSize || (info >> 31 && (uint64_t)first + count > blockCount)) continue;
                auto file = files.emplace((uint32_t)(it->second >> 32), (uint32_t)t->parts.size());
                if (file.second) {
                    char n[16];
                    snprintf(n, sizeof n, "%08x.ucas", file.first->first);
                    t->parts.push_back(cache / "blocks" / n);
                }
                const uint64_t at = (uint64_t)file.first->second << 32 | (uint32_t)it->second;
                std::vector<Toc::Block> mine;
                uint64_t pos = 0;
                for (uint32_t k = 0; k < count; k++) {
                    const uint32_t size = info >> 31 ? dxbc::u32(sizes + 4 * (size_t)(first + k)) : first, plain = std::min(blockSize, raw - k * blockSize);
                    mine.push_back({at + pos, size, plain, (uint8_t)(size < plain)});
                    pos += ((uint64_t)size + 15) & ~15ull;
                }
                if (pos > (((uint64_t)encoded + 15) & ~15ull) || (uint32_t)it->second + pos > 1ull << 32) continue;
                Toc::Chunk chunk{};
                chunk.id = id; chunk.at = (uint64_t)t->blocks.size() * blockSize; chunk.size = raw;
                t->chunks.push_back(chunk);
                t->blocks.insert(t->blocks.end(), mine.begin(), mine.end());
            }
        }
        t->open_.resize(t->parts.size());
        return t;
    }
};
}  // namespace unreal
