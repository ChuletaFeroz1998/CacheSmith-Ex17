// CacheSmith: extracts the DirectX 11 shaders of HoYoverse games through
// AnimeStudio.CLI (a separate program) and compiles them into the driver cache.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <atomic>
#include <set>
#include <string>
#include <vector>
#include "unity_blob.h"
#include "worker.h"

using std::wstring;

// ---------------------------------------------------------------- paths
static wstring exeDir() {
    wchar_t p[32768];
    GetModuleFileNameW(nullptr, p, 32768);
    wstring s = p;
    return s.substr(0, s.find_last_of(L'\\'));
}
static bool exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// The person's games and last results live in a data folder next to the app. The first time, anything
// older versions kept in %LOCALAPPDATA%\\ShaderWarm is copied over.
static wstring dataDir() {
    static wstring dir;
    if (!dir.empty()) return dir;
    dir = exeDir() + L"\\data";
    if (!exists(dir)) {
        CreateDirectoryW(dir.c_str(), nullptr);
        wchar_t local[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
        wstring old = wstring(local) + L"\\ShaderWarm";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((old + L"\\*.txt").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do CopyFileW((old + L"\\" + fd.cFileName).c_str(), (dir + L"\\" + fd.cFileName).c_str(), TRUE);
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return dir;
}

static wstring findFile(const wstring& dir, const wchar_t* name, int depth) {
    if (exists(dir + L"\\" + name)) return dir + L"\\" + name;
    if (depth <= 0) return L"";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    wstring found;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            found = findFile(dir + L"\\" + fd.cFileName, name, depth - 1);
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// Only used on this app's own work folder.
static void removeTree(const wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) removeTree(p);
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

static unsigned long long folderSize(const wstring& dir) {
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) total += folderSize(dir + L"\\" + fd.cFileName);
        else total += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}

static unsigned long long cacheSize() {
    wchar_t local[MAX_PATH] = L"", profile[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    return folderSize(wstring(local) + L"\\NVIDIA\\DXCache") +
           folderSize(wstring(profile) + L"\\AppData\\LocalLow\\NVIDIA\\PerDriverVersion\\DXCache");
}

// ---------------------------------------------------------------- state
enum Phase { IDLE, SCANNING, EXTRACTING, COMPILING, DONE, FAILED_ };
struct State {
    Phase phase = IDLE;
    unsigned step = 0, total = 0, shaders = 0, errors = 0, skipped = 0;
    double cacheMB = -1;
    DWORD started = 0, elapsed = 0;
    wstring message;
};

struct Game {
    const wchar_t *id, *name, *initials, *exe, *data, *studio;  // studio = AnimeStudio's --game value
    COLORREF icon;
    bool tested;
    wstring dir;  // empty until the person adds the game
    State st;
    std::string compiledGame, compiledDriver;  // what the last result was built with
    int outdated;                              // 0 no, 1 game updated, 2 driver updated
};
static Game games[] = {
    {L"gi", L"Genshin Impact", L"GI", L"GenshinImpact.exe", L"GenshinImpact_Data", L"GI", RGB(31, 110, 94), true},
    {L"sr", L"Honkai: Star Rail", L"SR", L"StarRail.exe", L"StarRail_Data", L"SR", RGB(72, 66, 140), true},
    {L"zzz", L"Zenless Zone Zero", L"ZZ", L"ZenlessZoneZero.exe", L"ZenlessZoneZero_Data", L"ZZZ", RGB(150, 92, 30), true},
};
static const int GAMES = 3;
static Game* cur = &games[0];  // the game being compiled (only one at a time)
static CRITICAL_SECTION lock;
static std::atomic<bool> cancel{false}, busy{false};
static HWND window;

template <class F> static void update(F f) {
    EnterCriticalSection(&lock);
    f();
    LeaveCriticalSection(&lock);
}
static void fail(const wstring& why) {
    update([&] { cur->st.phase = FAILED_; cur->st.message = why; });
}

static bool added(const Game& m) { return !m.dir.empty() && exists(m.dir + L"\\" + m.exe); }
// Per-game files. Genshin keeps the names the first test build used.
static wstring suffix(const Game& m) { return &m == &games[0] ? wstring() : L"_" + wstring(m.id); }

static std::string utf8(const wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::string readText(const wstring& path) {
    std::vector<uint8_t> d;
    if (!worker::readFile(path.c_str(), d) || d.empty()) return "";
    return std::string((char*)d.data(), d.size());
}
static std::string gameVersion(const Game& m) {
    std::string ini = readText(m.dir + L"\\config.ini");
    size_t p = ini.find("game_version=");
    if (p == std::string::npos) return "unknown";
    p += 13;
    return ini.substr(p, ini.find_first_of("\r\n", p) - p);
}

static bool gameRunning(const Game& m) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof pe;
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        // Our own compile process carries the same name, but this is only called while none is running.
        if (!_wcsicmp(pe.szExeFile, m.exe)) found = true;
        if (&m == &games[0] && !_wcsicmp(pe.szExeFile, L"YuanShen.exe")) found = true;
    }
    CloseHandle(snap);
    return found;
}

// Starts a child inside a job so it dies with this app. Output goes to `out`.
static bool launch(const wstring& exe, const wstring& args, const wstring& cwd, HANDLE out, PROCESS_INFORMATION& pi) {
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
        return j;
    }();
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    wstring cmd = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        nullptr, cwd.c_str(), &si, &pi))
        return false;
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    return true;
}

// ---------------------------------------------------------------- extraction
// What one game file hands on from its shader objects to the program objects stored apart from them.
struct Apart {
    std::vector<std::vector<uint8_t>> dicts;
    std::vector<wstring> files;
};

static bool isLoose(const wchar_t* name) { return !wcsncmp(name, L"UnknownType", 11); }

static void collect(const wstring& dir, FILE* pack, std::set<std::string>& seen, unsigned& count, Apart& apart) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wstring p = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { collect(p, pack, seen, count, apart); continue; }
        if (isLoose(fd.cFileName)) { apart.files.push_back(p); continue; }  // needs the dictionaries first
        std::vector<uint8_t> data;
        if (!worker::readFile(p.c_str(), data)) continue;
        auto take = [&](const uint8_t* b, uint32_t size) {
            if (dxbc::stage(b, size) == dxbc::NONE) return;  // DirectX 12 or not a shader
            if (!dxbc::intact(b, size)) return;              // a fragment that only looks like one
            std::string key((const char*)b + 4, 16);
            key.append((const char*)b + 24, 4);
            if (!seen.insert(key).second) return;
            fwrite(&size, 4, 1, pack);
            fwrite(b, 1, size, pack);
            count++;
        };
        auto scanAll = [&](const uint8_t* d, size_t n) { dxbc::scan(d, n, take); };
        // Genshin keeps its programs uncompressed; Star Rail and Zenless pack them, each its own way.
        unsigned blocks = 0;
        if (!wcscmp(cur->id, L"sr")) blocks = blob::unpackStarRail(data.data(), data.size(), scanAll, &apart.dicts);
        else if (cur != &games[0]) blocks = blob::unpack(data.data(), data.size(), scanAll);
        if (!blocks) scanAll(data.data(), data.size());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Second pass over one game file's export: the programs that live in objects of their own.
static void collectLoose(FILE* pack, std::set<std::string>& seen, unsigned& count, Apart& apart) {
    for (const wstring& path : apart.files) {
        if (cancel || apart.dicts.empty()) break;
        std::vector<uint8_t> data;
        if (!worker::readFile(path.c_str(), data)) continue;
        blob::unpackLoose(data.data(), data.size(), apart.dicts, [&](const uint8_t* d, size_t n) {
            bool found = false;
            dxbc::scan(d, n, [&](const uint8_t* b, uint32_t size) {
                if (!dxbc::intact(b, size)) return;  // wrong dictionary
                found = true;
                if (dxbc::stage(b, size) == dxbc::NONE) return;
                std::string key((const char*)b + 4, 16);
                key.append((const char*)b + 24, 4);
                if (!seen.insert(key).second) return;
                fwrite(&size, 4, 1, pack);
                fwrite(b, 1, size, pack);
                count++;
            });
            return found;
        });
    }
}

// shader_files.txt: "version=X" then one game file per line, relative to the game folder.
static std::vector<wstring> gameFiles() {
    std::vector<wstring> out;
    std::string all = readText(exeDir() + L"\\shader_files_" + cur->id + L".txt") + "\n", line;
    bool current = false;
    for (char c : all) {
        if (c == '\r') continue;
        if (c != '\n') { line += c; continue; }
        if (!line.compare(0, 8, "version=")) current = line.substr(8) == gameVersion(*cur);
        else if (current && !line.empty() && exists(cur->dir + L"\\" + wide(line)))
            out.push_back(cur->dir + L"\\" + wide(line));
        line.clear();
    }
    return out;
}

// Reads the last "[done/total]" AnimeStudio has written to its log.
static void logProgress(const wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return;
    char buf[4097];
    _fseeki64(f, 0, SEEK_END);
    long long n = _ftelli64(f);
    _fseeki64(f, n > 4096 ? n - 4096 : 0, SEEK_SET);
    size_t got = fread(buf, 1, 4096, f);
    fclose(f);
    buf[got] = 0;
    unsigned a = 0, b = 0, x, y;
    for (char* p = strchr(buf, '['); p; p = strchr(p + 1, '['))
        if (sscanf(p, "[%u/%u]", &x, &y) == 2) { a = x; b = y; }
    if (b) update([&] { cur->st.step = a; cur->st.total = b; });
}

// Asks AnimeStudio which game files hold shaders and saves the list.
static bool scanGame(const wstring& cli, const wstring& work) {
    update([&] { cur->st.phase = SCANNING; cur->st.step = cur->st.total = 0; });
    wstring out = work + L"\\scan", logPath = work + L"\\scan.log";
    removeTree(out);
    CreateDirectoryW(out.c_str(), nullptr);
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE log = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    PROCESS_INFORMATION pi;
    wstring args = L"\"" + cur->dir + L"\\" + cur->data + L"\" \"" + out +
                   L"\" --game " + cur->studio + L" --types Shader --map_op AssetMap --map_type JSON --map_name shaders";
    if (!launch(cli, args, cli.substr(0, cli.find_last_of(L'\\')), log, pi)) {
        CloseHandle(log);
        fail(L"Could not start AnimeStudio.CLI.exe");
        return false;
    }
    while (WaitForSingleObject(pi.hProcess, 500) == WAIT_TIMEOUT) {
        if (cancel) TerminateProcess(pi.hProcess, 1);
        logProgress(logPath);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(log);
    if (cancel) return false;

    std::set<std::string> files;
    FILE* f = _wfopen((out + L"\\shaders.json").c_str(), L"rb");
    if (f) {
        std::string prefix = utf8(cur->dir + L"\\"), line;
        int c;
        while ((c = fgetc(f)) != EOF) {
            if (c != '\n') { line += (char)c; continue; }
            size_t p = line.find("\"Source\": \"");
            if (p != std::string::npos) {
                std::string v;
                for (size_t i = p + 11; i < line.size() && line[i] != '"'; i++) {
                    if (line[i] == '\\' && i + 1 < line.size()) i++;
                    v += line[i];
                }
                if (v.size() > prefix.size() && !_strnicmp(v.c_str(), prefix.c_str(), prefix.size()))
                    files.insert(v.substr(prefix.size()));
            }
            line.clear();
        }
        fclose(f);
    }
    removeTree(out);
    if (files.empty()) {
        // AnimeStudio needs the .NET runtime; without it Windows' launcher only prints a notice.
        bool noDotNet = readText(logPath).find("install or update .NET") != std::string::npos;
        fail(noDotNet ? L"Install the .NET 10 Runtime to use this app" : L"No shader files found. See work\\scan.log");
        return false;
    }
    FILE* list = _wfopen((exeDir() + L"\\shader_files_" + cur->id + L".txt").c_str(), L"wb");
    if (!list) { fail(L"Cannot save shader_files.txt"); return false; }
    fprintf(list, "version=%s\n", gameVersion(*cur).c_str());
    for (const std::string& s : files) fprintf(list, "%s\n", s.c_str());
    fclose(list);
    return true;
}

static bool extract(const wstring& work, const wstring& pack) {
    // The copy shipped in tools\ comes first. Otherwise AnimeStudio may sit beside this app's folder
    // or one level higher (when a zip makes its own folder).
    wstring up = exeDir().substr(0, exeDir().find_last_of(L'\\'));
    wstring cli = findFile(exeDir() + L"\\tools", L"AnimeStudio.CLI.exe", 2);
    if (cli.empty()) cli = findFile(up, L"AnimeStudio.CLI.exe", 4);
    if (cli.empty()) cli = findFile(up.substr(0, up.find_last_of(L'\\')), L"AnimeStudio.CLI.exe", 4);
    if (cli.empty()) { fail(L"AnimeStudio is missing: extract the whole zip, including the tools folder"); return false; }
    // Always look through the whole game: small patches add files without changing its version.
    // The list on disk is only this run's working file.
    if (!scanGame(cli, work)) return false;
    std::vector<wstring> files = gameFiles();
    if (files.empty()) { fail(L"No game files found"); return false; }

    update([&] { cur->st.phase = EXTRACTING; cur->st.total = (unsigned)files.size(); cur->st.step = 0; });
    FILE* out = _wfopen((pack + L".tmp").c_str(), L"wb");
    if (!out) { fail(L"Cannot write to the work folder"); return false; }

    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE log = CreateFileW((work + L"\\animestudio.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::set<std::string> seen;
    unsigned count = 0, failedFiles = 0;
    for (size_t i = 0; i < files.size() && !cancel; i++) {
        wstring raw = work + L"\\raw";
        removeTree(raw);
        CreateDirectoryW(raw.c_str(), nullptr);
        PROCESS_INFORMATION pi;
        wstring args = L"\"" + files[i] + L"\" \"" + raw +
                       L"\" --game " + cur->studio + L" --types Shader:Export" +
                       (wcscmp(cur->id, L"sr") ? L"" : L" UnknownType:Export") + L" --export_type Raw --group_assets BySource";
        if (!launch(cli, args, cli.substr(0, cli.find_last_of(L'\\')), log, pi)) {
            fail(L"Could not start AnimeStudio.CLI.exe");
            break;
        }
        while (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT)
            if (cancel) TerminateProcess(pi.hProcess, 1);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code) failedFiles++;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Apart apart;
        collect(raw, out, seen, count, apart);
        collectLoose(out, seen, count, apart);
        removeTree(raw);
        update([&] { cur->st.step = (unsigned)i + 1; cur->st.shaders = count; });
    }
    CloseHandle(log);
    fclose(out);
    if (cancel || cur->st.phase == FAILED_) return false;
    if (!count) {
        fail(failedFiles ? L"AnimeStudio failed. See work\\animestudio.log" : L"No DirectX 11 shaders found");
        return false;
    }
    update([&] { cur->st.errors = failedFiles; });
    return MoveFileExW((pack + L".tmp").c_str(), pack.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

// ---------------------------------------------------------------- last result
static std::string driverVersion() {
    worker::Com<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)factory.out()))) return "unknown";
    worker::Com<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.out()) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        LARGE_INTEGER v;
        if (d.VendorId == 0x10DE && SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
            return std::to_string(v.QuadPart);
    }
    return "unknown";
}

static void saveResult() {
    State s;
    update([&] { s = cur->st; });
    cur->compiledGame = gameVersion(*cur);
    cur->compiledDriver = driverVersion();
    cur->outdated = 0;
    FILE* f = _wfopen((dataDir() + L"\\state" + suffix(*cur) + L".txt").c_str(), L"wb");
    if (!f) return;
    fprintf(f, "%s\n%s\n%u %u %.1f %lu %u\n", cur->compiledGame.c_str(), cur->compiledDriver.c_str(), s.shaders, s.errors,
            s.cacheMB, (unsigned long)s.elapsed, s.skipped);
    fclose(f);
}

static void loadResult(Game& m) {
    std::string t = readText(dataDir() + L"\\state" + suffix(m) + L".txt");
    size_t a = t.find('\n'), b = a == std::string::npos ? a : t.find('\n', a + 1);
    State s;
    unsigned long ms = 0;
    if (b != std::string::npos &&
        sscanf(t.c_str() + b + 1, "%u %u %lf %lu %u", &s.shaders, &s.errors, &s.cacheMB, &ms, &s.skipped) >= 4) {
        m.compiledGame = t.substr(0, a);
        m.compiledDriver = t.substr(a + 1, b - a - 1);
        s.phase = DONE;
        s.elapsed = ms;
        s.started = 1;
    }
    update([&] { m.st = s; });
}

static void checkUpdates() {
    static DWORD lastCheck = 0;
    static std::string driver;
    if (lastCheck && GetTickCount() - lastCheck < 3000) return;
    lastCheck = GetTickCount();
    if (driver.empty()) driver = driverVersion();  // a new driver needs a restart of this app or of Windows
    for (Game& m : games) {
        if (m.compiledGame.empty() || !added(m)) m.outdated = 0;
        else if (gameVersion(m) != m.compiledGame) m.outdated = 1;
        else m.outdated = driver != m.compiledDriver ? 2 : 0;
    }
}

// ---------------------------------------------------------------- compiling
static void compileAll(const wstring& work, const wstring& pack) {
    wchar_t self[32768];
    GetModuleFileNameW(nullptr, self, 32768);
    wstring host = work + L"\\" + cur->exe;
    if (!CopyFileW(self, host.c_str(), FALSE)) { fail(L"Could not create the compile process"); return; }

    DeleteFileW((work + L"\\skipped.txt").c_str());
    removeTree(work + L"\\skipped");
    unsigned long long before = cacheSize();
    unsigned next = 0, crashes = 0, errors = 0, readErrors = cur->st.errors;
    bool finished = false;
    update([&] { cur->st.phase = COMPILING; cur->st.total = cur->st.shaders; cur->st.step = 0; cur->st.errors = readErrors; cur->st.skipped = 0; });

    while (!finished && !cancel && crashes < 20) {
        SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
        HANDLE rd, wr;
        CreatePipe(&rd, &wr, &sa, 1 << 16);
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        PROCESS_INFORMATION pi;
        wstring args = L"--warm \"" + pack + L"\" " + std::to_wstring(next);
        bool ok = launch(host, args, work, wr, pi);
        CloseHandle(wr);
        if (!ok) { CloseHandle(rd); fail(L"Could not start the compile process"); return; }

        std::string buf;
        unsigned last = next, childErrors = 0;
        for (;;) {
            if (cancel) TerminateProcess(pi.hProcess, 1);
            DWORD avail = 0;
            if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;
            if (!avail) { Sleep(30); continue; }
            char tmp[4096];
            DWORD got = 0;
            if (!ReadFile(rd, tmp, sizeof tmp, &got, nullptr) || !got) break;
            buf.append(tmp, got);
            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                unsigned a = 0, b = 0;
                if (sscanf(buf.c_str(), "AT %u %u", &a, &b) == 2) { last = a; childErrors = b; }
                else if (sscanf(buf.c_str(), "DONE %u %u", &a, &b) == 2) { last = a; childErrors = b; finished = true; }
                buf.erase(0, nl + 1);
            }
            update([&] { cur->st.step = last; cur->st.skipped = errors + childErrors; });
        }
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(rd);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        errors += childErrors;
        if (!finished && !cancel) {
            if (code >= 2 && code <= 6) {
                fail(L"DirectX 11 could not start (code " + std::to_wstring(code) + L")");
                return;
            }
            crashes++;  // skip the shader that stopped the process
            errors++;
            next = last + 1;
            if (FILE* f = _wfopen((work + L"\\skipped.txt").c_str(), L"ab")) {
                fprintf(f, "shader %u: the compile process stopped, code 0x%08lX\n", last, (unsigned long)code);
                fclose(f);
            }
            update([&] { cur->st.skipped = errors; });
        }
    }
    if (cancel) return;
    if (!finished) { fail(L"The compile process stopped too many times"); return; }
    Sleep(2000);
    unsigned long long after = cacheSize();
    update([&] {
        // A few rejected shaders only mean those are built by the game itself later, as without this app.
        // Many of them point to a real problem, so then they count as errors.
        if (errors > cur->st.shaders / 1000 + 1) {
            cur->st.errors = readErrors + errors;
            cur->st.skipped = 0;
        }
        cur->st.phase = DONE;
        cur->st.cacheMB = after > before ? (after - before) / 1048576.0 : 0;
        cur->st.elapsed = GetTickCount() - cur->st.started;
    });
    saveResult();
}

static DWORD WINAPI job(void*) {
    wstring work = exeDir() + L"\\work";
    CreateDirectoryW(work.c_str(), nullptr);
    // Older versions left Genshin's files directly in work\; they are only temporary.
    for (const wchar_t* old : {L"shaders.bin", L"GenshinImpact.exe", L"animestudio.log", L"scan.log"})
        DeleteFileW((work + L"\\" + old).c_str());
    work += L"\\" + wstring(cur->id);  // each game has its own folder
    CreateDirectoryW(work.c_str(), nullptr);
    wstring pack = work + L"\\shaders.bin";
    if (gameRunning(*cur)) fail(L"Close " + wstring(cur->name) + L" first");
    else if (extract(work, pack) && !cancel) compileAll(work, pack);
    // Only the logs stay: the pack and the compile process are rebuilt every time, and NVIDIA keeps
    // its cache elsewhere.
    DeleteFileW(pack.c_str());
    DeleteFileW((pack + L".tmp").c_str());
    DeleteFileW((work + L"\\" + cur->exe).c_str());
    removeTree(work + L"\\raw");
    removeTree(work + L"\\scan");
    if (cancel) loadResult(*cur);
    update([&] { if (cur->st.phase == FAILED_) cur->st.elapsed = GetTickCount() - cur->st.started; });
    busy = false;
    return 0;
}

static void startJob(Game& m) {
    if (busy.exchange(true)) return;
    cancel = false;
    cur = &m;
    update([&] { m.st = State(); m.st.phase = EXTRACTING; m.st.started = GetTickCount(); });
    CloseHandle(CreateThread(nullptr, 0, job, nullptr, 0, nullptr));
}

// ---------------------------------------------------------------- adding games
static void saveGames() {
    FILE* f = _wfopen((dataDir() + L"\\games.txt").c_str(), L"wb");  // one "id=folder" per line, UTF-8
    if (!f) return;
    for (const Game& m : games)
        if (!m.dir.empty()) fprintf(f, "%s=%s\n", utf8(m.id).c_str(), utf8(m.dir).c_str());
    fclose(f);
}

static void loadGames() {
    std::string all = readText(dataDir() + L"\\games.txt") + "\n", line;
    for (char c : all) {
        if (c == '\r') continue;
        if (c != '\n') { line += c; continue; }
        size_t eq = line.find('=');
        if (eq != std::string::npos)
            for (Game& m : games)
                if (utf8(m.id) == line.substr(0, eq)) m.dir = wide(line.substr(eq + 1));
        line.clear();
    }
}

static std::vector<wstring> subfolders(const wstring& dir) {
    std::vector<wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            out.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// The game folder, if it is `dir` itself or one of its direct subfolders.
static wstring gameIn(const Game& m, const wstring& dir) {
    if (exists(dir + L"\\" + m.exe)) return dir;
    for (const wstring& sub : subfolders(dir))
        if (exists(sub + L"\\" + m.exe)) return sub;
    return L"";
}

static wstring regString(HKEY key, const wchar_t* value) {
    wchar_t buf[2048] = L"";
    DWORD size = sizeof buf - sizeof(wchar_t), type = 0;
    if (RegQueryValueExW(key, value, nullptr, &type, (BYTE*)buf, &size) != ERROR_SUCCESS || type != REG_SZ) return L"";
    return buf;
}

static std::vector<wstring> regSubkeys(HKEY key) {
    std::vector<wstring> out;
    wchar_t name[256];
    for (DWORD i = 0;; i++) {
        DWORD n = 256;
        if (RegEnumKeyExW(key, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) return out;
        out.push_back(name);
    }
}

// Every folder HoYoPlay has recorded: HKCU\Software\<publisher>\HYP\<version>\<game>\GameInstallPath.
// Read only; the launcher's version number changes, so all of them are looked at.
static std::vector<wstring> launcherFolders() {
    std::vector<wstring> out;
    for (const wchar_t* root : {L"Software\\Cognosphere\\HYP", L"Software\\miHoYo\\HYP"}) {
        HKEY base;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, root, 0, KEY_READ, &base) != ERROR_SUCCESS) continue;
        for (const wstring& version : regSubkeys(base)) {
            HKEY v;
            if (RegOpenKeyExW(base, version.c_str(), 0, KEY_READ, &v) != ERROR_SUCCESS) continue;
            for (const wstring& game : regSubkeys(v)) {
                HKEY k;
                if (RegOpenKeyExW(v, game.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
                wstring path = regString(k, L"GameInstallPath");
                for (wchar_t& c : path) if (c == L'/') c = L'\\';
                while (!path.empty() && path.back() == L'\\') path.pop_back();
                if (!path.empty()) out.push_back(path);
                RegCloseKey(k);
            }
            RegCloseKey(v);
        }
        RegCloseKey(base);
    }
    return out;
}

// Installed folder of each game, or empty. Looks at the launcher's records first, then next to
// the games it (or the person) already knows about, where HoYoPlay usually installs the others.
static std::vector<wstring> findInstalled() {
    std::vector<wstring> places = launcherFolders();
    for (const Game& m : games)
        if (added(m)) places.push_back(m.dir);
    size_t n = places.size();
    for (size_t i = 0; i < n; i++) {
        size_t slash = places[i].find_last_of(L'\\');
        if (slash != wstring::npos && slash > 2) places.push_back(places[i].substr(0, slash));
    }
    std::vector<wstring> found(GAMES);
    for (int i = 0; i < GAMES; i++)
        for (size_t p = 0; p < places.size() && found[i].empty(); p++) found[i] = gameIn(games[i], places[p]);
    return found;
}

// ---------------------------------------------------------------- interface
static int dpi = 96;
static int S(int v) { return MulDiv(v, dpi, 96); }
static RECT R(int x, int y, int w, int h) { return {S(x), S(y), S(x + w), S(y + h)}; }
// Unscaled layout: a toolbar, then one card per added game.
static const int WIDTH = 960, MIN_WIDTH = 760, MIN_HEIGHT = 260, TOP = 56, CARD = 164;
static int viewW = WIDTH;  // current client width, unscaled
static int scrollY = 0;    // how far the cards are scrolled, unscaled
static int rowY(int row) { return TOP + row * CARD - scrollY; }
static const RECT libButton = {12, 12, 152, 46};
static std::vector<int> visibleGames() {
    std::vector<int> v;
    for (int i = 0; i < GAMES; i++)
        if (!games[i].dir.empty()) v.push_back(i);
    return v;
}
static int height() {
    int n = (int)visibleGames().size();
    return TOP + (n ? n : 1) * CARD + 30;
}
static RECT apiRect(int row) { return R(148, rowY(row) + 34, 160, 34); }
static RECT buttonRect(int row) { return R(148, rowY(row) + 78, 160, 34); }
static RECT menuRect(int row) { return R(viewW - 48, rowY(row) + 8, 28, 22); }

static void box(HDC dc, RECT r, COLORREF fill, COLORREF edge, int radius) {
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, S(radius), S(radius));
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}
static void text(HDC dc, const wstring& s, RECT r, int size, COLORREF color, bool bold = false, UINT align = DT_LEFT) {
    HFONT f = CreateFontW(-S(size), 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                          CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    SetTextColor(dc, color);
    DrawTextW(dc, s.c_str(), -1, &r, align | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, of);
    DeleteObject(f);
}
static wstring duration(DWORD ms) {
    DWORD s = ms / 1000;
    return std::to_wstring(s / 60) + L"m " + (s % 60 < 10 ? L"0" : L"") + std::to_wstring(s % 60) + L"s";
}

static const COLORREF cardColor = RGB(27, 32, 41), lineColor = RGB(40, 46, 58), white = RGB(232, 236, 242),
                      grey = RGB(139, 147, 161), blue = RGB(90, 180, 255), green = RGB(86, 212, 150),
                      amber = RGB(243, 181, 63), red = RGB(240, 105, 105);

// The game's own icon, read from its installed exe (nothing is copied into this app). Null if it has none.
static HICON gameIcon(const Game& m) {
    static wstring from[GAMES];
    static HICON icon[GAMES];
    int i = (int)(&m - games);
    wstring exe = m.dir + L"\\" + m.exe;
    if (from[i] != exe) {
        if (icon[i]) DestroyIcon(icon[i]);
        icon[i] = nullptr;
        UINT id;
        if (PrivateExtractIconsW(exe.c_str(), 0, S(66), S(66), &icon[i], &id, 1, 0) != 1) icon[i] = nullptr;
        from[i] = exe;
    }
    return icon[i];
}

static void paintCard(HDC dc, Game& m, int row) {
    State s;
    update([&] { s = m.st; });
    int y = rowY(row);
    int bar = viewW - 464;  // the right-hand column grows with the window
    box(dc, R(12, y, viewW - 24, 152), cardColor, lineColor, 14);
    if (HICON picture = added(m) ? gameIcon(m) : nullptr) {
        DrawIconEx(dc, S(47), S(y + 34), picture, S(66), S(66), 0, nullptr, DI_NORMAL);
    } else {
        box(dc, R(47, y + 34, 66, 66), m.icon, m.icon, 12);
        text(dc, m.initials, R(47, y + 34, 66, 66), 20, white, true, DT_CENTER);
    }
    text(dc, m.name, R(16, y + 104, 128, 18), 11, white, true, DT_CENTER);
    // Graphics API. Only DirectX 11 works today; the menu lists what is planned.
    box(dc, apiRect(row), RGB(18, 21, 27), lineColor, 8);
    text(dc, L"DirectX 11", R(162, y + 34, 116, 34), 13, white);
    {  // chevron, drawn so it does not depend on the font
        HPEN pen = CreatePen(PS_SOLID, S(2), grey);
        HGDIOBJ old = SelectObject(dc, pen);
        POINT v[3] = {{S(286), S(y + 49)}, {S(291), S(y + 54)}, {S(296), S(y + 49)}};
        Polyline(dc, v, 3);
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    text(dc, L"\x00B7\x00B7\x00B7", menuRect(row), 16, grey, true, DT_CENTER);

    bool working = s.phase == SCANNING || s.phase == EXTRACTING || s.phase == COMPILING;
    bool has = added(m);
    bool stale = s.phase == DONE && m.outdated;
    bool locked = busy && &m != cur;  // another game is compiling
    bool first = has && !locked && (s.phase == IDLE || stale);
    box(dc, buttonRect(row), first ? blue : cardColor, first ? blue : lineColor, 8);
    text(dc, working ? L"Cancel" : s.phase == IDLE ? L"Compile" : L"Recompile", buttonRect(row), 13,
         first ? RGB(14, 18, 24) : has && !locked ? white : grey, false, DT_CENTER);

    text(dc, L"Shaders", R(318, y + 46, 100, 18), 11, grey, false, DT_CENTER);
    text(dc, s.shaders ? std::to_wstring(s.shaders) : L"--", R(318, y + 66, 100, 34), 24, white, true, DT_CENTER);

    wstring status = m.tested ? L"Not compiled" : L"Not compiled (experimental: not tested yet)";
    COLORREF color = grey;
    double frac = 0;
    if (!has) {
        status = L"Game not found. Remove it with \x00B7\x00B7\x00B7 and add it again";
        color = amber;
    } else if (s.phase == SCANNING) {
        status = L"Finding shader files " + std::to_wstring(s.step) + L" / " +
                 std::to_wstring(s.total);
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (s.phase == EXTRACTING) {
        status = L"Reading game files " + std::to_wstring(s.step) + L" / " + std::to_wstring(s.total);
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (s.phase == COMPILING) {
        status = L"Compiling " + std::to_wstring(s.step) + L" / " + std::to_wstring(s.total);
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (stale) {
        status = m.outdated == 1 ? L"Game updated: recompile needed" : L"NVIDIA driver updated: recompile needed";
        color = amber;
    } else if (s.phase == DONE) {
        status = s.errors ? L"Completed with errors" : L"Compiled";
        color = s.errors ? amber : green;
        frac = 1;
    } else if (s.phase == FAILED_) {
        status = s.message;
        color = red;
    }
    text(dc, status, R(430, y + 34, bar - 72, 22), 13, color, true);
    text(dc, std::to_wstring((int)(frac * 100)) + L"%", R(viewW - 100, y + 34, 66, 22), 12, white, false, DT_RIGHT);
    box(dc, R(430, y + 66, bar, 8), lineColor, lineColor, 8);
    if (frac > 0) box(dc, R(430, y + 66, (int)(bar * frac), 8), color, color, 8);

    DWORD ms = working ? GetTickCount() - s.started : s.elapsed;
    text(dc, L"Time: " + (s.started ? duration(ms) : wstring(L"--")), R(430, y + 88, bar * 27 / 100 - 4, 18), 11, grey);
    wchar_t mb[64] = L"--";
    if (s.cacheMB >= 0) swprintf(mb, 64, L"%.1f MB", s.cacheMB);
    text(dc, L"New cache: " + wstring(mb), R(430 + bar * 27 / 100, y + 88, bar * 39 / 100 - 4, 18), 11, grey);
    wstring tally = L"Errors: " + std::to_wstring(s.errors);
    if (s.skipped) tally += L"  \x00B7  Skipped: " + std::to_wstring(s.skipped);
    text(dc, tally, R(430 + bar * 66 / 100, y + 88, bar * 34 / 100, 18), 11, s.errors ? amber : grey);
    text(dc, m.dir, R(430, y + 120, bar, 18), 11, grey);
}

static void paint(HDC dc, RECT client) {
    HBRUSH bg = CreateSolidBrush(RGB(18, 21, 27));
    FillRect(dc, &client, bg);
    SetBkMode(dc, TRANSPARENT);
    std::vector<int> shown = visibleGames();
    if (shown.empty()) {
        box(dc, R(12, TOP, viewW - 24, 152), cardColor, lineColor, 14);
        text(dc, L"No games yet. Use Game library to find the games installed with HoYoPlay.",
             R(24, TOP, viewW - 48, 152), 13, grey, false, DT_CENTER);
    }
    for (size_t row = 0; row < shown.size(); row++) paintCard(dc, games[shown[row]], (int)row);
    text(dc, L"Close the game before compiling.", R(16, height() - 26 - scrollY, viewW - 32, 18), 11, grey);
    // The toolbar stays put: cards scroll underneath it.
    RECT top = {0, 0, client.right, S(TOP - 4)};
    FillRect(dc, &top, bg);
    DeleteObject(bg);
    auto toolbar = [&](const RECT& u, const wchar_t* label) {
        RECT r = R(u.left, u.top, u.right - u.left, u.bottom - u.top);
        box(dc, r, cardColor, lineColor, 8);
        text(dc, label, r, 13, white, false, DT_CENTER);
    };
    toolbar(libButton, L"Game library");
}

// Recomputes the layout width and the scroll bar after a resize, a scroll or a change of games.
static void layout(HWND h, int scrollTo) {
    static bool inside = false;  // showing or hiding the scroll bar sends WM_SIZE again
    if (inside) return;
    inside = true;
    for (int pass = 0; pass < 2; pass++) {
        RECT rc;
        GetClientRect(h, &rc);
        int page = MulDiv(rc.bottom, 96, dpi);
        int most = height() > page ? height() - page : 0;
        scrollY = scrollTo < 0 ? 0 : scrollTo > most ? most : scrollTo;
        SCROLLINFO si = {};
        si.cbSize = sizeof si;
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMax = height() - 1;
        si.nPage = page;
        si.nPos = scrollY;
        SetScrollInfo(h, SB_VERT, &si, TRUE);
        GetClientRect(h, &rc);
        viewW = MulDiv(rc.right, 96, dpi);
    }
    inside = false;
    InvalidateRect(h, nullptr, FALSE);
}

// Makes the window taller if new cards need it, within the screen; the width stays as the person left it.
static void fit(HWND h) {
    if (!IsZoomed(h)) {
        RECT now, want = {0, 0, 0, S(height())}, area;
        GetWindowRect(h, &now);
        AdjustWindowRect(&want, (DWORD)GetWindowLongPtrW(h, GWL_STYLE) & ~WS_VSCROLL, FALSE);
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
        int tall = want.bottom - want.top, most = area.bottom - area.top;
        if (tall > most) tall = most;
        if (tall > now.bottom - now.top)
            SetWindowPos(h, nullptr, 0, 0, now.right - now.left, tall, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    layout(h, scrollY);
}

static void setGame(HWND owner, Game& m, const wstring& dir) {
    if (busy && &m == cur) return;
    bool changed = m.dir != dir;
    m.dir = dir;
    if (changed) loadResult(m);
    saveGames();
    fit(owner);
}

static void openLibrary(HWND owner) {
    std::vector<wstring> found = findInstalled();
    HMENU menu = CreatePopupMenu();
    int fresh = 0;
    for (int i = 0; i < GAMES; i++) {
        bool have = added(games[i]);
        wstring label = games[i].name;
        if (have) label += L"   (added)";
        else if (found[i].empty()) label += L"   (not found)";
        else label += L"   -   " + found[i], fresh++;
        AppendMenuW(menu, MF_STRING | (have || found[i].empty() ? MF_GRAYED : 0), i + 1, label.c_str());
    }
    if (fresh > 1) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 100, L"Add all");
    }
    POINT p = {S(libButton.left), S(libButton.bottom)};
    ClientToScreen(owner, &p);
    int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
    for (int i = 0; i < GAMES; i++)
        if ((pick == i + 1 || pick == 100) && !found[i].empty() && !added(games[i])) setGame(owner, games[i], found[i]);
}

static void apiMenu(HWND owner, int row) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_CHECKED, 1, L"DirectX 11");
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 2, L"DirectX 12   (soon)");
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 3, L"Vulkan   (soon)");
    RECT r = apiRect(row);
    POINT p = {r.left, r.bottom};
    ClientToScreen(owner, &p);
    TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
}

static void gameMenu(HWND owner, Game& m, int row) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Open game folder");
    AppendMenuW(menu, MF_STRING | (busy && &m == cur ? MF_GRAYED : 0), 2, L"Remove from this app");
    RECT r = menuRect(row);
    POINT p = {r.left, r.bottom};
    ClientToScreen(owner, &p);
    int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
    if (pick == 1) ShellExecuteW(owner, L"open", m.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (pick == 2) {  // forgets the folder only; nothing is deleted
        m.dir.clear();
        saveGames();
        fit(owner);
    }
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER: checkUpdates(); InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: layout(h, scrollY); return 0;
    case WM_GETMINMAXINFO: {
        RECT r = {0, 0, S(MIN_WIDTH), S(MIN_HEIGHT)};
        AdjustWindowRect(&r, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), FALSE);
        ((MINMAXINFO*)l)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_MOUSEWHEEL: layout(h, scrollY - GET_WHEEL_DELTA_WPARAM(w) * 60 / WHEEL_DELTA); return 0;
    case WM_VSCROLL: {
        SCROLLINFO si = {};
        si.cbSize = sizeof si;
        si.fMask = SIF_ALL;
        GetScrollInfo(h, SB_VERT, &si);
        int to = scrollY, what = LOWORD(w);
        if (what == SB_LINEUP) to -= 40;
        else if (what == SB_LINEDOWN) to += 40;
        else if (what == SB_PAGEUP) to -= (int)si.nPage;
        else if (what == SB_PAGEDOWN) to += (int)si.nPage;
        else if (what == SB_THUMBTRACK || what == SB_THUMBPOSITION) to = si.nTrackPos;
        layout(h, to);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        paint(mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT p = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        RECT lib = R(libButton.left, libButton.top, 140, 34);
        if (PtInRect(&lib, p)) openLibrary(h);
        else if (p.y >= S(TOP - 4)) {  // nothing under the toolbar is clickable
            std::vector<int> shown = visibleGames();
            for (size_t row = 0; row < shown.size(); row++) {
                Game& game = games[shown[row]];
                RECT b = buttonRect((int)row), dots = menuRect((int)row), api = apiRect((int)row);
                if (PtInRect(&dots, p)) gameMenu(h, game, (int)row);
                else if (PtInRect(&api, p)) apiMenu(h, (int)row);
                else if (PtInRect(&b, p)) {
                    if (busy && &game == cur) cancel = true;
                    else if (!busy && added(game)) startJob(game);
                } else continue;
                break;
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 4 && !wcscmp(argv[1], L"--warm")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        return worker::run(argv[2], (unsigned)_wtoi(argv[3]));
    }
    InitializeCriticalSection(&lock);
    SetProcessDPIAware();
    HDC screen = GetDC(nullptr);
    dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);

    CoInitialize(nullptr);
    loadGames();
    for (Game& m : games)
        if (!m.dir.empty()) loadResult(m);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"CacheSmith";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    DWORD style = WS_OVERLAPPEDWINDOW;
    RECT r = {0, 0, S(WIDTH), S(height())};
    AdjustWindowRect(&r, style, FALSE);
    window = CreateWindowW(wc.lpszClassName, L"CacheSmith v1.0", style, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    RECT area, placed;  // never start taller than the screen; the rest is reached by scrolling
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    GetWindowRect(window, &placed);
    if (placed.bottom - placed.top > area.bottom - area.top)
        SetWindowPos(window, nullptr, placed.left, area.top, placed.right - placed.left, area.bottom - area.top,
                     SWP_NOZORDER);
    layout(window, 0);
    ShowWindow(window, SW_SHOW);
    SetTimer(window, 1, 150, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
