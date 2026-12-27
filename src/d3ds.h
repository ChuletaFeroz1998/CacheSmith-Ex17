// NVIDIA drivers from 621.01 on: what DirectX 12 compiles is no longer kept (only) in %LOCALAPPDATA%\NVIDIA\DXCache, by the
// name of the exe, but in Windows' own shader cache, %LOCALAPPDATA%\D3DSCache, by its whole path:
//   D3DSCache\<CRC-64 of the path, as the process sees it>\6F75932F-..._VEN_10DE&DEV_...dxcache
// Each one is an ordinary SQLite database: keys (16 bytes and when it was used), vals (type 0 the contents, 1 what they are), app_id
// (the path) and compiler_id (the driver and the family of the card). The keys do not depend on the program, so what the helper
// compiles in a folder of its own serves the game once it is in the game's. To do so the game's database is lent to the helper
// while it compiles (nothing is there twice, and what the game had stays) and given back at the end.
// Uses Windows' own copy of SQLite, winsqlite3.dll.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace d3ds {
using std::wstring;
namespace fs = std::filesystem;

struct Sqlite {
    int (*open)(const char*, void**, int, const char*) = nullptr;
    int (*close)(void*) = nullptr;
    int (*exec)(void*, const char*, void*, void*, char**) = nullptr;
    int (*prepare)(void*, const char*, int, void**, const char**) = nullptr;
    int (*step)(void*) = nullptr;
    int (*finalize)(void*) = nullptr;
    int (*bindText)(void*, int, const char*, int, void*) = nullptr;
    int (*bindDouble)(void*, int, double) = nullptr;
    int (*bindInt)(void*, int, long long) = nullptr;
    long long (*columnInt)(void*, int) = nullptr;
    const unsigned char* (*columnText)(void*, int) = nullptr;
    const char* (*message)(void*) = nullptr;
    int (*wait)(void*, int) = nullptr;
    bool ok = false;
    Sqlite() {
        HMODULE d = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#ifdef D3DS_TEST
        if (!d) d = LoadLibraryW(L"sqlite3.dll");
#endif
        if (!d) return;
        ok = get(d, open, "sqlite3_open_v2") && get(d, close, "sqlite3_close_v2") && get(d, exec, "sqlite3_exec") && get(d, prepare, "sqlite3_prepare_v2") && get(d, step, "sqlite3_step") &&
             get(d, finalize, "sqlite3_finalize") && get(d, bindText, "sqlite3_bind_text") && get(d, bindDouble, "sqlite3_bind_double") && get(d, bindInt, "sqlite3_bind_int64") &&
             get(d, columnInt, "sqlite3_column_int64") && get(d, columnText, "sqlite3_column_text") && get(d, message, "sqlite3_errmsg") && get(d, wait, "sqlite3_busy_timeout");
    }
    template <class F> static bool get(HMODULE d, F& f, const char* name) { return (f = (F)(void*)GetProcAddress(d, name)) != nullptr; }
};
inline const Sqlite& sql() { static const Sqlite s; return s; }

inline std::string utf8(const wstring& w) {
    std::string s((size_t)WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr), 0);
    if (!s.empty()) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], (int)s.size(), nullptr, nullptr);
    return s;
}
inline wstring wide(const std::string& s) {
    wstring w((size_t)MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0), 0);
    if (!w.empty()) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], (int)w.size());
    return w;
}

struct Db {
    void* db = nullptr;
    std::string error;
    explicit Db(const wstring& path, bool write) {
        if (!sql().ok) { error = "winsqlite3.dll could not be used"; return; }
        // Only reading, and with nothing pending: as a file that does not change, or SQLite leaves its -shm and -wal behind.
        std::error_code ec;
        std::string name = utf8(path);
        const auto pending = fs::file_size(path + L"-wal", ec);
        const bool still = !write && (ec || !pending);
        if (still) {
            std::string u = "file:///";
            for (unsigned char c : name) {
                char x[4];
                snprintf(x, 4, "%%%02X", c);
                if (c == '\\') u += '/'; else if (isalnum(c) || c == ':') u += (char)c; else u += x;
            }
            name = u + "?immutable=1";
        }
        if (sql().open(name.c_str(), &db, write ? 2 : still ? 0x41 : 1, nullptr)) { fail(); sql().close(db); db = nullptr; return; }
        sql().wait(db, 5000);
    }
    ~Db() { if (db) sql().close(db); }
    Db(const Db&) = delete;
    bool fail() { if (db && error.empty()) error = sql().message(db); return false; }
    // Runs one statement; `text` goes in ?1 and `number` in ?2. `row` is called for each row.
    template <class Row> bool run(const char* q, const std::string* text, const double* number, Row row) {
        void* s = nullptr;
        if (!db || sql().prepare(db, q, -1, &s, nullptr)) return fail();
        if (text) sql().bindText(s, 1, text->c_str(), (int)text->size(), nullptr);
        if (number) sql().bindDouble(s, 2, *number);
        int r;
        while ((r = sql().step(s)) == 100) row(s);
        const bool good = r == 101;
        if (!good) fail();
        sql().finalize(s);
        return good;
    }
    bool run(const char* q, const std::string* text = nullptr, const double* number = nullptr) { return run(q, text, number, [](void*) {}); }
    std::string text(const char* q) { std::string t; run(q, nullptr, nullptr, [&](void* s) { if (auto* p = sql().columnText(s, 0)) t += (const char*)p; t += '|'; }); return t; }
    long long number(const char* q) { long long n = -1; run(q, nullptr, nullptr, [&](void* s) { n = sql().columnInt(s, 0); }); return n; }
};

inline double now() {  // as the databases count it: seconds since 1970
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    return ((uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime) / 1e7 - 11644473600.0;
}
inline wstring root() {
    wchar_t v[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", v, MAX_PATH);
    return wstring(v) + L"\\D3DSCache";
}
// `padded`: with 16 digits. Windows leaves out the zeros at the beginning; until v171 this app did not.
inline wstring folder(const wstring& exe, bool padded = false) {
    uint64_t h = 0x12345678abcdef0ull;
    for (wchar_t c : exe) for (int k = 0; k < 2; k++) {
        h ^= (c >> 8 * k) & 0xff;
        for (int i = 0; i < 8; i++) h = h >> 1 ^ (h & 1 ? 0x92c64265d32139a4ull : 0);
    }
    wchar_t t[24];
    swprintf(t, 24, L"%08x%08x", (unsigned)(h >> 32), (unsigned)h);
    wstring s = t;
    if (!padded) s.erase(0, std::min(s.find_first_not_of(L'0'), s.size() - 1));
    return root() + L"\\" + s;
}
// What versions up to v171 left in the folder that Windows does not look at goes to the right one.
inline void repair(const wstring& exe) {
    const wstring wrong = folder(exe, true), right = folder(exe);
    std::error_code ec;
    if (exe.empty() || wrong == right || !fs::exists(wrong, ec)) return;
    if (!fs::exists(right, ec)) fs::rename(wrong, right, ec); else fs::remove_all(wrong, ec);
}
// The driver's databases of a folder. `both`: also DirectX's own (F4EB2D6C-...), where it keeps the older shaders (DXBC) once
// they are converted to DXIL, which also takes time while playing.
inline std::vector<wstring> files(const wstring& dir, bool both = false) {
    std::vector<wstring> out;
    std::error_code ec;
    for (fs::directory_iterator i(dir, ec), end; !ec && i != end; i.increment(ec)) {
        const wstring n = i->path().filename().wstring();
        if (both && !_wcsicmp(n.c_str(), L"F4EB2D6C-ED2B-4BDD-AD9D-F913287E6768.dxcache")) out.push_back(i->path().wstring());
        if (n.size() > 45 && !_wcsnicmp(n.c_str(), L"6F75932F-7DFC-4FB0-B4B8-12DE1AC415DA_VEN_10DE", 45) && !_wcsicmp(i->path().extension().c_str(), L".dxcache")) out.push_back(i->path().wstring());
    }
    return out;
}
// The path with the capitals it has on the disk, without links.
inline wstring onDisk(const wstring& exe) {
    HANDLE h = CreateFileW(exe.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return exe;
    wchar_t p[2048] = L"";
    const DWORD n = GetFinalPathNameByHandleW(h, p, 2048, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    return n && n < 2048 && !wcsncmp(p, L"\\\\?\\", 4) && p[5] == L':' ? wstring(p + 4) : exe;
}
// The paths under which this exe already has databases: as the launcher writes it, the capitals may be others. Latest first.
inline std::vector<wstring> names(const wstring& exe) {
    std::vector<std::pair<fs::file_time_type, wstring>> found;
    const wstring real = onDisk(exe);
    std::error_code ec;
    for (fs::directory_iterator i(root(), ec), end; !ec && i != end; i.increment(ec))
        for (const wstring& f : files(i->path().wstring())) {
            Db d(f, false);
            std::string p;
            d.run("select exe_path from app_id", nullptr, nullptr, [&](void* s) { if (auto* t = sql().columnText(s, 0)) p = (const char*)t; });
            const wstring w = wide(p);
            std::error_code e;
            if (!w.empty() && (!_wcsicmp(w.c_str(), exe.c_str()) || !_wcsicmp(w.c_str(), real.c_str()))) found.push_back({fs::last_write_time(f, e), w});
        }
    std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::vector<wstring> out;
    for (auto& x : found) if (std::find(out.begin(), out.end(), x.second) == out.end()) out.push_back(x.second);
    return out;
}

// Everything in the databases of `from` goes to the ones of `to`, which are joined with it if there are some.
// `age`: marks all as last used that many seconds ago, so that what is used later can be told apart. False if something is in use.
inline bool move(const wstring& from, const wstring& to, double age, std::string& log) {
    bool all = true;
    const std::string target = utf8(to);
    for (const wstring& a : files(folder(from), true)) {
        const wstring dir = folder(to), b = dir + a.substr(a.find_last_of(L'\\'));
        std::error_code ec;
        bool there = fs::exists(b, ec), good = true;
        long long mine = 0, whole = 0;
        std::string error;
        bool into = false;  // few from `a` went into `b`, instead of the other way round
        {
            Db d(a, true);
            good = d.db && d.run("pragma synchronous=off") && d.number("select count(*) from app_id") >= 0;
            mine = d.number("select count(*) from keys");
            auto family = [](Db& x) { return x.number("select count(*) from sqlite_master where name='compiler_id'") > 0 ? x.text("select version||' '||family from compiler_id order by id") : std::string(); };
            const char* join[] = {"begin", "insert or ignore into main.keys(key,last_accessed) select key,last_accessed from o.keys order by keyid",
                                  "insert or ignore into main.vals(keyid,type,value) select k.keyid,v.type,v.value from o.keys x join o.vals v on v.keyid=x.keyid join main.keys k on k.key=x.key", "commit", "detach o"};
            if (good && there) {
                const std::string is = family(d), other = utf8(b), me = utf8(a);
                std::string was;
                long long theirs = 0;
                {
                    Db o(b, true);
                    was = o.db ? family(o) : "";
                    theirs = o.number("select count(*) from keys");
                    good = o.db && o.run("begin immediate") && o.run("rollback");
                    if (good && is == was && theirs > mine) {
                        into = true;
                        good = o.run("pragma synchronous=off") && o.run("attach ?1 as o", &me);
                        for (auto* q : join) good = good && o.run(q);
                        const double limit = now() - age;
                        if (good && age > 0) good = o.run("update keys set last_accessed=?2 where last_accessed>?2 and ?1 is not null", &target, &limit);
                        good = good && o.run("pragma wal_checkpoint(truncate)");
                        whole = o.number("select count(*) from keys");
                    }
                    error = o.error;
                }
                if (good && is == was && !into) {  // of another driver: it no longer serves
                    good = d.run("attach ?1 as o", &other);
                    for (auto* q : join) good = good && d.run(q);
                }
            }
            if (!into) {
                const double limit = now() - age;
                if (good && age > 0) good = d.run("update keys set last_accessed=?2 where last_accessed>?2 and ?1 is not null", &target, &limit);
                good = good && d.run("update app_id set exe_path=?1", &target) && d.run("pragma wal_checkpoint(truncate)");
                whole = d.number("select count(*) from keys");
            }
            if (error.empty()) error = d.error;
        }
        if (good && into) { for (const wchar_t* x : {L"", L"-wal", L"-shm"}) DeleteFileW((a + x).c_str()); }
        else if (good) {
            fs::create_directories(dir, ec);
            for (const wchar_t* x : {L"-wal", L"-shm"}) DeleteFileW((b + x).c_str());
            good = MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
            if (good) for (const wchar_t* x : {L"-wal", L"-shm"}) DeleteFileW((a + x).c_str());
            else error = "moving it: error " + std::to_string(GetLastError());
        }
        all = all && good;
        log += (good ? "Moved " : "NOT moved ") + std::to_string(mine) + " entries" + (there ? ", joined with those there: " + std::to_string(whole) : std::string()) + "\n  from " + utf8(a) + "\n  to   " + utf8(b) + "\n  for  " + target + "\n" + (good ? "" : "  " + error + "\n");
    }
    if (all) {  // what DirectX itself left for the one it comes from
        std::error_code ec;
        const wstring dir = folder(from);
        if (from.find(L"\\work\\") != wstring::npos && fs::exists(dir, ec)) fs::remove_all(dir, ec);
    }
    return all;
}

// What was added after the entry `last`, without counting what only repeats a description that is there: those are the versions
// that the driver improves in the background. At most this many were compiled by the game.
inline long long fresh(const wstring& file, long long last) {
    Db d(file, false);
    std::set<std::string> there;
    long long n = 0;
    d.run("select k.keyid,length(b.value)||hex(substr(b.value,1,96)) from keys k join vals v on v.keyid=k.keyid and v.type=1 join vals b on b.keyid=k.keyid and b.type=0 where substr(v.value,1,4)=x'00010000' order by k.keyid", nullptr, nullptr, [&](void* s) {
        auto* t = sql().columnText(s, 1);
        if (t && there.insert((const char*)t).second) n += sql().columnInt(s, 0) > last;
    });
    return n;
}
// The card's code added after the entry `last`: as compiled when the game asked for it, and as improved by the driver later. Byte
// 9 of its card is 0xE0 or more in the improved ones (15,776 of 15,776 in Path of Exile 2, driver 621.47).
inline std::pair<long long, long long> levels(const wstring& file, long long last) {
    Db d(file, false);
    std::pair<long long, long long> n;
    char q[400];
    snprintf(q, sizeof q, "select sum(hex(substr(v.value,10,1))<'E0'),sum(hex(substr(v.value,10,1))>='E0') from keys k join vals v on v.keyid=k.keyid and v.type=1 where k.keyid>%lld and substr(v.value,1,4)=x'10000000'", last);
    d.run(q, nullptr, nullptr, [&](void* s) { n = {sql().columnInt(s, 0), sql().columnInt(s, 1)}; });
    return n;
}
// To study what was missing: every entry after `last`, a line each: number, key, card and, but for the card's code, the content.
inline void write(const wstring& file, long long last, const wstring& out) {
    Db d(file, false);
    FILE* f = _wfopen(out.c_str(), L"wb");
    if (!f) return;
    char q[500];
    snprintf(q, sizeof q, "select k.keyid||' '||hex(k.key)||' '||hex(v.value)||' '||case when substr(v.value,1,4)=x'10000000' then '-' else hex(b.value) end from keys k join vals v on v.keyid=k.keyid and v.type=1 left join vals b on b.keyid=k.keyid and b.type=0 where k.keyid>%lld order by k.keyid limit 60000", last);
    d.run(q, nullptr, nullptr, [&](void* s) { if (auto* t = sql().columnText(s, 0)) fprintf(f, "%s\n", (const char*)t); });
    if (!d.error.empty()) fprintf(f, "error %s\n", d.error.c_str());
    fclose(f);
}
// The keys of the card's code, 16 bytes each. How many.
inline long long codes(const wstring& file, const wstring& out) {
    Db d(file, false);
    FILE* f = _wfopen(out.c_str(), L"wb");
    if (!f) return 0;
    long long n = 0;
    d.run("select hex(k.key) from keys k join vals v on v.keyid=k.keyid and v.type=1 where substr(v.value,1,4)=x'10000000' order by k.keyid", nullptr, nullptr, [&](void* s) {
        auto* t = (const char*)sql().columnText(s, 0);
        if (!t || strlen(t) != 32) return;
        uint8_t k[16];
        auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
        for (int i = 0; i < 16; i++) k[i] = (uint8_t)(hex(t[2 * i]) << 4 | hex(t[2 * i + 1]));
        n += fwrite(k, 16, 1, f) == 1;
    });
    fclose(f);
    return n;
}
// To study: number, key and the driver's mark of each code, in the order they were made. How many.
inline long long marks(const wstring& file, const wstring& out) {
    Db d(file, false);
    FILE* f = _wfopen(out.c_str(), L"wb");
    if (!f) return 0;
    long long n = 0;
    d.run("select k.keyid||' '||hex(k.key)||' '||hex(substr(v.value,10,1)) from keys k join vals v on v.keyid=k.keyid and v.type=1 where substr(v.value,1,4)=x'10000000' order by k.keyid", nullptr, nullptr, [&](void* s) { if (auto* t = sql().columnText(s, 0)) n += fprintf(f, "%s\n", (const char*)t) > 0; });
    fclose(f);
    return n;
}
// Writes down the keys of the card's code and of the shaders: u32 kind, 16 bytes. How many.
inline long long keep(const wstring& file, const wstring& out) {
    Db d(file, false);
    FILE* f = _wfopen(out.c_str(), L"wb");
    if (!f) return 0;
    long long n = 0;
    d.run("select hex(substr(v.value,1,4)),hex(k.key) from keys k join vals v on v.keyid=k.keyid and v.type=1", nullptr, nullptr, [&](void* s) {
        auto *a = sql().columnText(s, 0), *b = sql().columnText(s, 1);
        if (a && b && strlen((const char*)a) == 8 && strlen((const char*)b) == 32) { fprintf(f, "%s %s\n", (const char*)a, (const char*)b); n += !memcmp(a, "10000000", 8); }
    });
    fclose(f);
    return n;
}

// By kind (see the first four bytes of type 1: 0x10 the card's code, 0x80 the shader as it came, 0x100 its description).
struct Kind { long long ours = 0, used = 0, added = 0; };
inline long long last(const wstring& file) { Db d(file, false); return d.number("select max(keyid) from keys"); }
// `last` and `when`: the last entry and the time when the database was given back.
inline std::map<std::string, Kind> count(const wstring& file, long long last, double when, std::string& error) {
    std::map<std::string, Kind> out;
    Db d(file, false);
    char q[600];
    snprintf(q, sizeof q, "select hex(substr(v.value,1,4)),sum(k.keyid<=%lld),sum(k.keyid<=%lld and k.last_accessed>%.3f),sum(k.keyid>%lld) from keys k join vals v on v.keyid=k.keyid and v.type=1 group by 1", last, last, when, last);
    d.run(q, nullptr, nullptr, [&](void* s) {
        auto* t = sql().columnText(s, 0);
        Kind& k = out[t ? (const char*)t : ""];
        k.ours = sql().columnInt(s, 1); k.used = sql().columnInt(s, 2); k.added = sql().columnInt(s, 3);
    });
    error = d.error;
    return out;
}

// In the helper: Windows' cache asks the disk to write everything down after each shader, and waits. Here that is not needed:
// Windows writes it by itself a moment later. Only in this process, which is ours.
inline void doNotWait() {
    HMODULE k = GetModuleHandleW(L"kernelbase.dll");
    uint8_t* f = k ? (uint8_t*)(void*)GetProcAddress(k, "FlushFileBuffers") : nullptr;
    DWORD old;
    if (!f || !VirtualProtect(f, 6, PAGE_EXECUTE_READWRITE, &old)) return;
    const uint8_t yes[6] = {0xb8, 1, 0, 0, 0, 0xc3};  // return TRUE
    memcpy(f, yes, 6);
    VirtualProtect(f, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, 6);
}
}  // namespace d3ds
