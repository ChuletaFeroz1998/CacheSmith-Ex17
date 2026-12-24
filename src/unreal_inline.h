// Unreal 4 games that do not share their shader code (The Ascent, 4.26): there is no library, and every material has its own
// inside, in its .uexp; the engine's are in GlobalShaderCache-*.bin. In both, the code of a group of shaders is
//   [hash 20] [n] n x [hash 20] [n] n x ([size] compressed code [real size] [stage, 1 byte])
// This finds those groups wherever they are and writes them as two libraries like the ones of other games.
// Included by unreal_plan.h.
#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace unreal {
struct Loose {
    struct Code { uint64_t at; uint32_t size, plain; uint8_t stage; };
    struct Part {  // one for the materials and one for the engine's
        std::unordered_map<Hash, uint32_t> id;
        std::vector<Hash> hashes;
        std::vector<Code> codes;
        std::vector<std::vector<uint32_t>> groups;
        std::set<std::vector<uint32_t>> known;
        uint64_t written = 0;
    } part[2];
    size_t files = 0, read = 0, unread = 0, odd = 0, oddShaders = 0;
    uint64_t bytes = 0;
    std::string firstBad, firstOdd;
};

// A whole file of a .pak, in memory.
inline Bytes whole(Pak& p, const Entry& e) {
    if (!e.method) return p.part(e, 0, e.size);
    const std::string how = e.method > p.methods.size() ? "" : lower(p.methods[e.method - 1]);
    if (how != "oodle" && how != "zlib") throw std::runtime_error("compressed in a way that is not supported: " + how);
    Bytes out((size_t)e.plain);
    uint64_t done = 0, stored = 0;
    for (uint32_t n : e.blocks) stored += e.encrypted ? (n + 15) & ~15u : n;
    Bytes all = p.readEntry(e, 0, stored);
    size_t from = 0;
    for (uint32_t n : e.blocks) {
        uint64_t plain = std::min<uint64_t>(e.blockSize ? e.blockSize : e.plain, e.plain - done);
        if (n == plain) memcpy(out.data() + done, &all[from], n);
        else if (!(how == "zlib" ? zlib::unpack(&all[from], n, out.data() + done, (size_t)plain) : oodle::unpack(&all[from], n, out.data() + done, (size_t)plain))) throw std::runtime_error("a block could not be decompressed");
        from += e.encrypted ? (n + 15) & ~15u : n;
        done += plain;
    }
    if (done != e.plain) throw std::runtime_error("truncated file");
    return out;
}

// The groups in a file. Calls out(hashes, codes) with pointers into `b`; `hashes` is null for those found by the second way.
struct Piece { const uint8_t* at; uint32_t size, plain; uint8_t stage; };
inline bool piece(const uint8_t* b, size_t n, size_t& p, Piece& x) {
    if (p + 41 > n) return false;
    uint32_t size = dxbc::u32(b + p);
    if (size < 32 || size > n - p - 9) return false;
    uint32_t plain = dxbc::u32(b + p + 4 + size);
    if (plain < size || plain > 16u << 20 || plain / 255 > size || b[p + 8 + size] > 15) return false;
    x = {b + p + 4, size, plain, b[p + 8 + size]};
    p += 9 + (size_t)size;
    return true;
}
inline bool isCode(const Piece& x) { Bytes b(x.at, x.at + x.size); return unpack(x.size, x.plain, b) && body(b).code; }
template <class F> void groupsIn(const Bytes& b, F out) {
    const size_t n = b.size();
    std::vector<Piece> found;
    std::vector<std::pair<size_t, size_t>> taken;
    for (size_t i = 0; i + 64 < n; i++) {
        uint32_t c = dxbc::u32(&b[i]);
        if (!c || c > 20000) continue;
        size_t p = i + 4 + 20 * (size_t)c;
        if (p + 4 >= n || dxbc::u32(&b[p]) != c) continue;
        p += 4;
        found.clear();
        Piece x;
        while (found.size() < c && piece(b.data(), n, p, x)) found.push_back(x);
        if (found.size() < c) continue;
        bool good = false;
        for (size_t k = 0; k < found.size() && k < 8 && !good; k++) good = isCode(found[k]);
        if (!good) continue;
        out(&b[i + 4], found);
        taken.push_back({i, p});
        i = p - 1;
    }
    // In case a version writes something else between them: every DXBC that is not in a group, from the size before it on.
    static const uint8_t mark[4] = {'D', 'X', 'B', 'C'};
    size_t t = 0;
    for (size_t i = 0; i + 64 < n; i++) {
        const uint8_t* q = (const uint8_t*)memchr(&b[i], 'D', n - 64 - i);
        if (!q) break;
        i = q - b.data();
        while (t < taken.size() && taken[t].second <= i) t++;
        if (t < taken.size() && taken[t].first <= i) { i = taken[t].second - 1; continue; }
        if (memcmp(q, mark, 4)) continue;
        for (size_t s = i - std::min<size_t>(i, 4); i - s < 4096; s--) {
            size_t p = s;
            Piece x;
            if (piece(b.data(), n, p, x) && p > i + 32 && isCode(x)) {
                found.assign(1, x);
                while (found.size() < 20000 && piece(b.data(), n, p, x) && isCode(x)) found.push_back(x);
                out(nullptr, found);
                i = p - 1;
                break;
            }
            if (!s) break;
        }
    }
}

// Puts what was found together as a library like the ones of other games. False: the disk is full.
inline bool asLibrary(const Loose::Part& t, const fs::path& code, const fs::path& library) {
    struct File { FILE* f; ~File() { if (f) fclose(f); } };
    File from{openFile(code, "rb")}, to{openFile(library, "wb")};
    bool ok = from.f && to.f;
    auto put = [&](const void* p, size_t n) { ok = ok && fwrite(p, 1, n, to.f) == n; };
    auto num = [&](uint32_t v) { put(&v, 4); };
    num(2);
    num((uint32_t)t.groups.size());
    for (size_t i = 0; i < t.groups.size(); i++) { uint8_t h[20] = {}; uint32_t v = (uint32_t)i; memcpy(h, &v, 4); put(h, 20); }
    num((uint32_t)t.codes.size());
    for (const Hash& h : t.hashes) put(h.data(), 20);
    num((uint32_t)t.groups.size());
    uint32_t sum = 0;
    for (auto& g : t.groups) { num(sum); num((uint32_t)g.size()); num(0); num(0); sum += (uint32_t)g.size(); }
    num((uint32_t)t.codes.size());
    for (auto& c : t.codes) { put(&c.at, 8); num(c.size); num(c.plain); put(&c.stage, 1); }
    num(0);
    num(sum);
    for (auto& g : t.groups) put(g.data(), 4 * g.size());
    Bytes b(4u << 20);
    for (size_t n; ok && (n = fread(b.data(), 1, b.size(), from.f));) put(b.data(), n);
    return ok;
}

// Reads every file that may have shaders, with several threads, and writes library_<first>.bin (materials) and the next one
// (the engine's). Returns what it found.
inline void inlineShaders(const std::vector<fs::path>& paks, const fs::path& folder, unsigned first, const aes::Key* key, const Progress& progress, Loose& r) {
    struct Job { uint32_t pak, entry; };
    std::vector<Job> jobs;
    {
        std::vector<std::pair<uint64_t, Job>> list;
        for (uint32_t i = 0; i < paks.size(); i++) try {
            Pak p;
            p.key = key;
            p.open(paks[i]);
            if (p.locked) continue;
            for (uint32_t k = 0; k < p.files.size(); k++) {
                const Entry& e = p.files[k];
                const std::string n = lower(e.name);
                if (e.plain < 200 || e.plain > 1u << 30 || (e.encrypted && !key)) continue;
                if (!ends(n, ".uexp") && !(ends(n, ".bin") && n.find("shadercache") != std::string::npos)) continue;
                list.push_back({(uint64_t)i << 48 | e.offset, {i, k}});  // in the order of the disk
            }
        } catch (std::runtime_error&) {}
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.first < b.first; });
        for (auto& x : list) jobs.push_back(x.second);
    }
    r.files = jobs.size();
    const fs::path names[2] = {folder / ("inline_0.bin"), folder / ("inline_1.bin")};
    struct File { FILE* f; ~File() { if (f) fclose(f); } } code[2] = {{openFile(names[0], "wb")}, {openFile(names[1], "wb")}};
    if (!code[0].f || !code[1].f) throw std::runtime_error("cannot write to the work folder");
    std::mutex m;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false}, full{false};
    auto work = [&] {
        std::vector<std::unique_ptr<Pak>> open(paks.size());
        for (size_t j; !stop && (j = next++) < jobs.size(); done++) {
            std::string name;
            try {
                auto& p = open[jobs[j].pak];
                if (!p) { p = std::make_unique<Pak>(); p->key = key; p->open(paks[jobs[j].pak]); }
                const Entry& e = p->files[jobs[j].entry];
                name = e.name;
                Bytes b = whole(*p, e);
                const bool engine = !ends(lower(name), ".uexp");
                groupsIn(b, [&](const uint8_t* hashes, const std::vector<Piece>& codes) {
                    std::vector<uint32_t> group;
                    std::lock_guard<std::mutex> hold(m);
                    Loose::Part& t = r.part[engine];
                    if (!hashes) { r.odd++; r.oddShaders += codes.size(); if (r.firstOdd.empty()) r.firstOdd = name; }
                    for (size_t i = 0; i < codes.size(); i++) {
                        const Piece& c = codes[i];
                        uint8_t sum[20];
                        if (!hashes) aes::sha1(c.at, c.size, sum);
                        Hash h(hashes ? (const char*)hashes + 20 * i : (const char*)sum, 20);
                        auto fresh = t.id.emplace(h, (uint32_t)t.codes.size());
                        if (fresh.second) {
                            full = full || fwrite(c.at, 1, c.size, code[engine].f) != c.size;
                            t.hashes.push_back(h);
                            t.codes.push_back({t.written, c.size, c.plain, c.stage});
                            t.written += c.size;
                        }
                        group.push_back(fresh.first->second);
                    }
                    if (t.known.insert(group).second) t.groups.push_back(std::move(group));
                });
                std::lock_guard<std::mutex> hold(m);
                r.read++;
                r.bytes += b.size();
            } catch (std::exception& x) {
                std::lock_guard<std::mutex> hold(m);
                r.unread++;
                if (r.firstBad.empty()) r.firstBad = name + ": " + x.what();
            }
            if (full) stop = true;
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0, n = std::max(1u, std::min(24u, std::thread::hardware_concurrency())); i < n; i++) threads.emplace_back(work);
    struct Join { std::vector<std::thread>& t; std::atomic<bool>& stop; ~Join() { stop = true; for (auto& x : t) if (x.joinable()) x.join(); } };
    {
        Join join{threads, stop};
        while (!stop && done < jobs.size()) {
            progress((unsigned)done, (unsigned)jobs.size());  // throws when the person cancels
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    for (int k = 0; k < 2; k++) {
        Loose::Part& t = r.part[k];
        fclose(code[k].f);
        code[k].f = nullptr;
        if (!full && !t.codes.empty()) full = !asLibrary(t, names[k], folder / ("library_" + std::to_string(first + k) + ".bin"));
        std::error_code ec;
        fs::remove(names[k], ec);
    }
    if (full) throw std::runtime_error("disk full: cannot put the shaders together");
}
}  // namespace unreal
