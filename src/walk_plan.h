// PUBG: BATTLEGROUNDS (Unreal 4.16, changed by its studio), DirectX 11. The list of files at the end of each .pak is encrypted, and
// stays so: it is not needed. The files themselves are not (except its settings, which are skipped), and before each one there is
// again what it takes to read it: sizes, compression and pieces. So they are read one after another, without their names. Between
// two there can be zeros up to the next 2048. Method 0x10 is Oodle. In every file, a shader is [u32 size][zlib]: unpacked, the
// engine's own table, the DXBC, and what the engine adds after it. In DirectX 11 each one is compiled alone. Only reads files.
#pragma once
#include "dxbc.h"
#include "inflate.h"
#include "oodle.h"
#include "tank_plan.h"
#include <atomic>
#include <mutex>
#include <string_view>
#include <thread>

namespace walk {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
inline uint64_t u64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

struct Pak {
    tank::Data file;
    uint64_t end = 0;  // where the files stop and the list begins
    Bytes window;
    uint64_t start = 0;
    bool open(const fs::path& p) {
        Bytes b;
        if (!file.open(p) || file.size < 44 || !file.read(file.size - 44, 44, b) || dxbc::u32(&b[0]) != 0x5a6f12e1) return false;
        end = u64(&b[8]);
        return end <= file.size;
    }
    const uint8_t* see(uint64_t at, uint64_t n) {  // null past the end
        if (at > file.size || n > file.size - at || n > 1u << 30) return nullptr;
        if (at < start || at + n > start + window.size()) {
            start = at;
            if (!file.read(at, (uint32_t)std::min<uint64_t>(file.size - at, std::max<uint64_t>(n, 4u << 20)), window)) { window.clear(); return nullptr; }
        }
        return &window[(size_t)(at - start)];
    }
};
struct Entry { uint64_t at, data, size, plain; uint32_t method, block; bool shut; std::vector<std::pair<uint64_t, uint64_t>> pieces; };
inline bool entry(Pak& p, uint64_t at, Entry& e) {
    const uint8_t* b = at + 53 <= p.end ? p.see(at, 53) : nullptr;
    static const uint8_t none[20] = {};
    static const uint8_t empty[20] = {0xda, 0x39, 0xa3, 0xee, 0x5e, 0x6b, 0x4b, 0x0d, 0x32, 0x55, 0xbf, 0xef, 0x95, 0x60, 0x18, 0x90, 0xaf, 0xd8, 0x07, 0x09};  // SHA-1 of nothing
    if (!b || u64(b) || !memcmp(b + 28, none, 20) || (!u64(b + 16) && (u64(b + 8) || memcmp(b + 28, empty, 20)))) return false;
    e.at = at;
    e.size = u64(b + 8);
    e.plain = u64(b + 16);
    e.method = dxbc::u32(b + 24);
    e.pieces.clear();
    if (e.size > p.end - at || (e.method != 0 && e.method != 1 && e.method != 16)) return false;
    uint64_t q = at + 48;
    if (e.method) {
        const uint32_t n = dxbc::u32(b + 48);
        q += 4;
        if (!n || n > 1u << 20 || !(b = p.see(q, 16ull * n + 5))) return false;
        const uint64_t head = 52 + 16ull * n + 5, from = u64(b) == head ? at : 0;  // counted from the file or from the .pak
        if (u64(b) != head && u64(b) != at + head) return false;
        for (uint32_t i = 0; i < n; i++) e.pieces.push_back({from + u64(b + 16 * i), from + u64(b + 16 * i + 8)});
        b += 16 * n;
        q += 16ull * n;
    } else if (e.size != e.plain) return false;
    else b += 48;
    if (*b > 1) return false;
    e.shut = *b != 0;
    e.block = dxbc::u32(b + 1);
    e.data = q + 5;
    return (e.shut ? (e.size + 15) & ~15ull : e.size) <= p.end - e.data;
}
inline bool whole(Pak& p, const Entry& e, Bytes& out) {
    const uint8_t* b = p.see(e.data, e.size);
    if (!b) return false;
    if (!e.method) { out.assign(b, b + e.size); return true; }
    out.resize((size_t)e.plain);
    uint64_t done = 0;
    for (auto& x : e.pieces) {
        if (x.first < e.data || x.second < x.first || x.second > e.data + e.size) return false;
        const uint8_t* c = b + (x.first - e.data);
        const size_t n = (size_t)(x.second - x.first), want = (size_t)std::min<uint64_t>(e.block ? e.block : e.plain, e.plain - done);
        if (!want) return false;
        if (n == want) memcpy(&out[(size_t)done], c, n);
        else {
            bool good = false;
            try { good = e.method == 1 ? zlib::unpack(c, n, &out[(size_t)done], want) : oodle::unpack(c, n, &out[(size_t)done], want); } catch (std::exception&) {}
            if (!good) return false;
        }
        done += want;
    }
    return done == e.plain;
}

// Every shader, one after another in `pack`, still compressed: see worker::entry.
inline unreal::Plan pack11(const fs::path& folder, const fs::path& pack, const fs::path& work, const unreal::Progress& progress) {
    unreal::Plan result;
    struct Source { fs::path path; uint64_t size; };
    struct Found { std::string name; unsigned files = 0, shaders = 0, fresh = 0; uint64_t size = 0; double seconds = 0; };
    std::vector<Source> paks;
    std::error_code ec;
    uint64_t total = 0;
    for (auto& x : fs::directory_iterator(folder, ec)) if (x.path().extension() == L".pak") { paks.push_back({x.path(), (uint64_t)x.file_size(ec)}); total += paks.back().size; }
    std::sort(paks.begin(), paks.end(), [](const Source& a, const Source& b) { return a.size > b.size; });
    if (paks.empty()) { result.error = "Its .pak files are not there"; return result; }
    std::ofstream out(pack, std::ios::binary);
    if (!out) { result.error = "Cannot write to the work folder"; return result; }
    std::mutex m;
    std::set<std::pair<uint64_t, uint64_t>> same;  // compressed ones already seen
    std::set<std::array<uint8_t, 16>> seen;
    std::vector<Found> report;
    std::map<std::string, unsigned> kinds;
    unsigned files = 0, shut = 0, damaged = 0, large = 0, lost = 0, shaders = 0, unknown = 0, notOpened = 0, stages[6] = {};
    uint64_t packed = 0, plainAll = 0;
    std::atomic<size_t> next{0};
    std::atomic<uint64_t> done{0};
    std::atomic<bool> stop{false};
    std::atomic<unsigned> running{0};
    auto one = [&](const Source& source) {
        Pak p;
        Found here;
        here.name = source.path.filename().string();
        here.size = source.size;
        const ULONGLONG began = GetTickCount64();
        if (!p.open(source.path)) { std::lock_guard<std::mutex> g(m); notOpened++; done += source.size; return; }
        Entry e;
        Bytes d, x;
        unsigned locked = 0, bad = 0, big = 0, gone = 0, all = 0;
        uint64_t told = 0;
        for (uint64_t at = 0; at < p.end && !stop;) {
            done += at - told;
            told = at;
            if (!entry(p, at, e)) {  // zeros up to the next 2048
                const uint64_t to = std::min(p.end, (at / 2048 + 1) * 2048);
                const uint8_t* b = p.see(at, to - at);
                if (!b) { bad++; break; }
                gone += std::any_of(b, b + (to - at), [](uint8_t c) { return c != 0; });
                at = to;
                continue;
            }
            at = e.data + (e.shut ? (e.size + 15) & ~15ull : e.size);
            all++;
            if (!e.size || !e.plain) continue;  // empty
            if (e.shut) { locked++; continue; }
            if (e.plain > 1u << 30 || e.size > 1u << 30) { big++; continue; }
            if (!whole(p, e, d)) { bad++; continue; }
            unsigned count = 0;
            for (size_t i = 4; i + 32 < d.size(); i++) {
                const uint8_t* q = (const uint8_t*)memchr(&d[i], 0x78, d.size() - 32 - i);
                if (!q) break;
                i = q - d.data();
                if (q[1] != 0x9c) continue;
                const uint32_t size = dxbc::u32(q - 4);
                if (size < 32 || size > d.size() - i) continue;
                size_t end = 0;
                uint8_t first[64];
                const uint64_t sum = std::hash<std::string_view>()(std::string_view((const char*)q, size));
                const std::pair<uint64_t, uint64_t> mark{sum, (uint64_t)size << 32 | dxbc::u32(q + size - 4)};
                { std::lock_guard<std::mutex> g(m); if (same.count(mark)) { count++; i += size - 1; continue; } }
                if (!zlib::raw(q + 2, size - 2, first, sizeof first, true) || !zlib::open(q + 2, size - 2, x, 64u << 20, end) || end + 6 != size) continue;
                size_t at11 = 0;
                static const char word[] = "DXBC";
                auto w = std::search(x.begin(), x.end(), word, word + 4);
                const bool code = w != x.end();
                if (code) at11 = w - x.begin();
                const uint32_t left = (uint32_t)(x.size() - at11), n = code && left > 32 ? dxbc::u32(&x[at11 + 24]) : 0;
                const int s = n > 32 && n <= left ? dxbc::stage(&x[at11], n) : -1;
                if (s < 0 && !code) continue;  // something else compressed the same way
                std::lock_guard<std::mutex> g(m);
                same.insert(mark);
                count++;
                i += size - 1;
                if (s < 0) { unknown++; continue; }
                std::array<uint8_t, 16> digest;
                memcpy(digest.data(), &x[at11 + 4], 16);
                if (!seen.insert(digest).second) continue;
                here.fresh++;
                stages[s]++;
                packed += size;
                plainAll += x.size();
                const uint32_t v[2] = {(size - 6 + 4) | 0x80000000u, (uint32_t)x.size()};
                out.write((const char*)v, 8);
                out.write((const char*)q + 2, size - 6);
            }
            here.files += count != 0;
            here.shaders += count;
        }
        done += source.size - told;
        here.seconds = (GetTickCount64() - began) / 1000.0;
        std::lock_guard<std::mutex> g(m);
        files += all;
        shut += locked;
        damaged += bad;
        large += big;
        lost += gone;
        shaders += here.shaders;
        report.push_back(here);
    };
    std::vector<std::thread> threads;
    const unsigned many = std::max(2u, std::min(16u, std::thread::hardware_concurrency()));
    running = many;
    for (unsigned i = 0; i < many; i++) threads.emplace_back([&] {
        for (size_t k; !stop && (k = next++) < paks.size();) {
            try { one(paks[k]); } catch (std::exception&) { std::lock_guard<std::mutex> g(m); notOpened++; }
        }
        running--;
    });
    try {
        while (running) { progress((unsigned)(std::min<uint64_t>(done, total) >> 20), (unsigned)(total >> 20)); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    } catch (...) { stop = true; for (auto& t : threads) t.join(); throw; }
    for (auto& t : threads) t.join();
    out.close();
    if (!out) { result.error = "Could not write the shaders: is the disk full?"; return result; }
    for (unsigned s : stages) result.shaders += s;
    std::sort(report.begin(), report.end(), [](const Found& a, const Found& b) { return a.fresh != b.fresh ? a.fresh > b.fresh : a.name < b.name; });
    std::ofstream r(work / "plan.txt", std::ios::binary);
    r << "PUBG, DirectX 11\n" << paks.size() << " packages (" << notOpened << " not opened), " << files << " files; " << shut << " encrypted ones left alone, " << damaged << " not read, " << large << " too large, " << lost << " gaps not understood\n"
      << shaders << " shaders: " << result.shaders << " different, " << unknown << " unknown\n" << (packed >> 20) << " MB compressed, " << (plainAll >> 20) << " MB unpacked\n\npixel " << stages[0] << "\nvertex " << stages[1]
      << "\ngeometry " << stages[2] << "\nhull " << stages[3] << "\ndomain " << stages[4] << "\ncompute " << stages[5] << "\n\nseconds       MB  files with shaders  shaders  new here  package\n";
    char line[120];
    for (auto& x : report) { snprintf(line, sizeof line, "%7.1f %8.1f %19u %8u %9u  ", x.seconds, x.size / 1048576.0, x.files, x.shaders, x.fresh); r << line << x.name << "\n"; }
    if (!result.shaders) result.error = "No readable DirectX 11 shaders in its files";
    return result;
}
}  // namespace walk
