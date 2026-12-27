// Overwatch (Blizzard's own engine), as installed by Steam, DirectX 11. Its files are inside data\data.CCC.AAA, Blizzard's format
// TACT without its usual index: data.000.000 lists every file by a key of 16 bytes, and the key itself says where it is (9 of
// checksum, then which data file, chunk and archive, and 5 of position). Each file is a "BLTE": pieces stored (N), with zlib (Z)
// or encrypted (E). What names each file is encrypted apart, and so are some files: neither is touched. It is not needed: in
// DirectX 11 every shader is compiled alone, and a file with one is known by how it begins: 8 bytes FF; at 0x70 where its code
// is, at 0x84 its size and at 0x88 the size unpacked; the code is gzip.
// Small ones are inside other files, with other things: see bundle().
// OWLib (github.com/overtools/OWLib, MIT) describes the same kind of file, "ShaderCode, 087". No code from it here. Only reads files.
#pragma once
#include "dxbc.h"
#include "inflate.h"
#include "unreal_plan.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace tank {
namespace fs = std::filesystem;
typedef std::vector<uint8_t> Bytes;
inline uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
inline uint64_t be40(const uint8_t* p) { return (uint64_t)p[0] << 32 | be32(p + 1); }

struct Data {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t size = 0;
    ~Data() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool open(const fs::path& p) {
        h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER s;
        if (h == INVALID_HANDLE_VALUE || !GetFileSizeEx(h, &s)) return false;
        size = (uint64_t)s.QuadPart;
        return true;
    }
    bool read(uint64_t at, uint32_t n, Bytes& out) const {  // from any thread
        if (at > size || n > size - at) return false;
        out.resize(n);
        for (uint32_t got = 0; got < n;) {
            OVERLAPPED o = {};
            o.Offset = (DWORD)(at + got);
            o.OffsetHigh = (DWORD)((at + got) >> 32);
            DWORD k = 0;
            if (!ReadFile(h, out.data() + got, n - got, &k, &o) || !k) return false;
            got += k;
        }
        return true;
    }
};

enum Result { GOOD, LOCKED, DAMAGED };
inline Result blte(const Bytes& b, Bytes& out) {
    out.clear();
    if (b.size() < 9 || memcmp(b.data(), "BLTE", 4)) return DAMAGED;
    const uint32_t head = be32(&b[4]);
    std::vector<std::pair<uint32_t, uint32_t>> pieces;
    size_t at = 8;
    if (head) {
        if (head > b.size() || head < 12) return DAMAGED;
        const uint32_t n = be32(&b[8]) & 0xffffff;
        if (12 + 24ull * n > head) return DAMAGED;
        for (uint32_t i = 0; i < n; i++) pieces.push_back({be32(&b[12 + 24 * i]), be32(&b[16 + 24 * i])});
        at = head;
    } else pieces.push_back({(uint32_t)b.size() - 8, 0});
    for (auto& x : pieces) {
        if (!x.first || x.first > b.size() - at) return DAMAGED;
        const uint8_t* p = &b[at];
        if (*p == 'N') out.insert(out.end(), p + 1, p + x.first);
        else if (*p == 'Z') {
            if (!head) {  // in one piece without a table: the size unpacked is not said
                Bytes room;
                size_t end = 0;
                if (x.first < 4 || !zlib::open(p + 3, x.first - 3, room, 256u << 20, end)) return DAMAGED;
                out.swap(room);
                return GOOD;
            }
            if (!x.second || x.second > 256u << 20) return DAMAGED;
            const size_t was = out.size();
            out.resize(was + x.second);
            if (!zlib::unpack(p + 1, x.first - 1, &out[was], x.second)) return DAMAGED;
        } else return *p == 'E' ? LOCKED : DAMAGED;
        at += x.first;
    }
    return GOOD;
}
struct Item { uint64_t at; uint32_t size; const Data* from; };
// One file, of which only the pieces asked for are read.
struct Blob {
    struct Piece { uint64_t at; uint32_t in; uint64_t from; uint32_t out; };
    const Item* it = nullptr;
    Bytes b, raw, plain;
    std::vector<Piece> pieces;
    uint64_t total = 0;  // 0: in one piece that does not say its size
    size_t held = (size_t)-1;
    bool start(const Item& item) {
        it = &item;
        pieces.clear();
        total = 0;
        held = (size_t)-1;
        if (!item.from->read(item.at, std::min<uint32_t>(item.size, 4096), b) || b.size() < 9 || memcmp(b.data(), "BLTE", 4)) return false;
        const uint32_t head = be32(&b[4]);
        if (!head) { pieces.push_back({8, item.size - 8, 0, 0}); return true; }
        if (head < 12 || head > item.size || head > 64u << 20) return false;
        if (head + 512 > b.size() && b.size() < item.size && !item.from->read(item.at, std::min(item.size, head + 4096), b)) return false;
        const uint32_t n = be32(&b[8]) & 0xffffff;
        if (!n || 12 + 24ull * n > head) return false;
        uint64_t at = head;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t in = be32(&b[12 + 24 * i]), out = be32(&b[16 + 24 * i]);
            if (!in || in > item.size - at) return false;
            pieces.push_back({at, in, total, out});
            at += in;
            total += out;
        }
        return true;
    }
    bool begins(uint8_t* out, uint32_t n) const {  // the first bytes, with nothing more read. False if they do not show
        const size_t at = (size_t)pieces[0].at;
        if (at + 4 > b.size()) return false;
        const size_t left = std::min<size_t>(b.size() - at, pieces[0].in);
        if (b[at] == 'N') { if (left < 1ull + n) return false; memcpy(out, &b[at + 1], n); return true; }
        return b[at] == 'Z' && left > 4 && zlib::raw(&b[at + 3], left - 3, out, n, true);
    }
    Result load(size_t k) {
        if (k == held) return GOOD;
        held = (size_t)-1;
        const Piece& p = pieces[k];
        if (p.out > 256u << 20 || !it->from->read(it->at + p.at, p.in, raw)) return DAMAGED;
        if (raw[0] == 'N') plain.assign(raw.begin() + 1, raw.end());
        else if (raw[0] == 'Z' && total) {
            plain.resize(p.out);
            if (!p.out || !zlib::unpack(&raw[1], p.in - 1, plain.data(), p.out)) return DAMAGED;
        } else if (raw[0] == 'Z') {
            size_t end = 0;
            plain.clear();
            if (p.in < 4 || !zlib::open(&raw[3], p.in - 3, plain, 256u << 20, end)) return DAMAGED;
        } else return raw[0] == 'E' ? LOCKED : DAMAGED;
        if (total && plain.size() != p.out) return DAMAGED;
        held = k;
        return GOOD;
    }
    Result size(uint64_t& n) {
        if (!total) {
            const Result x = load(0);
            if (x != GOOD) return x;
            pieces[0].out = (uint32_t)plain.size();
        }
        n = total ? total : plain.size();
        return GOOD;
    }
    Result range(uint64_t from, uint64_t n, Bytes& out) {
        uint64_t all = 0;
        const Result x = size(all);
        if (x != GOOD) return x;
        out.clear();
        if (from > all || n > all - from) return DAMAGED;
        size_t k = (size_t)(std::upper_bound(pieces.begin(), pieces.end(), from, [](uint64_t v, const Piece& p) { return v < p.from; }) - pieces.begin()) - 1;
        for (; out.size() < n; k++) {
            const Result y = load(k);
            if (y != GOOD) return y;
            const size_t at = (size_t)(from + out.size() - pieces[k].from), take = (size_t)std::min<uint64_t>(n - out.size(), plain.size() - at);
            out.insert(out.end(), plain.begin() + at, plain.begin() + at + take);
        }
        return GOOD;
    }
};
// Small files are kept many together in one: u32 how many, u8 bytes of each position, and for each its name (u64, whose bits 48 to
// 59 are its type; 0x610 is a shader's code) and position. One of 13 bytes and more: how many bytes that list takes, or 0.
inline uint64_t bundle(const uint8_t* h) {
    const uint32_t n = dxbc::u32(h), k = h[4];
    if (!n || n > 1u << 22 || !k || k > 4) return 0;
    uint64_t first = 0;
    for (uint32_t i = 0; i < k; i++) first |= (uint64_t)h[13 + i] << 8 * i;
    return first == 5 + (uint64_t)n * (8 + k) ? first : 0;
}
struct Install {
    std::map<std::pair<int, int>, Data> files;
    std::vector<Item> items;
    unsigned locked = 0;
    std::string error;
    void open(const fs::path& dir) {
        std::error_code ec;
        for (auto& x : fs::directory_iterator(dir, ec)) {
            int c, a;
            if (swscanf(x.path().filename().c_str(), L"data.%d.%d", &c, &a) == 2) files[{c, a}].open(x.path());
        }
        auto first = files.find({0, 0});
        Bytes b, e;
        if (first == files.end() || !first->second.size) { error = "data.000.000 is not there"; return; }
        if (first->second.size > 1u << 30 || !first->second.read(0, (uint32_t)first->second.size, b) || blte(b, e) != GOOD || e.size() < 22 || memcmp(e.data(), "EN", 2)) { error = "Its list of files is in an unknown format"; return; }
        b = Bytes();
        const uint32_t cp = (e[5] << 8 | e[6]) * 1024u, ep = (e[7] << 8 | e[8]) * 1024u, cc = be32(&e[9]), ec2 = be32(&e[13]), es = be32(&e[18]);
        if (!ep || 22ull + es + 32ull * cc + (uint64_t)cp * cc + 32ull * ec2 + (uint64_t)ep * ec2 > e.size()) { error = "Its list of files is in an unknown format"; return; }
        std::vector<bool> shut(1);  // by kind of storage: those that say "e:" are encrypted
        std::string word;
        for (uint32_t i = 0; i < es; i++) {
            if (e[22 + i]) { word += (char)e[22 + i]; continue; }
            shut.back() = word.find("e:") != std::string::npos;
            shut.push_back(false);
            word.clear();
        }
        size_t at = 22 + (size_t)es + 32ull * cc + (size_t)cp * cc + 32ull * ec2;
        for (uint32_t p = 0; p < ec2; p++, at += ep) for (uint32_t i = 0; i + 25 <= ep; i += 25) {
            const uint8_t* q = &e[at + i];
            const uint32_t s = be32(q + 16);
            if (s == 0xffffffff) break;
            const uint64_t size = be40(q + 20);
            auto from = files.find({q[9], q[10]});
            if (from == files.end() || size < 0x100 || size > 1u << 31) continue;  // not installed
            if (s < shut.size() && shut[s]) { locked++; continue; }
            items.push_back({be40(q + 11), (uint32_t)size, &from->second});
        }
        std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) { return x.from != y.from ? x.from < y.from : x.at < y.at; });
    }
};

// Every shader of DirectX 11, one after another in `pack`, still compressed: see worker::entry.
inline unreal::Plan pack11(const fs::path& game, const fs::path& pack, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    Install in;
    progress(0, 1);
    in.open(game / "data");
    if (!in.error.empty()) { result.error = in.error; return result; }
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::mutex m;
    std::set<std::array<uint8_t, 16>> seen;
    std::map<std::string, unsigned> heads;
    unsigned files = 0, bundles = 0, withCode = 0, inside = 0, shut = 0, fresh = 0, twice = 0, other = 0, damaged = 0, dx12 = 0, stages[6] = {};
    uint64_t packed = 0, plainAll = 0;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    auto shader = [&](const Bytes& d, Bytes& x, bool bundled) {
        uint64_t at;
        memcpy(&at, &d[0x70], 8);
        uint32_t size = dxbc::u32(&d[0x84]), plain = dxbc::u32(&d[0x88]);
        char head[80];
        snprintf(head, sizeof head, "%08x %08x %04x", dxbc::u32(&d[8]), dxbc::u32(&d[12]), dxbc::u32(&d[0x30]) & 0xffff);
        bool good = at >= 0x90 && at <= d.size() && size > 18 && size <= d.size() - at && plain > 32 && plain <= 64u << 20 && d[at] == 0x1f && d[at + 1] == 0x8b && d[at + 2] == 8 && !d[at + 3];
        if (good) { x.resize(plain); good = zlib::raw(&d[at + 10], size - 10, x.data(), plain); }
        // Those of DirectX 12 have 0x38 bytes of the engine's own before the "DXBC".
        const bool wrapped = good && plain > 0x58 && memcmp(x.data(), "DXBC", 4) && !memcmp(&x[0x38], "DXBC", 4);
        good = good && !memcmp(x.data(), "DXBC", 4) && dxbc::u32(&x[24]) <= plain;
        bool searched = false;
        if (!good && !wrapped) for (size_t i = 8; !good && i + 18 < d.size() && i < 65536; i++) {  // a header of another kind: look for the gzip
            if (d[i] != 0x1f || d[i + 1] != 0x8b || d[i + 2] != 8 || d[i + 3]) continue;
            size_t end = 0;
            if (!zlib::open(&d[i + 10], d.size() - i - 10, x, 64u << 20, end) || x.size() <= 32 || memcmp(x.data(), "DXBC", 4) || dxbc::u32(&x[24]) > x.size()) continue;
            good = searched = true;
            at = i;
            size = (uint32_t)std::min<size_t>(end + 10, d.size() - i);
            plain = (uint32_t)x.size();
        }
        uint32_t n = 0;
        const int s = good ? dxbc::stage(x.data(), plain) : -1;
        const bool twelve = wrapped || (good && s < 0 && dxbc::chunk(x.data(), plain, "DXIL", &n));
        std::lock_guard<std::mutex> g(m);
        files++;
        if (bundled) inside++;
        heads[std::string(head) + (s >= 0 ? " DirectX 11, kind " + std::to_string(s) : twelve ? " DirectX 12" : " unknown") + (searched ? ", found by searching" : "")]++;
        if (twelve) { dx12++; return; }
        if (s < 0) { if (++other <= 3) { std::ofstream f(work / ("unknown_" + std::to_string(other) + ".bin"), std::ios::binary); f.write((const char*)d.data(), (std::streamsize)d.size()); } return; }
        std::array<uint8_t, 16> digest;
        memcpy(digest.data(), &x[4], 16);
        if (!seen.insert(digest).second) { twice++; return; }
        stages[s]++;
        if (bundled) fresh++;
        packed += size;
        plainAll += plain;
        const uint32_t entry[2] = {(size - 10 + 4) | 0x80000000u, plain};
        out.write((const char*)entry, 8);
        out.write((const char*)&d[at + 10], size - 10);
    };
    auto work1 = [&] {
        Bytes d, x, list;
        Blob file;
        auto bad = [&](Result why) { std::lock_guard<std::mutex> g(m); (why == LOCKED ? shut : damaged)++; };
        for (size_t k; !stop && (k = next.fetch_add(64)) < in.items.size(); done += 64) for (size_t j = k; j < std::min(k + 64, in.items.size()) && !stop; j++) {
            const Item& it = in.items[j];
            static const uint8_t ones[8] = {255, 255, 255, 255, 255, 255, 255, 255};
            uint8_t head[17];
            if (!file.start(it)) { bad(DAMAGED); continue; }
            if (!file.begins(head, sizeof head)) continue;
            uint64_t size = 0;
            if (!memcmp(head, ones, 8)) {
                Result y = file.size(size);
                if (y == GOOD) y = size < 0x90 || size > 64u << 20 ? DAMAGED : file.range(0, size, d);
                if (y == GOOD) shader(d, x, false); else bad(y);
                continue;
            }
            const uint64_t index = bundle(head);
            if (!index) continue;
            Result y = file.size(size);
            if (y == GOOD && index > size) continue;  // it only looked like one
            if (y == GOOD) y = file.range(0, index, list);
            if (y != GOOD) { bad(y); continue; }
            const uint32_t n = dxbc::u32(&list[0]), w = 8 + list[4];
            auto place = [&](uint32_t i) { uint64_t v = 0; if (i == n) return size; for (uint32_t c = 0; c < w - 8; c++) v |= (uint64_t)list[13 + (size_t)i * w + c] << 8 * c; return v; };
            bool any = false;
            for (uint32_t i = 0; i < n && !stop; i++) {
                const uint8_t* name = &list[5 + (size_t)i * w];
                if (((name[7] << 8 | name[6]) & 0xfff) != 0x610) continue;
                any = true;
                const uint64_t from = place(i), to = place(i + 1);
                y = to < from + 0x90 || to - from > 64u << 20 ? DAMAGED : file.range(from, to - from, d);
                if (y == GOOD) shader(d, x, true); else bad(y);
            }
            std::lock_guard<std::mutex> g(m);
            bundles++;
            withCode += any;
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0, n = std::max(2u, std::min(16u, std::thread::hardware_concurrency())); i < n; i++) threads.emplace_back(work1);
    try {
        while (done < in.items.size()) { progress((unsigned)std::min<size_t>(done, in.items.size()), (unsigned)in.items.size()); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    } catch (...) { stop = true; for (auto& t : threads) t.join(); throw; }
    for (auto& t : threads) t.join();
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }
    for (unsigned s : stages) result.shaders += s;
    std::ofstream r(work / "plan.txt", std::ios::binary);
    r << "Overwatch, DirectX 11\n" << in.items.size() << " files looked at, " << in.locked << " encrypted ones left alone, " << shut << " with encrypted parts, " << damaged << " not read\n"
      << bundles << " with many small files inside, " << withCode << " of them with shaders: " << inside << " shaders, " << fresh << " of them not seen before\n"
      << files << " shaders: " << result.shaders << " different of DirectX 11, " << twice << " repeated, " << dx12 << " of DirectX 12 (not compiled), " << other << " unknown\n"
      << (packed >> 20) << " MB compressed, " << (plainAll >> 20) << " MB unpacked\n\npixel " << stages[0] << "\nvertex " << stages[1] << "\ngeometry " << stages[2] << "\nhull " << stages[3] << "\ndomain " << stages[4]
      << "\ncompute " << stages[5] << "\n\nHow their files begin\n";
    for (auto& x : heads) r << "  " << x.first << ": " << x.second << "\n";
    if (!result.shaders) result.error = "No readable DirectX 11 shaders in its files";
    return result;
}
}  // namespace tank
