// Looks for shaders inside every file that can be opened, whatever its name and kind: the .pak and .utoc the person's keys
// open, and the ones that are not locked. The shader libraries themselves are read elsewhere; what is here is told apart
// by the signature every shader has, so only new ones count. Included by unreal_plan.h.
#pragma once
#include "unreal_inline.h"

namespace unreal {
typedef std::array<uint8_t, 16> Signature;
struct Everywhere {
    struct Side { size_t files = 0, unread = 0, seen = 0, had = 0, other = 0, fresh = 0, marks = 0, hints = 0; uint64_t bytes = 0; } side[2];  // [1]: opened by a key; hints: files that could not be decompressed and show the mark of a shader
    size_t odd = 0;                       // groups in Unreal 6's columns
    std::vector<std::string> where;       // the first files with something
    std::string firstBad;
    Loose::Part found;
    // What was left out, so that nothing goes unsaid.
    size_t inLibraries = 0, tiny = 0, huge = 0, broken = 0;  // pieces with shaders, read elsewhere; too small to have one; over 2 GB; whose place is not right
    size_t loose = 0, looseUnread = 0;                       // files that are not in any package
    std::vector<std::string> notRead;                        // each one that could not be read, and why
};
// A whole shader, not compressed: its signature is right.
inline uint32_t container(const uint8_t* p, size_t n) {
    if (n < 64) return 0;
    const uint32_t size = dxbc::u32(p + 24), parts = dxbc::u32(p + 28);
    if (dxbc::u32(p + 20) != 1 || size < 64 || size > n || size > 32u << 20 || !parts || parts > 64 || 32 + 4 * parts > size) return 0;
    uint8_t sum[16];
    columns::signature(p + 20, size - 20, sum);
    return memcmp(sum, p + 4, 16) ? 0 : size;
}
// The mark of a shader is often still there in compressed data, as it is the first time those letters come.
inline bool marked(const Bytes& b) {
    for (size_t i = 0; i + 4 < b.size(); i++) if ((b[i] == 'D' && !memcmp(&b[i], "DXBC", 4)) || (b[i] == 'S' && !memcmp(&b[i], "SCOL", 4))) return true;
    return false;
}
// `loose`: the files of the game's folder that are not packages.
// `mobile`: only shaders that are not DXIL are of use; otherwise only DXIL. `known`: the signatures of those there are.
inline Everywhere everywhere(const std::vector<fs::path>& paks, const std::vector<Toc*>& tocs, const std::vector<fs::path>& loose, const std::vector<aes::Key>& ring, const std::set<Signature>& known, bool mobile,
                             const fs::path& folder, const fs::path& library, const Progress& progress) {
    struct Job { uint32_t source, item; uint64_t at; };  // source: the .pak files, then the .utoc ones
    std::vector<Job> jobs;
    std::vector<uint8_t> locked(paks.size() + tocs.size() + 1, 0);
    Everywhere r;
    const uint64_t MOST = 2047ull << 20, BIG = 256u << 20;  // the big ones, one at a time
    std::mutex big;
    for (uint32_t i = 0; i < paks.size(); i++) try {
        Pak p;
        if (!openWith(p, paks[i], ring)) continue;
        locked[i] = p.encryptedIndex;
        for (uint32_t k = 0; k < p.files.size(); k++) {
            const uint64_t n = p.files[k].method ? p.files[k].plain : p.files[k].size;
            if (n < 64) r.tiny++;
            else if (n > MOST) { r.huge++; r.notRead.push_back(p.files[k].name + ": over 2 GB"); }
            else jobs.push_back({i, k, p.files[k].offset});
        }
    } catch (std::runtime_error&) {}  // said in plan.txt
    for (uint32_t i = 0; i < tocs.size(); i++) {
        const Toc& t = *tocs[i];
        locked[paks.size() + i] = t.encrypted;
        for (uint32_t k = 0; k < t.chunks.size(); k++) {
            const Toc::Chunk& c = t.chunks[k];
            size_t a, b;
            if (c.id[11] == Toc::GROUP || c.id[11] == Toc::LIBRARY) { r.inLibraries++; continue; }
            if (c.size < 64) { r.tiny++; continue; }
            if (c.size > MOST) { r.huge++; r.notRead.push_back(std::string((const char*)t.path.filename().u8string().c_str()) + " piece " + std::to_string(k) + ": over 2 GB"); continue; }
            if (!t.range(c, a, b)) { r.broken++; r.notRead.push_back(std::string((const char*)t.path.filename().u8string().c_str()) + " piece " + std::to_string(k) + ": its place is not right"); continue; }
            jobs.push_back({(uint32_t)paks.size() + i, k, t.blocks[a].at});
        }
    }
    for (uint32_t i = 0; i < loose.size(); i++) {
        std::error_code ec;
        const uint64_t n = fs::file_size(loose[i], ec);
        r.loose++;
        if (ec || n > MOST) { r.looseUnread++; r.notRead.push_back(std::string((const char*)loose[i].u8string().c_str()) + (ec ? ": cannot be opened" : ": over 2 GB")); continue; }
        if (n < 64) { r.tiny++; continue; }
        jobs.push_back({(uint32_t)(paks.size() + tocs.size()), i, i});
    }
    std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.source != b.source ? a.source < b.source : a.at < b.at; });  // in the order of the disk
    const fs::path code = folder / "everywhere.tmp";
    struct File { FILE* f; ~File() { if (f) fclose(f); } } out{openFile(code, "wb")}, raw{openFile(folder / "everywhere_raw.bin", "wb")};
    if (!out.f || !raw.f) throw std::runtime_error("cannot write to the work folder");
    uint64_t rawSize = 0;
    std::set<Signature> mine;
    std::mutex m;
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false}, full{false};
    auto work = [&] {
        std::vector<std::unique_ptr<Pak>> open(paks.size());
        std::vector<Toc::Files> files(tocs.size());
        Everywhere::Side here[2];
        for (size_t first; !stop && (first = next.fetch_add(16)) < jobs.size();) for (size_t j = first; !stop && j < std::min(first + 16, jobs.size()); j++, done++) {
            const Job& job = jobs[j];
            Everywhere::Side& s = here[locked[job.source]];
            std::string name;
            s.files++;
            try {
                Bytes b;
                std::unique_lock<std::mutex> turn(big, std::defer_lock);
                if (job.source == paks.size() + tocs.size()) {
                    name = (const char*)loose[job.item].u8string().c_str();
                    std::ifstream f(loose[job.item], std::ios::binary);
                    if (!f) throw std::runtime_error("cannot be opened");
                    const uint64_t n = fs::file_size(loose[job.item]);
                    if (n > BIG) turn.lock();
                    b.resize((size_t)n);
                    f.read((char*)b.data(), (std::streamsize)n);
                    if ((uint64_t)f.gcount() != n) throw std::runtime_error("cannot be read");
                } else if (job.source < paks.size()) {
                    auto& p = open[job.source];
                    if (!p) { p.reset(new Pak); openWith(*p, paks[job.source], ring); }
                    name = p->files.at(job.item).name;
                    if (std::max(p->files[job.item].plain, p->files[job.item].size) > BIG) turn.lock();
                    b = whole(*p, p->files[job.item]);
                } else {
                    Toc& t = *tocs[job.source - paks.size()];
                    const Toc::Chunk& c = t.chunks[job.item];
                    char id[32];
                    int at = 0;
                    for (int k = 0; k < 12; k++) at += snprintf(id + at, sizeof id - at, "%02x", (uint8_t)c.id[k]);
                    name = (const char*)t.path.filename().u8string().c_str() + std::string(" ") + id;
                    if (c.size > BIG) turn.lock();
                    b = t.get(c, &files[job.source - paks.size()], MOST);
                }
                s.bytes += b.size();
                size_t seen = 0, fresh = 0;
                std::set<Signature> there;
                groupsIn(b, [&](const uint8_t*, const std::vector<Piece>& codes) {
                    std::vector<uint32_t> group;
                    std::lock_guard<std::mutex> hold(m);
                    for (const Piece& c : codes) {
                        Bytes one(c.at, c.at + c.size);
                        if (!unpack(c.size, c.plain, one)) continue;
                        const Body d = body(one);
                        if (!d.code) continue;
                        seen++; s.seen++;
                        Signature sum;
                        memcpy(sum.data(), d.code + 4, 16);
                        there.insert(sum);
                        if (known.count(sum)) { s.had++; continue; }
                        if (!d.counts) { s.other++; continue; }  // without what Unreal adds to each one: of another library, such as onnxruntime.dll
                        if ((dxbc::chunk(d.code, d.size, "DXIL", nullptr) != nullptr) == mobile) { s.other++; continue; }
                        auto it = r.found.id.emplace(Hash((const char*)sum.data(), 16) + std::string(4, '\0'), (uint32_t)r.found.codes.size());
                        if (it.second) {
                            full = full || fwrite(c.at, 1, c.size, out.f) != c.size;
                            r.found.hashes.push_back(it.first->first);
                            r.found.codes.push_back({r.found.written, c.size, c.plain, c.stage});
                            r.found.written += c.size;
                            s.fresh++; fresh++;
                        }
                        group.push_back(it.first->second);
                    }
                    if (!group.empty() && r.found.known.insert(group).second) r.found.groups.push_back(std::move(group));
                });
                size_t marks = 0, odd = 0;
                for (size_t i = 0; i + 64 < b.size(); i++) {
                    const uint8_t* q = (const uint8_t*)memchr(&b[i], 'D', b.size() - 64 - i);
                    if (!q) break;
                    i = q - b.data();
                    if (memcmp(q, "DXBC", 4)) continue;
                    const uint32_t size = container(q, b.size() - i);
                    if (!size) { marks++; continue; }
                    Signature sum;
                    memcpy(sum.data(), q + 4, 16);
                    i += size - 1;
                    if (there.count(sum)) continue;  // in a group, not compressed
                    std::lock_guard<std::mutex> hold(m);
                    seen++; s.seen++;
                    if (known.count(sum)) s.had++;
                    else if (mine.insert(sum).second) {  // without what Unreal adds: kept apart, to study
                        s.other++;
                        if (rawSize < 64u << 20) { fwrite(q, 1, size, raw.f); rawSize += size; }
                    }
                }
                for (size_t i = 0; i + 64 < b.size(); i++) {
                    const uint8_t* q = (const uint8_t*)memchr(&b[i], 'S', b.size() - 64 - i);
                    if (!q) break;
                    i = q - b.data();
                    if (columns::Group::is(q, b.size() - i)) odd++;
                }
                s.marks += marks;
                if (seen || marks || odd) {
                    std::lock_guard<std::mutex> hold(m);
                    r.odd += odd;
                    if (r.where.size() < 2000) r.where.push_back(name + ": " + std::to_string(seen) + " shaders, " + std::to_string(fresh) + " new; " + std::to_string(marks) + " unclear marks, " + std::to_string(odd) + " in columns");
                }
            } catch (std::exception& x) {
                s.unread++;
                bool hint = false;
                try {
                    if (job.source == paks.size() + tocs.size()) throw std::runtime_error("");
                    if (job.source < paks.size()) {
                        const Entry& e = open[job.source]->files.at(job.item);
                        uint64_t stored = 0;
                        for (uint32_t n : e.blocks) stored += e.encrypted ? (n + 15) & ~15u : n;
                        hint = marked(open[job.source]->readEntry(e, 0, e.method ? stored : e.size));
                    } else {
                        Toc& t = *tocs[job.source - paks.size()];
                        size_t a, b;
                        if (t.range(t.chunks[job.item], a, b)) for (size_t k = a; k <= b && !hint; k++) hint = marked(t.stored(t.blocks[k].at, t.blocks[k].size, k, &files[job.source - paks.size()]));
                    }
                } catch (std::exception&) {}
                s.hints += hint;
                std::lock_guard<std::mutex> hold(m);
                if (r.firstBad.empty()) r.firstBad = name + ": " + x.what();
                if (r.notRead.size() < 5000) r.notRead.push_back(name + ": " + x.what());
                r.looseUnread += job.source == paks.size() + tocs.size();
                if (hint && r.where.size() < 2000) r.where.push_back(name + ": could not be decompressed, and shows the mark of a shader");
            }
            if (full) stop = true;
        }
        std::lock_guard<std::mutex> hold(m);
        for (int k = 0; k < 2; k++) {
            Everywhere::Side &a = r.side[k], &b = here[k];
            a.files += b.files; a.unread += b.unread; a.seen += b.seen; a.had += b.had; a.other += b.other; a.fresh += b.fresh; a.marks += b.marks; a.hints += b.hints; a.bytes += b.bytes;
        }
    };
    {
        std::vector<std::thread> threads;
        struct Join { std::vector<std::thread>& t; std::atomic<bool>& stop; ~Join() { for (auto& x : t) if (x.joinable()) x.join(); } } join{threads, stop};
        for (unsigned i = 0, n = std::max(1u, std::min(16u, std::thread::hardware_concurrency())); i < n; i++) threads.emplace_back(work);
        try {
            while (!stop && done < jobs.size()) {
                progress((unsigned)done, (unsigned)jobs.size());  // throws when the person cancels
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        } catch (...) { stop = true; throw; }
    }
    fclose(out.f);
    out.f = nullptr;
    const bool ok = !full && (r.found.codes.empty() || asLibrary(r.found, code, library));
    std::error_code ec;
    fs::remove(code, ec);
    if (!ok) throw std::runtime_error("disk full: cannot put the shaders together");
    return r;
}
}  // namespace unreal
