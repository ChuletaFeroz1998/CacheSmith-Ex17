#define APP_TITLE L"CacheSmith v1.01 (experimental 4)"
// CacheSmith: test build. Extracts the DirectX 11 shaders of HoYoverse games through
// AnimeStudio.CLI (a separate program) and compiles them into the driver cache.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <wincodec.h>
#include <commdlg.h>
#include <atomic>
#include <functional>
#include <set>
#include <map>
#include <string>
#include <vector>
#include "unity_blob.h"
#include "unity_files.h"
#include "d3ds.h"
#include "worker.h"
#include "unreal_plan.h"
#include "red_rays.h"
#include "frost_rays.h"
#include "riot.h"
#include "nier.h"
#include "worker12.h"
#include "tank_plan.h"
#include "walk_plan.h"
#include "stutter.h"
#include "workervk.h"
#include "dx9.h"
#include "xnb.h"
#include "source.h"
#include "dx9_any.h"
#include "vac.h"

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

// NVIDIA doubles the size of its .nvph files when they fill up; how much of them is in use is written at the beginning.
static unsigned long long usedSize(const wstring& file, unsigned long long size) {
    if (file.size() < 5 || _wcsicmp(file.c_str() + file.size() - 5, L".nvph")) return size;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return size;
    unsigned long long head[2] = {};
    DWORD got = 0;
    bool ok = ReadFile(h, head, sizeof head, &got, nullptr) && got == sizeof head;
    CloseHandle(h);
    return ok && head[1] && head[1] < size ? head[1] : size;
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
        else total += usedSize(dir + L"\\" + fd.cFileName, ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}

static unsigned long long cacheSize() {
    wchar_t local[MAX_PATH] = L"", profile[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    return folderSize(wstring(local) + L"\\NVIDIA\\DXCache") + folderSize(wstring(local) + L"\\NVIDIA\\GLCache") +  // GLCache: Vulkan
           folderSize(wstring(profile) + L"\\AppData\\LocalLow\\NVIDIA\\PerDriverVersion\\DXCache") + folderSize(d3ds::root());  // the last one: from driver 621.01 on
}

// ---------------------------------------------------------------- state
enum Phase { IDLE, SCANNING, EXTRACTING, COMPILING, DONE, FAILED_, ANALYZING, PLANNED, COMPARING };
struct State {
    Phase phase = IDLE;
    unsigned step = 0, total = 0, shaders = 0, errors = 0, skipped = 0;
    double cacheMB = -1;
    DWORD started = 0, elapsed = 0;
    bool rays = false;  // compiling the ray tracing
    wstring message;  // why it failed, the plan's summary, or a remark on a finished result
};

struct Game {
    const wchar_t *id, *name, *initials, *exe, *data, *studio;  // studio = AnimeStudio's --game value
    COLORREF icon;
    bool tested;
    const wchar_t* paks;    // Unreal Engine games: folder of the .pak files. Null for the Unity ones.
    const wchar_t* folder;  // name of its folder in a Steam library, or null
    const wchar_t* host;    // the process that draws, when it is not `exe`
    const wchar_t* engine;  // games found by their engine: its version, such as 5.2; else null
    const wchar_t* blocked; // why it cannot be compiled yet, or null
    wstring dir;  // empty until the person adds the game
    State st;
    int api;  // Unreal games: 11, 12, or 0 if the person has not said which one they play with (taken as 12)
    std::string compiledGame, compiledDriver;  // what the last result was built with
    int outdated;                              // 0 no, 1 game updated, 2 driver updated, 3 its cache was deleted, 4 Epic's overlay turned on or off
    int mode;  // Fortnite: 0 = its Normal mode, 1 = Performance, both in DirectX 12
    bool nine;           // DirectX 9, through DXVK
    const wchar_t* bin;  // DirectX 9: the folder it loads d3d9.dll from, if it is not the exe's, from there
    const wchar_t* newer;  // DirectX 9: the later DirectX it can also use, or null
};
// Room for the games below and for the ones found by their engine, added at the end. They never move: the
// compiling thread keeps a pointer to its game.
static const int MAX_GAMES = 64;
static Game games[MAX_GAMES] = {
    {L"gi", L"Genshin Impact", L"GI", L"GenshinImpact.exe", L"GenshinImpact_Data", L"GI", RGB(31, 110, 94), true, nullptr, nullptr, nullptr, nullptr, nullptr},
    {L"sr", L"Honkai: Star Rail", L"SR", L"StarRail.exe", L"StarRail_Data", L"SR", RGB(72, 66, 140), true, nullptr, nullptr, nullptr, nullptr, nullptr},
    {L"zzz", L"Zenless Zone Zero", L"ZZ", L"ZenlessZoneZero.exe", L"ZenlessZoneZero_Data", L"ZZZ", RGB(150, 92, 30), true, nullptr, nullptr, nullptr, nullptr, nullptr},
    {L"sb", L"Stellar Blade", L"SB", L"SB.exe", L"", L"", RGB(60, 84, 120), true, L"SB\\Content\\Paks", L"StellarBlade", L"SB-Win64-Shipping.exe", nullptr, nullptr},
};
static int GAMES = 4;
struct AllGames { Game* begin() const { return games; } Game* end() const { return games + GAMES; } };
static Game* cur = &games[0];  // the game being compiled (only one at a time)
static CRITICAL_SECTION lock;
static std::atomic<bool> cancel{false}, busy{false};
static HWND window;
static int dpi = 96;
static int S(int v) { return MulDiv(v, dpi, 96); }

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
// Unreal games that do not use what is compiled ahead in DirectX 12: the driver keeps their own shaders under other
// keys, for a reason not known yet. By project folder, which does not change with the name of the game's folder.
// Unity games found by their engine: their files are read directly, without AnimeStudio.
static bool plainUnity(const Game& m) { return !m.paks && &m >= games + 4 && !m.engine; }
static bool isSims(const Game& m) { return m.engine && !wcscmp(m.engine, L"Sims 4"); }  // The Sims 4: its DirectX 11 shaders are inside its exe
// Games without a working DirectX 11 mode: Mortal Shell 2 (reported by the user) and The First Descendant (it only
// brings shader model 6 shaders).
static bool isRe(const Game& m) { return m.engine && !wcscmp(m.engine, L"RE"); }  // RE Engine: Resident Evil 4
static bool isPoe2(const Game& m) { return m.engine && !wcscmp(m.engine, L"PoE2"); }  // Path of Exile 2
static bool isRed(const Game& m) { return m.engine && !wcscmp(m.engine, L"RED 4"); }  // Cyberpunk 2077
static bool isMessiah(const Game& m) { return m.engine && !wcscmp(m.engine, L"Messiah"); }  // Where Winds Meet
// Where Winds Meet keeps its shaders packed and encrypted, and leaves them readable in a folder for each version of DirectX the
// first time it is opened with it. True if that has not happened yet.
static bool notOpened(const Game& m, int api) {
    if (!isMessiah(m) || m.dir.empty()) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((m.dir + L"\\LocalData\\Cache\\LocalShaders\\" + (api == 11 ? L"dx11" : L"dx12") + L"\\*.cache").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    FindClose(h);
    return false;
}
static bool isFrost(const Game& m) { return m.engine && !wcscmp(m.engine, L"Frostbite"); }  // Battlefield V
static bool isStingray(const Game& m) { return m.engine && !wcscmp(m.engine, L"Stingray"); }  // Helldivers 2
static bool isHalo(const Game& m) { return m.engine && !wcscmp(m.engine, L"Slipspace"); }  // Halo Infinite
static bool ownList(const Game& m) { return isRed(m) || isMessiah(m) || isFrost(m) || isStingray(m) || isHalo(m); }  // an engine of their own, in DirectX 12, with nothing to search
static bool isKeen(const Game& m) { return m.engine && !wcscmp(m.engine, L"Keen"); }  // Enshrouded: Vulkan
static bool isSource(const Game& m) { return m.engine && !wcscmp(m.engine, L"Source"); }  // Black Mesa, Garry's Mod, Left 4 Dead 2...
static bool isGmod(const Game& m) { return isSource(m) && m.host && !_wcsicmp(m.host, L"gmod_win64.exe"); }
static bool ownDxvk(const Game& m) { return isSource(m) && m.host && !_wcsicmp(m.host, L"bms.exe"); }  // Black Mesa brings a DXVK
static bool isUnity9(const Game& m) { return m.engine && !wcscmp(m.engine, L"Unity 5"); }  // an old Unity game made for DirectX 9
static bool isXna(const Game& m) { return m.engine && !wcscmp(m.engine, L"XNA"); }  // Terraria
static bool isDx9(const Game& m) { return m.nine; }  // any engine, through DXVK
static wstring localData() { wchar_t v[MAX_PATH] = L""; GetEnvironmentVariableW(L"LOCALAPPDATA", v, MAX_PATH); return v; }
static bool isFortnite(const Game& m) { return m.paks && !_wcsnicmp(m.paks, L"FortniteGame\\", 13); }  // the card has its modes instead of the version of DirectX
static bool isRiot(const Game& m) { return m.engine && !wcscmp(m.engine, L"Riot"); }  // League of Legends: DirectX 11
static bool isNier(const Game& m) { return m.engine && !wcscmp(m.engine, L"PlatinumGames"); }  // NieR:Automata: DirectX 11
static bool isTank(const Game& m) { return m.engine && !wcscmp(m.engine, L"Tank"); }  // Overwatch, from Steam: DirectX 11 for now
static bool isPubg(const Game& m) { return m.engine && !wcscmp(m.engine, L"TslGame"); }  // PUBG: an Unreal 4.16 read without its lists of files
static bool isOwn11(const Game& m) { return isRiot(m) || isNier(m) || isTank(m) || isPubg(m); }  // an engine of their own, in DirectX 11
// Unreal before 4.26: DirectX 11 is its normal mode, and how it uses DirectX 12 is not known here.
// Resident Evil 2, 3 and 7 without ray tracing (Steam's older branch, "non-RT"): no D3D12\D3D12Core.dll beside the exe. Their
// DirectX 12 mode draws wrong (seen in RE3, without the recorder), so only DirectX 11.
static bool reOld(const Game& m) {
    if (!isRe(m) || !m.host || exists(m.dir + L"\\D3D12\\D3D12Core.dll")) return false;
    for (const wchar_t* e : {L"re2.exe", L"re3.exe", L"re7.exe"}) if (!_wcsicmp(m.host, e)) return true;
    return false;
}
static bool only11(const Game& m) {
    int a = 0, b = 0;
    return isOwn11(m) || reOld(m) || (m.paks && m.engine && swscanf(m.engine, L"%d.%d", &a, &b) == 2 && a == 4 && b < 26);
}
static bool only12(const Game& m) { return isRed(m) || isStingray(m) || isHalo(m) || isPoe2(m) || (isRe(m) && !reOld(m)) || isKeen(m) || isDx9(m) || isFortnite(m) || (m.paks && (!_wcsnicmp(m.paks, L"MortalShell2\\", 13) || !_wcsnicmp(m.paks, L"M1\\", 3))); }

static bool ignoresCache(const Game& m) {
    // By project folder, as {L"Project\\", exe or nullptr}. None now: Beast of Reincarnation was the last (see `savedMatch`).
    static const std::vector<std::pair<const wchar_t*, const wchar_t*>> list = {};
    if (!m.paks || m.api == 11) return false;
    for (auto& g : list) if (!_wcsnicmp(m.paks, g.first, wcslen(g.first)) && (!g.second || !_wcsicmp(m.host, g.second))) return true;
    return false;
}

static wstring hostFolder(const Game& m) {  // <game>\SB\Content\Paks -> <game>\SB\Binaries\Win64
    if (plainUnity(m)) return m.dir;  // next to the exe
    if (m.engine) {  // found by its engine: `exe` is the one that draws, wherever it is
        wstring e = m.dir + L"\\" + m.exe;
        return e.substr(0, e.find_last_of(L'\\'));
    }
    wstring p = m.dir + L"\\" + m.paks;
    for (int i = 0; i < 2; i++) p = p.substr(0, p.find_last_of(L'\\'));
    return p + L"\\Binaries\\Win64";
}
// The value of "key" in one line of JSON: a string (with \\\\ undone), or the bare word (true, false, null, a number).
static std::string jsonValue(const std::string& t, const char* key, size_t from = 0) {
    const std::string k = std::string("\"") + key + "\"";
    size_t at = t.find(k, from);
    if (at == std::string::npos) return "";
    at += k.size();
    while (at < t.size() && (t[at] == ' ' || t[at] == ':' || t[at] == '\t')) at++;
    std::string v;
    if (at < t.size() && t[at] == '"') {
        for (at++; at < t.size() && t[at] != '"'; at++) {
            if (t[at] == '\\' && at + 1 < t.size()) at++;
            v += t[at];
        }
    } else
        while (at < t.size() && t[at] != ',' && t[at] != '}' && t[at] != ' ' && t[at] != '\r' && t[at] != '\n') v += t[at++];
    return v;
}
// Games from Epic: the version its launcher notes, in the log of the new one or in the .item files of the old one.
// "" if the game is not there.
static std::string epicBuild(const Game& m) {
    auto same = [&](std::string dir) {
        for (char& c : dir) if (c == '/') c = '\\';
        while (!dir.empty() && dir.back() == '\\') dir.pop_back();
        return !dir.empty() && !_wcsicmp(wide(dir).c_str(), m.dir.c_str());
    };
    std::string found;
    const std::string log = readText(localData() + L"\\com.epicgames.eglv2\\installations.jsonl");
    for (size_t at = 0; at < log.size();) {
        size_t end = log.find('\n', at);
        if (end == std::string::npos) end = log.size();
        const std::string line = log.substr(at, end - at);
        at = end + 1;
        const std::string parent = jsonValue(line, "parentInstallationId"), version = jsonValue(line, "version");
        if ((!parent.empty() && parent != "null") || jsonValue(line, "complete") == "false" || version.empty() || version == "null") continue;
        if (same(jsonValue(line, "dir")) || same(jsonValue(line, "home"))) found = version;  // the last one counts
    }
    if (!found.empty()) return found;
    wchar_t data[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
    const wstring folder = wstring(data) + L"\\Epic\\EpicGamesLauncher\\Data\\Manifests\\";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((folder + L"*.item").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return found;
    do {
        const std::string item = readText(folder + fd.cFileName), main = jsonValue(item, "MainGameAppName");
        if ((main.empty() || main == jsonValue(item, "AppName")) && same(jsonValue(item, "InstallLocation"))) found = jsonValue(item, "AppVersionString");
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}
static std::string exeVersion(const Game& m);
// Steam games: the build number in the library's appmanifest file. Then Epic's.
static std::string steamBuild(const Game& m) {
    wstring root = m.dir;  // the folder in the library, also when the game is further in
    const wchar_t* deep = L"\\Client\\WindowsNoEditor";
    if (root.size() > wcslen(deep) && !_wcsicmp(root.c_str() + root.size() - wcslen(deep), deep)) root.resize(root.size() - wcslen(deep));
    wstring common = root.substr(0, root.find_last_of(L'\\'));
    wstring apps = common.substr(0, common.find_last_of(L'\\'));
    auto value = [](const std::string& t, const char* key) {
        size_t p = t.find(key);
        if (p == std::string::npos) return std::string();
        size_t a = t.find('"', p + strlen(key)), b = a == std::string::npos ? a : t.find('"', a + 1);
        return b == std::string::npos ? std::string() : t.substr(a + 1, b - a - 1);
    };
    std::string name = utf8(root.substr(root.find_last_of(L'\\') + 1)), found = "unknown";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((apps + L"\\appmanifest_*.acf").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) do {
        std::string t = readText(apps + L"\\" + fd.cFileName);
        if (!_stricmp(value(t, "\"installdir\"").c_str(), name.c_str())) found = value(t, "\"buildid\"");
    } while (found == "unknown" && FindNextFileW(h, &fd));
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    if (!found.empty() && found != "unknown") return found;
    const std::string epic = epicBuild(m);
    return epic.empty() ? exeVersion(m) : "epic-" + epic;
}
static std::string exeVersion(const Game& m) {
    // Not from a launcher that tells: the exe changes with every update, or Unity's main index (its exe does not).
    WIN32_FILE_ATTRIBUTE_DATA a;
    wstring main = m.paks ? hostFolder(m) + L"\\" + m.host : m.dir + L"\\" + m.data + L"\\globalgamemanagers";
    if (!m.paks && !exists(main)) main = m.dir + L"\\" + m.data + L"\\data.unity3d";
    if (!GetFileAttributesExW(main.c_str(), GetFileExInfoStandard, &a)) return "unknown";
    return (m.paks ? "exe-" : "data-") + std::to_string(a.nFileSizeLow) + "-" + std::to_string(a.ftLastWriteTime.dwHighDateTime) + "-" + std::to_string(a.ftLastWriteTime.dwLowDateTime);
}

static std::string gameVersion(const Game& m) {
    if (isRiot(m)) {  // {"version":"16.1.742.4567+branch..."}
        std::string t = readText(m.dir + L"\\Game\\content-metadata.json"), out;
        for (char c : t) if (isalnum((unsigned char)c) || c == '.') out += c;
        return out.empty() ? "unknown" : out;
    }
    if (m.paks || plainUnity(m)) return steamBuild(m);
    std::string ini = readText(m.dir + L"\\config.ini");
    size_t p = ini.find("game_version=");
    if (p == std::string::npos) return "unknown";
    p += 13;
    return ini.substr(p, ini.find_first_of("\r\n", p) - p);
}

// The packages of the game, by name, size and date, for what its launcher does not tell: a patch often leaves the exe as it
// was. With a launcher that gives the version (`told`), only those the game downloads on its own (Silver Palace, in Saved).
// What Fortnite downloads while playing is elsewhere and does not count. "" if there is nothing to look at.
static std::string packagesOf(const Game& m, bool told) {
    uint64_t sum = 14695981039346656037ull;
    unsigned files = 0;
    auto mix = [&](const void* p, size_t n) { for (size_t i = 0; i < n; i++) sum = (sum ^ ((const uint8_t*)p)[i]) * 1099511628211ull; };
    auto take = [&](const std::filesystem::path& f, bool dated) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &a) || a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return;
        const wstring name = f.wstring();
        mix(name.data(), name.size() * sizeof(wchar_t));
        mix(&a.nFileSizeHigh, 4);
        mix(&a.nFileSizeLow, 4);
        if (dated) mix(&a.ftLastWriteTime, sizeof a.ftLastWriteTime);
        files++;
    };
    std::error_code ec;
    try {
        if (m.paks && m.engine && !isPoe2(m) && !isRe(m) && !ownList(m) && !isKeen(m) && !isOwn11(m) && !isDx9(m)) {
            const std::filesystem::path paks = m.dir + L"\\" + m.paks;
            std::vector<std::filesystem::path> list = unreal::pakFiles(paks);
            for (auto& x : unreal::containers(paks)) list.push_back(x);
            std::sort(list.begin(), list.end());
            for (auto& x : list) {
                const bool inside = x.parent_path() == paks;
                if (!told || !inside) take(x, inside);  // the game may write its own downloads again, so their date says nothing
            }
        } else if (told) return "";
        else if (isPoe2(m)) { for (auto& x : poe2::bundles(m.dir)) take(x, true); }
        else if (isRe(m)) {
            std::vector<std::filesystem::path> list;
            for (std::filesystem::directory_iterator i(m.dir, ec), end; !ec && i != end; i.increment(ec)) if (!_wcsicmp(i->path().extension().c_str(), L".pak")) list.push_back(i->path());
            std::sort(list.begin(), list.end());
            for (auto& x : list) take(x, true);
        } else if (plainUnity(m)) {
            std::vector<std::filesystem::path> list;
            for (std::filesystem::recursive_directory_iterator i(m.dir + L"\\" + m.data, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && i != end && list.size() < 50000; i.increment(ec)) {
                const wstring kind = i->path().extension().wstring(), name = i->path().filename().wstring();
                if (!_wcsicmp(kind.c_str(), L".assets") || !_wcsicmp(kind.c_str(), L".bundle") || !_wcsicmp(kind.c_str(), L".unity3d") || (kind.empty() && !name.compare(0, 5, L"level"))) list.push_back(i->path());
            }
            std::sort(list.begin(), list.end());
            for (auto& x : list) take(x, true);
        }
    } catch (std::exception&) { return ""; }  // in the middle of an update, for example
    if (!files) return "";
    char out[48];
    snprintf(out, sizeof out, "%u-%016llx", files, (unsigned long long)sum);
    return out;
}
static bool toldByLauncher(const std::string& version) { return version != "unknown" && version.compare(0, 4, "exe-") && version.compare(0, 5, "data-"); }

static bool gameRunning(const Game& m) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof pe;
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        // Our own compile process carries the same name, but this is only called while none is running.
        if (!_wcsicmp(pe.szExeFile, m.exe) || (m.host && !_wcsicmp(pe.szExeFile, m.host))) found = true;
        if (&m == &games[0] && !_wcsicmp(pe.szExeFile, L"YuanShen.exe")) found = true;
    }
    CloseHandle(snap);
    return found;
}

// Starts a child inside a job so it dies with this app. Output goes to `out`.
static wstring preloadPath(const Game& m);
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

// 621.01 is 62101. 0 if it could not be told.
static unsigned nvidiaNumber() {
    const std::string v = driverVersion();
    if (v == "unknown") return 0;
    const uint64_t q = strtoull(v.c_str(), nullptr, 10);
    return (unsigned)((q >> 16 & 0xffff) % 10 * 10000 + (q & 0xffff));
}

// Every API has its own result.
static wstring statePath(const Game& m) { return dataDir() + L"\\state" + suffix(m) + (m.mode == 1 ? L"_performance.txt" : m.api == 11 ? L"_dx11.txt" : plainUnity(m) && m.api == 12 ? L"_dx12.txt" : L".txt"); }
static wstring modePath(const Game& m) { return dataDir() + L"\\mode" + suffix(m) + L".txt"; }
static bool hasOlder(const Game& m) { return isRe(m) && m.host && !_wcsicmp(m.host, L"MonsterHunterWilds.exe"); }  // its patches leave the shaders they replace
static wstring preloadPath(const Game& m) { return dataDir() + L"\\preload_" + m.id + L".txt"; }  // DLL for the helper (experimental)
static wstring olderPath(const Game& m) { return dataDir() + L"\\older" + suffix(m) + L".txt"; }  // it exists = those too
static wstring noSearchPath(const Game& m) { return dataDir() + L"\\nosearch_" + m.id + L".txt"; }  // it exists = do not look for shaders inside every file (Fortnite)
static wstring listOnlyPath(const Game& m) { return dataDir() + L"\\listonly" + suffix(m) + L".txt"; }  // it exists = only the game's own list
static wstring noRaysPath(const Game& m) { return dataDir() + L"\\norays" + suffix(m) + L".txt"; }  // it exists = leave ray tracing out
static wstring raysCountPath(const Game& m) { return dataDir() + L"\\rayscount_" + m.id + L".txt"; }  // ray tracing shaders in the cache after the last compile
static wstring apiPath(const Game& m) { return dataDir() + L"\\api" + suffix(m) + L".txt"; }

static wstring packagesPath(const Game& m) { return dataDir() + L"\\packages" + suffix(m) + L".txt"; }
static void savePackages(const Game& m, const std::string& now) {
    if (now.empty()) { DeleteFileW(packagesPath(m).c_str()); return; }
    if (FILE* f = _wfopen(packagesPath(m).c_str(), L"wb")) { fputs(now.c_str(), f); fclose(f); }
}

static bool epicOverlay(const Game& m);
static wstring overlayPath(const Game& m);
static bool overlayChanged(const Game& m);
static void saveResult() {
    State s;
    update([&] { s = cur->st; });
    cur->compiledGame = gameVersion(*cur);
    cur->compiledDriver = driverVersion();
    cur->outdated = 0;
    FILE* f = _wfopen(statePath(*cur).c_str(), L"wb");
    if (!f) return;
    fprintf(f, "%s\n%s\n%u %u %.1f %lu %u\n", cur->compiledGame.c_str(), cur->compiledDriver.c_str(), s.shaders, s.errors,
            s.cacheMB, (unsigned long)s.elapsed, s.skipped);
    worker::closeSafely(f);
    if (cur->paks && cur->api != 11) if (FILE* o = _wfopen(overlayPath(*cur).c_str(), L"wb")) { fputs(epicOverlay(*cur) ? "1" : "0", o); fclose(o); }
    savePackages(*cur, packagesOf(*cur, toldByLauncher(cur->compiledGame)));
}

static void loadResult(Game& m) {
    if (isFortnite(m)) m.mode = atoi(readText(modePath(m)).c_str()) == 1;
    if (m.paks) m.api = only11(m) ? 11 : atoi(readText(apiPath(m)).c_str());
    else if (plainUnity(m)) m.api = atoi(readText(apiPath(m)).c_str()) == 12 ? 12 : 0;  // 0 = DirectX 11, as before there was a choice
    std::string t = readText(statePath(m));
    m.compiledGame.clear();
    m.compiledDriver.clear();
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

// What the driver's cache has of each game, in bytes, from the last refresh (the button next to Game library, or on start).
// -1: not looked at, or not a kind of game whose cache can be read this way (DXVK, Vulkan).
static long long cacheBytes[64];
static bool dxUnsure = false;  // some file of the driver could not be opened (in use, for example), and it may be the game's
static std::vector<wstring> dxCacheFiles(const Game& m, bool deep = false);  // `deep`: also under other ways of writing its path
static bool readsDxCache(const Game& m);
struct WindowsCache;
static wstring windowsPath(const Game& m);
static wstring lentPath(const Game& m);
static bool windowsGone(const Game& m);
static void refreshCaches() {
    for (long long& x : cacheBytes) x = -1;  // also for the games added later, until the next refresh
    for (int i = 0; i < GAMES; i++) {
        cacheBytes[i] = -1;
        if (!added(games[i]) || !readsDxCache(games[i])) continue;
        long long n = 0;
        for (auto& x : dxCacheFiles(games[i])) { std::error_code e; auto z = std::filesystem::file_size(x, e); if (!e) n += (long long)z; }
        cacheBytes[i] = !n && dxUnsure ? -1 : n;
        // From 621.01 on: without its part of Windows' cache the game compiles again, whatever is left in NVIDIA's.
        if (exists(windowsPath(games[i])) && !exists(lentPath(games[i])) && windowsGone(games[i])) cacheBytes[i] = 0;
    }
}
// Whether each game is still the one that was compiled. On start, when the person comes back to the window, with the Refresh
// button, and once a minute while it is in sight. It only reads names, sizes and dates.
static void checkUpdates(bool now = false) {
    static DWORD lastCheck = 0;
    static std::string driver;
    if (!now && lastCheck && GetTickCount() - lastCheck < 60000) return;
    lastCheck = GetTickCount();
    if (driver.empty()) driver = driverVersion();  // a new driver needs a restart of this app or of Windows
    for (Game& m : AllGames()) {
        if (busy && &m == cur) continue;
        m.outdated = 0;
        if (m.compiledGame.empty() || !added(m)) continue;
        const std::string version = gameVersion(m);
        bool changed = version != m.compiledGame;
        if (changed && !version.compare(0, 5, "epic-") && !toldByLauncher(m.compiledGame) && exeVersion(m) == m.compiledGame) {
            // Compiled before this app read Epic's versions, and its exe is still the same: from now on, Epic's.
            const std::string old = readText(statePath(m));
            const size_t line = old.find('\n');
            if (line != std::string::npos) if (FILE* f = _wfopen(statePath(m).c_str(), L"wb")) {
                fputs((version + old.substr(line)).c_str(), f);
                worker::closeSafely(f);
                m.compiledGame = version;
            }
            changed = false;
        }
        if (!changed) {
            const std::string is = packagesOf(m, toldByLauncher(version)), was = readText(packagesPath(m));
            if (was.empty()) savePackages(m, is);  // compiled before there was this list: from now on
            else if (!is.empty()) changed = is != was;
        }
        if (changed) m.outdated = 1;
        else if (driver != m.compiledDriver) m.outdated = 2;
        else if (overlayChanged(m)) m.outdated = 4;
        else m.outdated = cacheBytes[&m - games] == 0 && !busy ? 3 : 0;  // compiled, but the driver's files of the game are gone
    }
}

// ---------------------------------------------------------------- compiling
// The helper of an Unreal game runs from folders named like the game's, work\<id>\run\<game>\<project>\Binaries\Win64,
// because the driver may look at more than the name of the .exe to recognize a game.
static wstring hostPath(const wstring& work) {
    if (!cur->paks) return work + L"\\" + cur->exe;
    if (cur->engine) return work + L"\\run\\" + cur->dir.substr(cur->dir.find_last_of(L'\\') + 1) + L"\\" + cur->exe;
    wstring project = cur->paks;
    project.resize(project.size() - wcslen(L"Content\\Paks"));
    return work + L"\\run\\" + cur->dir.substr(cur->dir.find_last_of(L'\\') + 1) + L"\\" + project + L"Binaries\\Win64\\" + cur->host;
}

// Creates those folders, and an empty file for each one the driver's profile wants to see next to the .exe.
// Leaves profile.txt with the profile of the game and of the helper.
static void makeHostFolder(const wstring& work) {
    wstring host = hostPath(work), folder = host.substr(0, host.find_last_of(L'\\'));
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    worker12::Profile game(hostFolder(*cur) + L"\\" + cur->host);
    for (size_t at = 0; at < game.files.size();) {
        size_t end = std::min(game.files.find(L':', at), game.files.size());
        wstring name = game.files.substr(at, end - at), target = folder + L"\\" + name;
        at = end + 1;
        if (name.empty() || name.find(L"..") != wstring::npos || name[0] == L'\\' || name[0] == L'/' || name.find_first_of(L"*?\"<>|") != wstring::npos) continue;
        wchar_t system[MAX_PATH];  // an empty d3d12.dll would be loaded instead of the real one
        if (GetSystemDirectoryW(system, MAX_PATH) && exists(wstring(system) + L"\\" + name)) continue;
        std::filesystem::create_directories(std::filesystem::path(target).parent_path(), ec);
        if (!exists(target)) if (FILE* f = _wfopen(target.c_str(), L"wb")) fclose(f);
    }
    worker12::Profile helper(host);
    if (FILE* f = _wfopen((work + L"\\profile.txt").c_str(), L"wb")) {
        fprintf(f, "%s\n\nDriver profile of the game: %s\n\nDriver profile of the helper: %s\n",
                game.name == helper.name ? "SAME PROFILE" : "DIFFERENT PROFILES", game.text.c_str(), helper.text.c_str());
        fclose(f);
    }
}

// ---- the shader cache of Windows, which NVIDIA's driver uses for DirectX 12 from 621.01 on (see d3ds.h)
static wstring gameExe(const Game& m) { return m.paks && !m.engine && m.host ? hostFolder(m) + L"\\" + m.host : m.dir + L"\\" + m.exe; }
static wstring lentPath(const Game& m) { return dataDir() + L"\\lent_" + m.id + L".txt"; }  // while it is lent: the helper's path and the game's
static wstring windowsPath(const Game& m) { return dataDir() + L"\\d3ds_" + m.id + L".txt"; }  // the game's path, when it was given back and the last entry
struct WindowsCache { wstring exe, file; double when = 0; long long last = 0; };
static WindowsCache windowsCache(const Game& m) {
    WindowsCache w;
    const std::string t = readText(windowsPath(m));
    const size_t line = t.find('\n');
    if (line == std::string::npos || sscanf(t.c_str() + line, "%lf %lld", &w.when, &w.last) != 2) return w;
    w.exe = wide(t.substr(0, line));
    const auto files = d3ds::files(d3ds::folder(w.exe));
    if (!files.empty()) w.file = files[0];
    return w;
}
static bool windowsGone(const Game& m) { return windowsCache(m).file.empty(); }
// Gives the game its database back, with what was compiled. Also on start, if this app was closed in the middle.
static bool giveBack(const Game& m) {
    const std::string t = readText(lentPath(m));
    const size_t line = t.find('\n');
    if (line == std::string::npos) return true;
    const wstring helper = wide(t.substr(0, line)), game = wide(t.substr(line + 1, t.find('\n', line + 1) - line - 1));
    const bool any = !d3ds::files(d3ds::folder(helper)).empty();
    std::string log;
    // The time of last use stays: Windows does not renew it when a game reads an entry (tried with 2 and 10 days), and it is
    // what decides which ones go first if there is no room.
    const bool ok = d3ds::move(helper, game, 0, log);
    if (FILE* f = _wfopen((exeDir() + L"\\work\\" + m.id + L"\\windows_cache.txt").c_str(), L"ab")) { fprintf(f, "Given back\n%s\n", log.c_str()); fclose(f); }
    if (!ok) return false;
    DeleteFileW(lentPath(m).c_str());
    const auto files = d3ds::files(d3ds::folder(game));
    if (any && !files.empty()) if (FILE* f = _wfopen(windowsPath(m).c_str(), L"wb")) { fprintf(f, "%s\n%.3f %lld\n", utf8(game).c_str(), d3ds::now(), d3ds::last(files[0])); fclose(f); }
    return true;
}
static bool lend(const Game& m, const wstring& helper) {
    if (!giveBack(m)) return false;
    const wstring exe = gameExe(m);
    const std::vector<wstring> names = d3ds::names(exe);
    std::string log;
    bool ok = true;
    for (const wstring& n : names) ok = d3ds::move(n, helper, 0, log) && ok;
    if (FILE* f = _wfopen(lentPath(m).c_str(), L"wb")) { fprintf(f, "%s\n%s\n", utf8(helper).c_str(), utf8(names.empty() ? d3ds::onDisk(exe) : names[0]).c_str()); worker::closeSafely(f); }
    if (FILE* f = _wfopen((exeDir() + L"\\work\\" + m.id + L"\\windows_cache.txt").c_str(), L"wb")) {
        fprintf(f, "Driver %u\nThe game: %s\nThe helper: %s\nLent\n%s\n", nvidiaNumber(), utf8(names.empty() ? d3ds::onDisk(exe) : names[0]).c_str(), utf8(helper).c_str(), log.empty() ? "nothing: the game has none yet\n" : log.c_str());
        fclose(f);
    }
    return ok;
}

static wstring recordingPath(const Game& m);
// The Sims 4: the level of DirectX the game had, if the recorder wrote it ("F <level>"); the driver files what it compiles
// under it. Without a recording, the highest the card has.
static wstring recordedLevel() {
    std::string r = readText(recordingPath(*cur));
    if (r.compare(0, 2, "F ") || strtoul(r.c_str() + 2, nullptr, 16) < 0x9100) return L" all";
    return L" level=" + wide(r.substr(2, r.find(' ', 2) - 2));
}

static wstring messiahLevel(const wstring& work, const wstring& pack, const wstring& host);
static void compileAll(const wstring& work, const wstring& pack) {
    wchar_t self[32768];
    GetModuleFileNameW(nullptr, self, 32768);
    wstring host = hostPath(work);
    if (cur->paks) makeHostFolder(work);
    if (!CopyFileW(self, host.c_str(), FALSE)) { fail(L"Could not create the compile process"); return; }

    const wstring level = isMessiah(*cur) || isTank(*cur) || isPubg(*cur) || isFrost(*cur) ? messiahLevel(work, pack, host) : L"";
    if (cancel) return;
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
        wstring args = L"--warm \"" + pack + L"\" " + std::to_wstring(next) + (!level.empty() ? level : cur->paks ? L" dry" : plainUnity(*cur) ? L" unity" : isSims(*cur) ? recordedLevel() : L"");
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

// ---------------------------------------------------------------- Unreal Engine games (DirectX 12)
// Encrypted games: the person's own AES key, kept in data\\aes_<game>.txt.
static wstring keyPath(const Game& m) { return dataDir() + L"\\aes" + suffix(m) + L".txt"; }
// Fortnite: as many keys as the person has, one per line.
static wstring ringPath(const Game& m) { return dataDir() + L"\\aes_keys_" + m.id + L".txt"; }
static std::vector<aes::Key> savedRing(const Game& m) {
    std::vector<aes::Key> out;
    if (isFortnite(m)) for (auto& raw : aes::parseAll(readText(ringPath(m)))) { out.emplace_back(); out.back().load(raw.data()); }
    return out;
}
static bool savedKey(const Game& m, uint8_t (&key)[32]) { return aes::parse(readText(keyPath(m)), key); }

static unsigned rulesOf(const Game& m) {
    if (isRed(m)) return redengine::RULES;
    if (isMessiah(m)) return messiah::RULES;
    if (isFrost(m)) return frostbite::OURS;
    if (isStingray(m)) return stingray::OURS;
    if (isHalo(m)) return halo::OURS;
    if (isRe(m)) return reengine::RULES;
    if (isPoe2(m)) return poe2::RULES;
    int major = 0, minor = 0;
    if (m.engine && m.engine[0] == L'?') {  // unknown: with containers of Unreal 5, the most common of its rules
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((m.dir + L"\\" + m.paks + L"\\*.utoc").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) { FindClose(h); return 2; }
    }
    return m.engine && swscanf(m.engine, L"%d.%d", &major, &minor) == 2 ? (unsigned)std::max(0, unreal::rulesFor(major, minor)) : 0;
}

// What Fortnite downloads while playing: not in CacheSmith, as the game compiles it too when it comes (Gabo is still
// deciding whether it is needed).
static const bool WITH_DOWNLOADS = false;
// Reads the shaders and the game's own pipeline list; leaves plan.txt and plan.bin. True if there is a plan.
static const unsigned POE2_PART = 1;  // more than 1: a test with one of every so many, which is not given to the game
static bool listOnly = false;  // the last plan only has the game's own list
static unsigned gameList = 0;  // pipelines in the game's own list
static unsigned hiddenOnes = 0;  // shaders found inside other files
static unsigned shutPackages = 0, unreadFiles = 0;  // what that search could not look at
static unsigned withKeys = 0;  // shaders that only the person's keys open (Fortnite)
static bool analyze(const wstring& work) {
    struct Stopped {};
    update([&] { cur->st.phase = ANALYZING; });
    uint8_t key[32];
    bool keyed = savedKey(*cur, key);
    std::vector<aes::Key> ring = savedRing(*cur);
    try {
        auto progress = [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        };
        unreal::Plan p = isPoe2(*cur) ? poe2::plan(cur->dir, work, progress, POE2_PART, 8, 8, 3) : isMessiah(*cur) ? messiah::plan(cur->dir + L"\\" + cur->paks, work, progress) : isFrost(*cur) ? frostbite::plan(cur->dir, work, progress) : isStingray(*cur) ? stingray::plan(cur->dir, work, progress) : isHalo(*cur) ? halo::plan(cur->dir, work, progress) : isRed(*cur) ? redengine::plan(cur->dir + L"\\" + cur->paks, work, progress)
                       : isRe(*cur) ? reengine::plan(cur->dir, work, progress, exists(olderPath(*cur)))
                                     : unreal::plan(cur->dir + L"\\" + cur->paks, work, progress, keyed ? key : nullptr, rulesOf(*cur), exists(listOnlyPath(*cur)), cur->mode == 1, isFortnite(*cur) ? &ring : nullptr,
                                                    isFortnite(*cur) && WITH_DOWNLOADS ? localData() + L"\\FortniteGame\\Saved\\PersistentDownloadDir\\IoStore\\InstallCache" : wstring(),
                                                    isFortnite(*cur) && !exists(noSearchPath(*cur)));
        listOnly = p.listed;
        if (!p.error.empty()) { fail(wide(p.error)); return false; }
        const wstring crash = dataDir() + L"\\crash_data_" + cur->id + L".txt";
        if (!p.crashData) DeleteFileW(crash.c_str());
        else if (FILE* f = _wfopen(crash.c_str(), L"wb")) { fputs("The game's settings turn on NVIDIA's crash reports with shader data\n", f); fclose(f); }
        gameList = p.known;
        withKeys = p.fromKeys;
        hiddenOnes = p.hidden;
        shutPackages = p.unreadPackages;
        unreadFiles = p.unreadFiles;
        if (isFortnite(*cur)) {  // to compare one compile with another
            if (FILE* f = _wfopen((dataDir() + L"\\history" + suffix(*cur) + L".txt").c_str(), L"ab")) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                fprintf(f, "%04d-%02d-%02d %02d:%02d  keys %zu  shaders without keys %u, only with them %u, total %u  pipelines %u  groups downloaded while playing %u  found inside other files %u\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                        ring.size(), p.shaders - p.fromKeys, p.fromKeys, p.shaders, p.known + p.fresh, p.downloaded, p.hidden);
                fclose(f);
            }
        }
        update([&] {
            cur->st.phase = PLANNED;
            cur->st.shaders = p.shaders;
            cur->st.message = L"Plan ready: " + std::to_wstring(p.fresh) + (ownList(*cur) || isRe(*cur) || isPoe2(*cur) ? L" pipelines" : L" pipelines the game does not precompile");
            cur->st.elapsed = GetTickCount() - cur->st.started;
        });
        return true;
    } catch (Stopped&) {
    } catch (std::exception& x) {
        fail(L"Could not read the game: " + wide(x.what()));
    }
    return false;
}

// Runs the helper and hands over each "WORD a b" line. Returns its exit code, or -1 if it could not start.
// `quiet`: milliseconds without a word from it after which it is taken as stuck and ended; 0, never.
template <class F> static long long runHelper(const wstring& host, const wstring& args, const wstring& work, F line, DWORD quiet = 0) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    PROCESS_INFORMATION pi;
    bool ok = launch(host, args, work, wr, pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    std::string buf;
    DWORD last = GetTickCount();
    for (;;) {
        if (cancel || (quiet && GetTickCount() - last > quiet)) TerminateProcess(pi.hProcess, 1);
        DWORD avail = 0, got = 0;
        char tmp[4096];
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (!avail) { Sleep(30); continue; }
        if (!ReadFile(rd, tmp, sizeof tmp, &got, nullptr) || !got) break;
        buf.append(tmp, got);
        last = GetTickCount();
        for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
            char word[16] = "";
            unsigned a = 0, b = 0;
            if (sscanf(buf.substr(0, nl).c_str(), "%15s %u %u", word, &a, &b) == 3) line(std::string(word), a, b);
        }
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

static wstring helperError(long long code) {
    if (code == 8) return L"An NVIDIA graphics card is needed for this game";
    if (code < 0) return L"Could not start the compile process";
    return L"DirectX 12 could not start (code " + std::to_wstring(code) + L")";
}

// ---- games with their own copy of the DirectX 12 runtime (Microsoft's "Agility SDK")
// Windows loads it for programs that export D3D12SDKVersion and D3D12SDKPath. This program exports them under names
// that mean nothing to Windows; makeHost gives the helper's copy the real names when it has to work like the game.
extern "C" {
__declspec(dllexport) extern const UINT X3D12SDKVersion;
__declspec(dllexport) extern const char* const X3D12SDKPath;
const UINT X3D12SDKVersion = 1;
const char* const X3D12SDKPath = ".\\D3D12\\";
}

// Just enough of a 64-bit .exe to find the data it exports.
struct Exe {
    std::vector<uint8_t> d;
    struct Part { uint32_t at, size, file; };
    std::vector<Part> parts;
    uint64_t base = 0;
    uint32_t exports = 0;
    template <class T> T get(size_t at) const { T v{}; if (at <= d.size() && sizeof v <= d.size() - at) memcpy(&v, &d[at], sizeof v); return v; }
    size_t file(uint32_t at) const {
        for (auto& p : parts) if (at >= p.at && at - p.at < p.size) return (size_t)p.file + (at - p.at);
        return d.size();
    }
    std::string text(size_t at) const { std::string s; while (at < d.size() && d[at] && s.size() < 260) s += (char)d[at++]; return s; }
    bool open(const wstring& path) {
        if (!worker::readFile(path.c_str(), d)) return false;
        uint32_t pe = get<uint32_t>(60);
        if (get<uint32_t>(pe) != 0x4550 || get<uint16_t>(pe + 24) != 0x20B) return false;
        base = get<uint64_t>(pe + 48);
        exports = get<uint32_t>(pe + 136);
        size_t s = (size_t)pe + 24 + get<uint16_t>(pe + 20);
        for (int i = 0, n = std::min<int>(get<uint16_t>(pe + 6), 96); i < n; i++, s += 40)
            parts.push_back({get<uint32_t>(s + 12), get<uint32_t>(s + 16), get<uint32_t>(s + 20)});
        return true;
    }
    // Where the data of an export is in the file, and where its name is; 0 if it is not there.
    size_t find(const char* name, size_t* where = nullptr) const {
        if (!exports) return 0;
        size_t e = file(exports), names = file(get<uint32_t>(e + 32)), numbers = file(get<uint32_t>(e + 36)), table = file(get<uint32_t>(e + 28));
        for (uint32_t i = 0, n = std::min(get<uint32_t>(e + 24), 100000u); i < n; i++) {
            size_t at = file(get<uint32_t>(names + 4 * (size_t)i));
            if (text(at) != name) continue;
            if (where) *where = at;
            size_t v = file(get<uint32_t>(table + 4 * (size_t)get<uint16_t>(numbers + 2 * (size_t)i)));
            return v < d.size() ? v : 0;
        }
        return 0;
    }
};

// The runtime the game brings: its version, and the path of its D3D12Core.dll. 0 if it uses the one in Windows.
static UINT ownRuntime(const Game& m, wstring& dll) {
    Exe x;
    wstring folder = hostFolder(m);
    if (!x.open(folder + L"\\" + (m.host ? m.host : m.exe))) return 0;
    size_t v = x.find("D3D12SDKVersion"), p = x.find("D3D12SDKPath");
    if (!v || !p) return 0;
    std::string rel = x.text(x.file((uint32_t)(x.get<uint64_t>(p) - x.base)));
    for (char& c : rel) if (c == '/') c = '\\';
    dll = folder + L"\\" + wide(rel) + L"\\D3D12Core.dll";
    return exists(dll) ? x.get<UINT>(v) : 0;
}

// How the game was found to create its pipelines by "Check cache match"; Unreal's way if it was never found.
static wstring matchPath(const Game& m) { return dataDir() + L"\\match2_" + m.id + (m.mode == 1 ? L"_performance.txt" : L".txt"); }
// With the overlay of Epic Online Services on, some games ask for every shader with another key: it creates a root signature
// on the game's device before the game's own, and creating the same one first gives the same keys (Ready or Not, found with a
// recording and `learn`). Which games: the ones known, and the ones where it was seen after playing (`first` of the match).
static bool epicOverlay(const Game& m);
static const unsigned OVERLAYS = 512 | 1024 | 2048;
static bool overlayGame(const Game& m) {
    if (m.paks && (!_wcsnicmp(m.paks, L"ReadyOrNot\\", 11) || !_wcsnicmp(m.paks, L"OPP\\", 4))) return true;  // OPP: The Outlast Trials
    std::vector<uint8_t> t;
    worker12::Spec s;
    if (!worker::readFile(matchPath(m).c_str(), t) || t.empty()) return false;
    t.push_back(0);
    return s.parse((const char*)t.data()) && s.first & OVERLAYS;
}
// If it was on when the game was compiled here: what is compiled one way is no use the other.
static wstring overlayPath(const Game& m) { return dataDir() + L"\\overlay_" + m.id + L".txt"; }
static bool overlayChanged(const Game& m) {
    if (!m.paks || m.api == 11 || !overlayGame(m)) return false;
    const std::string was = readText(overlayPath(m));
    return !was.empty() && (was[0] == '1') != epicOverlay(m);
}
static worker12::Spec savedMatch(const Game& m) {
    worker12::Spec s;
    if (m.paks && !_wcsnicmp(m.paks, L"M1\\", 3)) s.samplers = 32;  // The First Descendant, found with `learn`
    if (m.paks && !_wcsnicmp(m.paks, L"OakGame\\", 8)) s.aftermath = 84;  // Borderlands 4, the same
    if (m.paks && !_wcsicmp(m.paks, L"Client\\Content\\Paks") && m.host && !_wcsicmp(m.host, L"Client-Win64-Shipping.exe") && exists(worker12::Aftermath::file(m.dir).wstring())) s.aftermath = 84;  // Wuthering Waves, the same
    // Beast of Reincarnation, found with `learn`: NVIDIA's crash reports (the code) and Intel's XeSS first (the keys).
    if (m.paks && !_wcsnicmp(m.paks, L"BeastOfReincarnation\\", 21) && exists(worker12::Aftermath::file(m.dir).wstring())) s.aftermath = 84, s.first = 16;
    if (m.paks && !_wcsnicmp(m.paks, L"LOTF2\\", 6)) s.first = 16;  // Lords of the Fallen, the same: Intel's XeSS first
    if (m.paks && !_wcsnicmp(m.paks, L"FairlightConcept\\", 18 - 1)) s.extra = 0x34010000;  // Gears of War: E-Day, the same; its reports, below
    if (isFortnite(m) && m.mode == 1) s.extra = 0x8000000;  // Fortnite's Performance mode, the same: no denying of mesh shaders
    // Seen when analyzing the game: 84 = as Borderlands 4, with NVIDIA's crash reports and shader data.
    if (m.paks && m.engine && !isFortnite(m) && exists(dataDir() + L"\\crash_data_" + m.id + L".txt") && exists(worker12::Aftermath::file(m.dir).wstring())) s.aftermath = 84;
    std::vector<uint8_t> t;
    const worker12::Spec known = s;
    if (worker::readFile(matchPath(m).c_str(), t) && !t.empty()) { t.push_back(0); s.parse((const char*)t.data()); }
    if (s.first & (32 | 64 | 128 | 256)) s = known;  // left by older searches with the overlay on, that never found it
    s.first &= ~OVERLAYS;
    if (m.paks && m.api != 11 && overlayGame(m) && epicOverlay(m)) s.first |= 2048;
    return s;
}

// How the game was found to ask for its ray tracing shaders (see `learnRays`).
static wstring raysMatchPath(const Game& m) { return dataDir() + L"\\raysmatch_" + m.id + L".txt"; }
static bool savedRays(const Game& m, worker12::Spec& s, unrealrays::Match& r) {  // "spec way;payloads;payload"
    std::string t = readText(raysMatchPath(m));
    size_t at = t.find(' ');
    if (at != std::string::npos && s.parse(t.c_str()) && r.parse(t.c_str() + at + 1)) return true;
    // Black Myth: Wukong, from a recording: two levels of rays, payloads of 68 bytes and NVIDIA's table before the diagnostic
    // buffer. What is told to the whole device does not show there: taken from the other two games.
    if (m.paks && !_wcsnicmp(m.paks, L"b1\\", 3) && m.host && !_wcsicmp(m.host, L"b1-Win64-Shipping.exe")) {
        s = savedMatch(m);
        s.extra |= 0xA0000;
        r = unrealrays::Match();
        r.way = unrealrays::Match::SLOT | unrealrays::Match::BEFORE | unrealrays::Match::DEEP;
        r.engine = {68};
        r.material = 68;
        return true;
    }
    // Silver Palace, found the same way: those two and NVIDIA's table before the diagnostic buffer.
    if (m.paks && !_wcsnicmp(m.paks, L"SilverPalace\\", 13) && rulesOf(m) == 4) {
        s = savedMatch(m);
        s.extra |= 0xA0000;
        r = unrealrays::Match();
        r.way = unrealrays::Match::SLOT | unrealrays::Match::BEFORE;
        return true;
    }
    // Wuthering Waves, found with `learnRays`: NVIDIA's extensions and opacity micromaps, both told to the whole device.
    if (!m.paks || _wcsicmp(m.paks, L"Client\\Content\\Paks") || !m.host || _wcsicmp(m.host, L"Client-Win64-Shipping.exe") || m.engine != wstring(L"4.26")) return false;
    s = savedMatch(m);
    s.extra |= 0xA0000;
    r = unrealrays::Match();
    return true;
}

static uint64_t compiledAt();
static wstring raysAskedPath(const Game& m) { return dataDir() + L"\\raysasked_" + m.id + L".bin"; }
static wstring raysOursPath(const Game& m) { return dataDir() + L"\\raysours_" + m.id + L".txt"; }  // some of its ray tracing was compiled here once
static bool makeHost(const wstring& work, bool runtime = false) {
    wchar_t self[32768];
    GetModuleFileNameW(nullptr, self, 32768);
    wstring host = hostPath(work);
    if (cur->paks) makeHostFolder(work);
    if (runtime) {
        wstring dll;
        UINT version = ownRuntime(*cur, dll);
        Exe x;
        size_t name[2] = {}, v = x.open(self) ? x.find("X3D12SDKVersion", &name[0]) : 0, p = v ? x.find("X3D12SDKPath", &name[1]) : 0;
        if (version && v && p) {
            CreateDirectoryW((host.substr(0, host.find_last_of(L'\\')) + L"\\D3D12").c_str(), nullptr);
            x.d[name[0]] = x.d[name[1]] = 'D';
            memcpy(&x.d[v], &version, sizeof version);
            CopyFileW((dll.substr(0, dll.find_last_of(L'\\')) + L"\\d3d12SDKLayers.dll").c_str(), (host.substr(0, host.find_last_of(L'\\')) + L"\\D3D12\\d3d12SDKLayers.dll").c_str(), FALSE);  // only to explain errors
            FILE* f = CopyFileW(dll.c_str(), (host.substr(0, host.find_last_of(L'\\')) + L"\\D3D12\\D3D12Core.dll").c_str(), FALSE) ? _wfopen(host.c_str(), L"wb") : nullptr;
            if (f) {
                bool ok = fwrite(x.d.data(), 1, x.d.size(), f) == x.d.size();
                ok = !fclose(f) && ok;
                if (ok) return true;
            }
        }
        fail(L"Could not use the game's own DirectX runtime");
        return false;
    }
    if (CopyFileW(self, host.c_str(), FALSE)) return true;
    fail(L"Could not create the compile process");
    return false;
}

static void compileUnreal(const wstring& work) {
    wstring host = hostPath(work), plan = work + L"\\plan.bin";
    wstring spec = wide(savedMatch(*cur).text());
    for (const wchar_t* old : {L"skipped.txt", L"crashed.txt", L"result.txt", L"slow.txt", L"result_again.txt", L"why.txt", L"mesh.txt", L"failed.txt", L"samples.txt"}) DeleteFileW((work + L"\\" + old).c_str());
    unreal::PlanHeader head = {};
    if (FILE* f = _wfopen(plan.c_str(), L"rb")) { if (fread(&head, sizeof head, 1, f) != 1) head.items = 0; fclose(f); }
    if (!head.items) { fail(L"There is nothing to compile. See plan.txt"); return; }

    unsigned long long before = cacheSize();
    update([&] { cur->st.phase = COMPILING; cur->st.total = head.items; cur->st.step = 0; cur->st.errors = cur->st.skipped = 0; });
    unsigned errors = 0, crashes = 0;
    removeTree(work + L"\\why");
    // Runs the helper until it gets to the end. `again`: only what was rejected before. False if it cannot go on.
    auto warm = [&](const wstring& how, bool again) {
        unsigned first = 0;
        for (;;) {
            unsigned childErrors = 0;
            bool finished = false;
            long long code = runHelper(host, L"--warm12 \"" + plan + L"\" " + std::to_wstring(first) + L" " + how + (again ? L" again" : L""), work, [&](const std::string& w, unsigned a, unsigned b) {
                if (w == "DONE") finished = true;
                childErrors = b;
                update([&] { cur->st.step = std::min(a, cur->st.total); cur->st.skipped = errors + b; });
            });
            errors += childErrors;
            if (finished || cancel) return true;
            if (code < 0 || (code >= 2 && code <= 8 && code != 7)) { fail(helperError(code)); return false; }
            if (++crashes > 30) { fail(L"The compile process stopped too many times"); return false; }
            // Set aside whatever was being compiled when it stopped and go on from the oldest of them.
            std::vector<uint8_t> raw;
            worker12::Flight flight = {};
            if (!worker::readFile((work + L"\\flight.bin").c_str(), raw) || raw.size() < sizeof flight) { fail(L"The compile process stopped (code " + std::to_wstring(code) + L")"); return false; }
            memcpy(&flight, raw.data(), sizeof flight);
            unsigned oldest = 0xffffffffu;  // of what was not finished
            FILE* f = _wfopen((work + L"\\crashed.txt").c_str(), L"ab");
            for (LONG i : flight.item) {
                if (i <= 0) continue;
                oldest = std::min(oldest, (unsigned)i - 1);
                errors++;
                if (f) fprintf(f, "%u\n", (unsigned)i - 1);
            }
            if (f) fclose(f);
            if (oldest == 0xffffffffu) { fail(L"The compile process stopped (code " + std::to_wstring(code) + L")"); return false; }
            first = std::min(oldest, flight.low > 0 ? (unsigned)flight.low : 0u);
        }
    };
    if (!warm(spec, false) || cancel) return;

    // Many rejected: look for a way of starting DirectX that takes them, and compile them again like that.
    if (errors > head.items / 50 + 1) {
        worker12::Spec base = savedMatch(*cur);
        wstring dll;
        unsigned own = ownRuntime(*cur, dll) ? 1 : 0, best = 0;
        worker12::Spec chosen;
        auto ask = [&](unsigned runtime, unsigned level, bool explain) {
            worker12::Spec s = base;
            s.runtime = runtime;
            s.level = level;
            if (!makeHost(work, runtime != 0)) return;
            unsigned made = 0, tried = 0;
            runHelper(host, L"--why12 \"" + plan + L"\" " + wide(s.text()) + (explain ? L" 1" : L" 0"), work, [&](const std::string& w, unsigned a, unsigned b) { if (w == "WHY") { made = a; tried = b; } if (w == "MESH") { best = b; chosen = s; } });
            if (!explain && made > best && made * 4 > tried) { best = made; chosen = s; }
        };
        for (unsigned runtime = 0; runtime <= own; runtime++) for (unsigned level = 0; level < 2; level++) if (!cancel) ask(runtime, level, false);
        if (!cancel) ask(own, 1, true);
        if (cancel) return;
        if (best) {
            if (!makeHost(work, chosen.runtime != 0)) return;
            unsigned total = errors;
            errors = 0;
            update([&] { cur->st.step = 0; cur->st.total = total; });
            if (!warm(wide(chosen.text()), true) || cancel) return;
        }
    }
    if (cancel) return;
    wstring remark;
    worker12::Spec testedSpec;
    unrealrays::Match testedMatch;
    const bool raysTested = rulesOf(*cur) == 0 || savedRays(*cur, testedSpec, testedMatch);  // Unreal 5: only the games it is known to match in
    const bool unrealRays = !isMessiah(*cur) && !isRed(*cur) && raysTested && exists(work + L"\\rays.bin") && !exists(noRaysPath(*cur));
    if (!isRed(*cur) && !unrealRays) DeleteFileW((raysCountPath(*cur)).c_str());
    wstring raysHow = wide(savedMatch(*cur).text());
    if (unrealRays) {
        worker12::Spec s;
        unrealrays::Match r;
        if (savedRays(*cur, s, r)) { if (!makeHost(work, s.runtime != 0)) return; raysHow = wide(s.text() + " " + r.text()); }
    }
    if (isRed(*cur) || unrealRays) {  // ray tracing, in a process of its own: if it fails, the rest is already done
        unsigned total = 0, bad = 0, reached = 0;
        bool finished = false;
        DeleteFileW((work + L"\\rays.txt").c_str());
        // Those that are already there are the game's, if nothing was compiled here before: when creating one of ours renews
        // the time of one of them, both are the same. They are also kept, for `learnRays`.
        const bool firstTime = readText(raysCountPath(*cur)).empty() && !exists(raysOursPath(*cur));
        std::map<worker12::CacheKey, uint32_t> earlier;
        const std::string program = unreal::lower(std::filesystem::path(host).filename().string());
        if (unrealRays) for (auto& e : worker12::cacheEntries(program)) if (e.type == 0x21) earlier[e.key] = e.when;
        if (firstTime && earlier.size() >= 20) if (FILE* f = _wfopen(raysAskedPath(*cur).c_str(), L"wb")) {
            const uint64_t before = 0;
            fwrite(&before, 8, 1, f);
            for (auto& e : earlier) { fwrite(&e.first.first, 8, 1, f); fwrite(&e.first.second, 8, 1, f); }
            fclose(f);
        }
        DeleteFileW((raysCountPath(*cur)).c_str());
        // No list yet, but the game was played after the last compile: what has a later time was asked for by the game.
        if (unrealRays && !firstTime && !exists(raysAskedPath(*cur))) {
            const uint64_t last = compiledAt();
            std::vector<worker12::CacheKey> later;
            if (last) for (auto& e : earlier) if (e.second > last) later.push_back(e.first);
            if (later.size() >= 20) if (FILE* f = _wfopen(raysAskedPath(*cur).c_str(), L"wb")) {
                const uint64_t before = 0;
                fwrite(&before, 8, 1, f);
                for (auto& k : later) { fwrite(&k.first, 8, 1, f); fwrite(&k.second, 8, 1, f); }
                fclose(f);
            }
        }
        // The game's list may also be of another day: a key that comes out equal is the same shader, whenever it was.
        std::set<worker12::CacheKey> game;
        std::vector<uint8_t> asked;
        if (unrealRays && worker::readFile(raysAskedPath(*cur).c_str(), asked) && asked.size() >= 8 && asked.size() % 16 == 8)
            for (size_t i = 8; i < asked.size(); i += 16) { worker12::CacheKey k; memcpy(&k.first, &asked[i], 8); memcpy(&k.second, &asked[i + 8], 8); game.insert(k); }
        update([&] { cur->st.step = 0; cur->st.total = 1; cur->st.rays = true; });
        struct Off { ~Off() { update([] { cur->st.rays = false; }); } } off;
        for (int again = 0; again < (unrealRays ? 6 : 1) && !finished && !cancel; again++) {
            runHelper(host, (unrealRays ? L"--unrealrays12 \"" : L"--rays12 \"") + plan + L"\"" + (unrealRays ? L" " + std::to_wstring(reached) + L" " + raysHow : wstring()), work, [&](const std::string& w, unsigned a, unsigned b) {
                if (w == "RAYS") { total = b; reached = a; finished = a == b; update([&] { cur->st.step = a; cur->st.total = b; }); }
                if (w == "RAYSBAD") bad = a;
            });
            if (!total) break;
            reached += 24;  // those that were being compiled when it stopped are left out
        }
        if (unrealRays && total) if (FILE* c = _wfopen(raysOursPath(*cur).c_str(), L"wb")) fclose(c);
        if (cancel) return;
        Sleep(2000);
        // Counted here because the driver leaves them in its files when the helper ends.
        unsigned kept = 0, again = 0;
        for (auto& e : worker12::cacheEntries(program)) {
            if (e.type != 0x21) continue;
            kept++;
            auto i = earlier.find(e.key);
            again += game.count(e.key) && (i == earlier.end() || i->second != e.when);
        }
        if (!game.empty()) if (FILE* c = _wfopen((work + L"\\rays.txt").c_str(), L"ab")) {
            fprintf(c, "\nThe game had left: %zu. Of those, made again by this compile: %u\n", game.size(), again);
            fclose(c);
        }
        if (FILE* c = _wfopen((raysCountPath(*cur)).c_str(), L"wb")) { fprintf(c, "%u\n", kept); fclose(c); }
        if (!finished) remark = L"Compiled, except ray tracing: see rays.txt";
        else if (bad) remark = L"Compiled, except " + std::to_wstring(bad) + L" of " + std::to_wstring(total) + (unrealRays ? L" ray tracing shaders" : L" ray tracing pipelines");
        else if (total) remark = L"Compiled, with " + std::to_wstring(total) + (unrealRays ? L" ray tracing shaders" : L" ray tracing pipelines");
        if (finished && total && game.size() >= 20) remark += L" (" + std::to_wstring(again) + L" of the game's " + std::to_wstring(game.size()) + L" matched)";
    }
    if (remark.empty() && exists(listOnlyPath(*cur))) remark = listOnly ? L"Compiled: the " + std::to_wstring(head.items) + L" pipelines of the game's own list" : wstring(L"Compiled everything: this game has no list of its own");
    // What the search and the keys of Fortnite gave is in plan.txt and not_read.txt, not on the card.
    if (isFortnite(*cur)) if (FILE* c = _wfopen((work + L"\\result.txt").c_str(), L"ab")) {
        fprintf(c, "\nFound inside other files: %u shaders. Locked packages: %u. Files not read: %u. Shaders only with the keys: %u\n", hiddenOnes, shutPackages, unreadFiles, withKeys);
        fclose(c);
    }
    Sleep(2000);
    unsigned long long after = cacheSize();
    update([&] {
        if (errors > head.items / 50 + 1) { cur->st.errors = errors; cur->st.skipped = 0; }
        cur->st.message = remark;
        cur->st.phase = DONE;
        cur->st.cacheMB = after > before ? (after - before) / 1048576.0 : 0;
        cur->st.elapsed = GetTickCount() - cur->st.started;
    });
    saveResult();
}

// ---------------------------------------------------------------- recorder
// A d3d12.dll placed next to the game's exe that notes every pipeline the game creates. Only on request, and
// never for games with anti-cheat.
// In Unity it is a version.dll: with ours as d3d12.dll, PEAK closed (DirectML looks for that name).
// Also in the games of Unreal with Epic's library: its overlay hooks D3D12CreateDevice in both files called d3d12.dll, ours
// and Windows', and they call each other for ever (Ready or Not).
static bool hasEpic(const Game& m);
static bool asVersion(const Game& m) { return plainUnity(m) || (m.paks && hasEpic(m)); }
static wstring recorderFile(const Game& m) { return asVersion(m) ? L"version.dll" : isSims(m) ? L"d3d11.dll" : L"d3d12.dll"; }
static wstring recorderPath(const Game& m) {
    wstring old = hostFolder(m) + L"\\d3d12.dll";  // the one v73 left in Unity games, to take it away
    return asVersion(m) && readText(old).find("ShaderWarmRecorder") != std::string::npos ? old : hostFolder(m) + L"\\" + recorderFile(m);
}
static bool isRecorder(const wstring& file) { return readText(file).find("ShaderWarmRecorder") != std::string::npos; }
static wstring recordingPath(const Game& m) {
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return wstring(local) + L"\\ShaderWarm\\recordings\\" + (plainUnity(m) || !m.host ? m.exe : m.host) + L".txt";
}
// Steam's number of a game in one of its libraries, and the "steamapps" folder of that library; empty if it is not from there.
static wstring steamApp(const Game& m, wstring* library = nullptr) {
    const wstring common = m.dir.substr(0, m.dir.find_last_of(L'\\')), apps = common.substr(0, common.find_last_of(L'\\'));
    const std::string want = "\"installdir\"", name = unreal::lower(utf8(m.dir.substr(m.dir.find_last_of(L'\\') + 1)));
    wstring found;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((apps + L"\\appmanifest_*.acf").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return found;
    do {
        std::string t = unreal::lower(readText(apps + L"\\" + fd.cFileName));
        size_t p = t.find(want), a = p == std::string::npos ? p : t.find('"', p + want.size()), b = a == std::string::npos ? a : t.find('"', a + 1);
        if (b == std::string::npos || t.substr(a + 1, b - a - 1) != name) continue;
        wstring number = fd.cFileName;
        found = number.substr(12, number.size() - 16);
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    if (library) *library = apps;
    return found;
}
// The anti-cheat whose files are in a folder, or empty
static wstring antiCheatIn(const wstring& dir, int depth) {
    static const std::vector<std::pair<const char*, const wchar_t*>> parts = {  // part of a name
        {"easyanticheat", L"Easy Anti-Cheat"}, {"start_protected_game", L"Easy Anti-Cheat"}, {"battleye", L"BattlEye"}, {"beservice", L"BattlEye"}, {"hoyokprotect", L"HoYoverse's anti-cheat"},
        {"mhyprot", L"HoYoverse's anti-cheat"}, {"eaanticheat", L"EA anti-cheat"}, {"gameguard", L"nProtect GameGuard"}, {"xigncode", L"XIGNCODE"},
        {"neacsafe", L"NetEase's anti-cheat"}, {"neacclient", L"NetEase's anti-cheat"}, {"anticheatexpert", L"Anti-Cheat Expert"}, {"ace-base", L"Anti-Cheat Expert"}, {"tenprotect", L"Tencent's anti-cheat"},
        {"tessafe", L"Tencent's anti-cheat"}, {"ncguard", L"NCGuard"}, {"punkbuster", L"PunkBuster"}, {"pnkbstr", L"PunkBuster"}, {"hshield", L"HackShield"}, {"blackcall", L"BlackCipher"}, {"denuvo-anti-cheat", L"Denuvo Anti-Cheat"},
        {"denuvoac", L"Denuvo Anti-Cheat"}};
    static const std::vector<std::pair<const char*, const wchar_t*>> whole = {  // some do not leave a file of their own: the games
        {"randgrid.sys", L"Ricochet"}, {"sguard", L"Anti-Cheat Expert"}, {"sguard64.exe", L"Anti-Cheat Expert"}, {"sguardsvc64.exe", L"Anti-Cheat Expert"}, {"beclient.dll", L"BattlEye"}, {"beclient_x64.dll", L"BattlEye"}, {"nprotect", L"nProtect GameGuard"}, {"vanguard", L"Riot Vanguard"},
        {"pbsvc.exe", L"PunkBuster"}, {"pbsv.dll", L"PunkBuster"}, {"equ8_conf.json", L"EQU8"}, {"arbiter.dll", L"Arbiter"}, {"elytra.exe", L"Elytra"}, {"vgk.sys", L"Riot Vanguard"},
        {"vgc.exe", L"Riot Vanguard"}, {"genshinimpact.exe", L"HoYoverse's anti-cheat"}, {"yuanshen.exe", L"HoYoverse's anti-cheat"}, {"starrail.exe", L"HoYoverse's anti-cheat"}, {"zenlesszonezero.exe", L"HoYoverse's anti-cheat"},
        {"bh3.exe", L"HoYoverse's anti-cheat"}, {"league of legends.exe", L"Riot Vanguard"}, {"valorant.exe", L"Riot Vanguard"}, {"warframe.x64.exe", L"Warframe's own anti-cheat"}, {"nep2.dll", L"NetEase's anti-cheat"},
        {"narakabladepoint.exe", L"NetEase's anti-cheat"}, {"marvel-win64-shipping.exe", L"NetEase's anti-cheat"}, {"discovery.exe", L"Elytra"}, {"wwm.exe", L"NetEase's own protection"}, {"overwatch.exe", L"Blizzard's anti-cheat"}, {"pathofexile.exe", L"Path of Exile's own anti-cheat"},
        {"pathofexilesteam.exe", L"Path of Exile's own anti-cheat"}, {"robloxplayerbeta.exe", L"Hyperion"}, {"cod.exe", L"Ricochet"}, {".build.info", L"Battle.net's anti-cheat"}, {".product.db", L"Battle.net's anti-cheat"}};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    wstring found;
    std::vector<wstring> inside;
    do {
        const std::string n = unreal::lower(utf8(fd.cFileName));
        for (auto& k : parts) if (found.empty() && n.find(k.first) != std::string::npos) found = k.second;
        for (auto& k : whole) if (found.empty() && n == k.first) found = k.second;
        if (depth > 0 && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && n != "." && n != "..") inside.push_back(dir + L"\\" + fd.cFileName);
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    for (size_t i = 0; i < inside.size() && found.empty(); i++) found = antiCheatIn(inside[i], depth - 1);
    return found;
}
static bool hasAntiCheat(const wstring& dir, int depth) { return !antiCheatIn(dir, depth).empty(); }
static wstring steamRoot();
// VAC, Valve's, is in no file of the game: Steam knows. `sure` false: it is from Steam, but its list could not be read.
static bool usesVac(const Game& m, bool& sure) {
    sure = true;
    if (isGmod(m)) return true;  // also a copy that is not in Steam's folders
    wstring app = steamApp(m);
    const bool steam = !app.empty();
    if (!steam) {  // from elsewhere: some have a file with the number
        for (const wstring& d : {m.dir, hostFolder(m)}) if (app.empty()) { const unsigned long n = strtoul(readText(d + L"\\steam_appid.txt").c_str(), nullptr, 10); if (n) app = std::to_wstring(n); }
        if (app.empty()) return false;
    }
    const vac::Answer a = vac::ask(steamRoot(), (uint32_t)wcstoul(app.c_str(), nullptr, 10));
    if (a == vac::UNKNOWN) sure = false;
    return a == vac::YES || (a == vac::UNKNOWN && steam);
}

static void toggleRecorder(HWND owner, Game& m) {
    wstring target = recorderPath(m);
    auto say = [&](const wstring& t, UINT icon) { MessageBoxW(owner, t.c_str(), L"CacheSmith", icon); };
    if (gameRunning(m)) { say(L"Close " + wstring(m.name) + L" first.", MB_ICONWARNING); return; }
    if (exists(target)) {
        if (!isRecorder(target)) { say(L"The game folder already has a " + recorderFile(m) + L" from something else (a mod?). It was left alone.", MB_ICONWARNING); return; }
        if (DeleteFileW(target.c_str())) say(L"Recorder removed. The game folder is as it was.", MB_ICONINFORMATION);
        else say(L"Could not remove " + target, MB_ICONWARNING);
        return;
    }
    wstring source = exeDir() + L"\\tools\\recorder\\" + recorderFile(m);
    if (!exists(source)) { say(L"tools\\recorder\\" + recorderFile(m) + L" is missing: extract the whole zip.", MB_ICONWARNING); return; }
    if (!exists(hostFolder(m) + L"\\" + (plainUnity(m) || !m.host ? m.exe : m.host))) { say(L"The game's exe was not found in\n" + hostFolder(m), MB_ICONWARNING); return; }
    if (hasAntiCheat(m.dir, 3)) { say(L"This game seems to use anti-cheat. The recorder could get your account banned, so it will not be installed.", MB_ICONWARNING); return; }
    wstring ask = L"This copies one file, " + recorderFile(m) + L", to\n" + hostFolder(m) +
                  L"\n\nWhile it is there, it notes the shaders the game compiles. It changes nothing else. Some games refuse to start "
                  L"with it; if so, remove it from this same menu.\n\nInstall it?";
    if (MessageBoxW(owner, ask.c_str(), L"CacheSmith", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    if (CopyFileW(source.c_str(), target.c_str(), TRUE))
        say(isSims(m) ? L"Recorder installed. Play for a while (a household, Build mode, Create a Sim...), close the game and choose Recompile: "
                        L"CacheSmith will also compile what the game was recorded doing. Remove the recorder afterwards from this same menu." :
            plainUnity(m) ? L"Recorder installed. Open the game in DirectX 12, play for a while and close it." : L"Recorder installed. Play for a while, close the game and choose \"Compare recording\".", MB_ICONINFORMATION);
    else say(L"Could not write to the game folder.", MB_ICONWARNING);
}

// DirectX 11 with a recording from the recorder's d3d11.dll (The Sims 4): after compiling every shader, what the game drew
// with is made again, so the driver also has each shader compiled as the game asks for it.
static void replay11(const wstring& work, const wstring& pack) {
    const wstring rec = recordingPath(*cur), codes = rec.substr(0, rec.size() - 4) + L".shaders.bin";
    std::string all = readText(rec);
    unsigned draws = 0;
    for (size_t at = 0; at < all.size(); at = all.find('\n', at) + 1) {
        if (!all.compare(at, 2, "D ") || !all.compare(at, 2, "L ")) draws++;
        if (all.find('\n', at) == std::string::npos) break;
    }
    if (!draws) return;
    const DWORD began = GetTickCount();
    update([&] { cur->st.phase = COMPILING; cur->st.step = 0; cur->st.total = draws; cur->st.message = L"Compiling what the game was recorded doing"; });
    DeleteFileW((work + L"\\replay.txt").c_str());
    long long code = runHelper(hostPath(work), L"--replay11 \"" + rec + L"\" " + (isSims(*cur) ? L"2" : L"1") + L" \"" + pack + L"\" \"" + codes + L"\"", work,
                               [&](const std::string& w, unsigned a, unsigned) { if (w == "AT" || w == "DONE") update([&] { cur->st.step = std::min(a, draws); }); });
    if (cancel) return;
    unsigned made = 0, lost = 0;
    std::string r = readText(work + L"\\replay.txt");
    size_t at = r.find("Made again: ");
    if (at != std::string::npos) made = (unsigned)atoi(r.c_str() + at + 12);
    at = r.find("Left out, a shader not found: ");
    if (at != std::string::npos) lost = (unsigned)atoi(r.c_str() + at + 30);
    update([&] {
        cur->st.phase = DONE;
        cur->st.message = code ? L"Compiled, but the recording could not be replayed (code " + std::to_wstring(code) + L")"
                        : L"Compiled, with " + std::to_wstring(made) + L" of " + std::to_wstring(draws) + L" recorded combinations" + (lost ? L" (" + std::to_wstring(lost) + L" without their shader)" : wstring());
        cur->st.elapsed += GetTickCount() - began;
    });
    saveResult();
}

enum Task { ANALYZE, COMPILE, COMPARE, CHECK, PLAYED, LEARN, LEARNRAYS };
static Task task = COMPILE;

// Where Winds Meet, DirectX 11: the driver files what it compiles under the feature level too, and it cannot be recorded (it is
// an online game). The game has been opened in that mode, so its own shaders are there: a sample of all of them is compiled
// with each level, and the right one is that in which some were already compiled. A "?" before the level: not found, a guess.
static wstring messiahLevel(const wstring& work, const wstring& pack, const wstring& host) {
    const wstring file = dataDir() + L"\\level" + suffix(*cur) + L".txt";
    std::string saved = readText(file);
    while (!saved.empty() && (unsigned char)saved.back() <= ' ') saved.pop_back();
    if (!saved.empty() && saved[0] != '?') return L" level=" + wide(saved);
    const std::string guess = saved.empty() ? "" : saved.substr(1);
    const wstring sample = work + L"\\sample.bin";
    {
        worker::Mapped all;
        FILE* f = all.open(pack.c_str()) ? _wfopen(sample.c_str(), L"wb") : nullptr;
        if (!f) return L" level=b000";
        const unsigned every = std::max(1u, cur->st.shaders / 800);
        unsigned i = 0;
        for (size_t at = 0; at + 4 <= all.size(); i++) {
            const size_t size = 4 + (size_t)(dxbc::u32(&all[at]) & 0x7fffffff);
            if (size > all.size() - at) break;
            if (i % every == 0) fwrite(&all[at], 1, size, f);
            at += size;
        }
        fclose(f);
    }
    const std::string program = [] { std::string t = utf8(cur->host); for (char& c : t) c = (char)tolower((unsigned char)c); return t; }();
    std::map<worker12::CacheKey, uint32_t> times;
    for (auto& e : worker12::cacheEntries(program)) if (e.type == 0x11) times[e.key] = e.when;
    if (times.empty()) {  // nothing to compare with: every level would find what the one before it has just compiled
        DeleteFileW(sample.c_str());
        if (FILE* f = _wfopen((work + L"\\level.txt").c_str(), L"wb")) { fprintf(f, "Nothing from this game in the cache yet. Used: %s\n", guess.empty() ? "b000" : guess.c_str()); fclose(f); }
        return L" level=" + wide(guess.empty() ? "b000" : guess);
    }
    FILE* log = _wfopen((work + L"\\level.txt").c_str(), L"wb");
    if (log) fprintf(log, "Compiled by the game or by this app before: %zu\n\nlevel  already there  new\n", times.size());
    std::string best;
    unsigned most = 0;
    for (const char* level : {"b000", "b100", "c000", "c100"}) {
        if (cancel) break;
        update([&] { cur->st.phase = COMPARING; cur->st.step = cur->st.total = 0; cur->st.message = L"Finding how the game starts DirectX 11..."; });
        runHelper(host, L"--warm \"" + sample + L"\" 0 level=" + wide(level), work, [](const std::string&, unsigned, unsigned) {});
        for (int i = 0; i < 30 && !cancel; i++) Sleep(100);  // the driver writes a little later
        unsigned there = 0, fresh = 0;
        for (auto& e : worker12::cacheEntries(program)) {
            if (e.type != 0x11) continue;
            auto t = times.find(e.key);
            if (t == times.end()) { fresh++; times[e.key] = e.when; continue; }
            if (t->second != e.when) { there++; t->second = e.when; }
        }
        if (log) { fprintf(log, "%s   %13u  %u\n", level, there, fresh); fflush(log); }
        if (level != guess && there > most) { most = there; best = level; }  // with the guess, those there are this app's
        // Enough: what comes next would find what this one has just compiled (the key was the same with the four in Where Winds Meet).
        if (level != guess && there >= 10) break;
    }
    const bool found = most >= 10;
    if (!found) best = guess.empty() ? "b000" : guess;
    if (log) { fprintf(log, "\n%s%s\n", found ? "The game's: " : "Not found; used: ", best.c_str()); fclose(log); }
    DeleteFileW(sample.c_str());
    if (!cancel) if (FILE* f = _wfopen(file.c_str(), L"wb")) { fprintf(f, "%s%s", found ? "" : "?", best.c_str()); fclose(f); }
    update([&] { cur->st.message.clear(); });
    return L" level=" + wide(best);
}

static void unreal11(const wstring& work) {
    int riotMissing = -1;  // after looking in every archive
    struct Stopped {};
    update([&] { cur->st.phase = ANALYZING; });
    uint8_t key[32];
    bool keyed = savedKey(*cur, key);
    wstring pack = work + L"\\shaders.bin";
    try {
        unreal::Plan p;
        if (isRiot(*cur)) {
            std::vector<uint8_t> wad;
            if (!worker::readFile((cur->dir + L"\\" + riot::ARCHIVE).c_str(), wad)) throw std::runtime_error("its shader archive could not be opened");
            struct Pack { FILE* f; ~Pack() { if (f) fclose(f); } } out{_wfopen(pack.c_str(), L"wb")};
            if (!out.f) throw std::runtime_error("cannot write to the work folder");
            std::set<std::string> known;
            p.shaders = riot::extract(wad, out.f, [](unsigned done, unsigned total, unsigned) {
                if (cancel) throw Stopped();
                update([&] { cur->st.step = done; cur->st.total = total; });
                return true;
            }, &known);
            if (!p.shaders) throw std::runtime_error("there were no shaders in its archive");
            if (FILE* f = _wfopen((work + L"\\plan.txt").c_str(), L"wb")) { fprintf(f, "League of Legends, %s\n%u different DirectX 11 shaders in ShaderCache.dx11.wad.client\n", gameVersion(*cur).c_str(), p.shaders); fclose(f); }
            if (task == ANALYZE) {  // also every other archive, in case Riot puts shaders somewhere else
                struct Report { FILE* f; ~Report() { if (f) fclose(f); } } report{_wfopen((work + L"\\plan.txt").c_str(), L"ab")};
                std::vector<std::filesystem::path> all;
                for (auto& x : std::filesystem::recursive_directory_iterator(cur->dir + L"\\Game")) if (x.path().extension() == L".client") all.push_back(x.path());
                std::sort(all.begin(), all.end());
                update([&] { cur->st.step = 0; cur->st.total = (unsigned)all.size(); });
                std::set<std::string> missing;
                riot::Found sum;
                if (report.f) fprintf(report.f, "\nEvery archive: files inside, those with shaders, shaders, not in the one above; textures in pieces, not opened; unreadable\n");
                for (auto& x : all) {
                    if (cancel) throw Stopped();
                    worker::Mapped m;
                    riot::Found r;
                    if (m.open(x.c_str())) r = riot::look(m.data(), m.size(), known, missing, [] { if (cancel) throw Stopped(); });
                    else r.bad = 1;
                    if (report.f) { fprintf(report.f, "%7u %6u %7u %6u  %7u %4u  %s\n", r.files, r.withShaders, r.shaders, r.missing, r.pieces, r.bad, utf8(x.filename().wstring()).c_str()); fflush(report.f); }
                    sum.files += r.files; sum.withShaders += r.withShaders; sum.missing += r.missing; sum.bad += r.bad;
                    update([&] { cur->st.step++; });
                }
                if (report.f) fprintf(report.f, "\nIn all: %u archives, %u files, %u shaders that are not in ShaderCache.dx11.wad.client, %u unreadable\n", (unsigned)all.size(), sum.files, sum.missing, sum.bad);
                riotMissing = (int)sum.missing;
            }
        } else if (isNier(*cur)) {
            struct Pack { FILE* f; ~Pack() { if (f) fclose(f); } } out{_wfopen(pack.c_str(), L"wb")};
            if (!out.f) throw std::runtime_error("cannot write to the work folder");
            std::string report;
            std::set<std::string> known;
            p.shaders = nier::extract(cur->dir + L"\\" + cur->paks, out.f, [](unsigned done, unsigned total) {
                if (cancel) throw Stopped();
                update([&] { cur->st.step = done; cur->st.total = total; });
            }, report, &known);
            if (!p.shaders) throw std::runtime_error("there were no shaders in its archives");
            if (task == ANALYZE) {  // also every other file, in case there are more shaders somewhere else
                report += "\nEvery file of every archive:\n";
                const nier::Found all = nier::look(cur->dir + L"\\" + cur->paks, known, [](unsigned done, unsigned total) { update([&] { cur->st.step = done; cur->st.total = total; }); return !cancel; }, report);
                if (cancel) throw Stopped();
                report += "\nIn all: " + std::to_string(all.archives) + " archives, " + std::to_string(all.files) + " files, " + std::to_string(all.shaders) + " shaders in " + std::to_string(all.withShaders) + " of them; " + std::to_string(all.missing) + " not in the list, " + std::to_string(all.bad) + " files not read\n";
                riotMissing = (int)all.missing;
            }
            if (FILE* f = _wfopen((work + L"\\plan.txt").c_str(), L"wb")) { fprintf(f, "NieR:Automata: %u different DirectX 11 shaders\n\n%s", p.shaders, report.c_str()); fclose(f); }
        } else if (isPubg(*cur)) p = walk::pack11(cur->dir + L"\\" + cur->paks, pack, work, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        });
        else if (isFrost(*cur)) p = frostbite::plan(cur->dir, work, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        }, true);
        else if (isTank(*cur)) p = tank::pack11(cur->dir, pack, work, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        });
        else if (isRe(*cur)) p = reengine::plan(cur->dir, work, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        }, false, pack);
        else if (isMessiah(*cur)) p = messiah::pack11(cur->dir + L"\\LocalData\\Cache\\LocalShaders\\dx11", pack, work, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        });
        else p = unreal::extract11(cur->dir + L"\\" + cur->paks, pack, [](unsigned done, unsigned total) {
            if (cancel) throw Stopped();
            update([&] { cur->st.step = done; cur->st.total = total; });
        }, keyed ? key : nullptr);
        if (!p.error.empty()) { fail(wide(p.error)); return; }
        update([&] {
            cur->st.shaders = p.shaders;
            cur->st.phase = PLANNED;
            cur->st.message = L"Ready: " + std::to_wstring(p.shaders) + L" DirectX 11 shaders";
            if (riotMissing >= 0) cur->st.message += L"; " + std::to_wstring(riotMissing) + (isNier(*cur) ? L" more in the rest of its files" : L" more outside the main archive");
            cur->st.elapsed = GetTickCount() - cur->st.started;
        });
    } catch (Stopped&) {
        return;
    } catch (std::exception& x) {
        fail(L"Could not read the game: " + wide(x.what()));
        return;
    }
    if (task != COMPILE || cancel) return;
    update([&] { cur->st.message.clear(); });
    compileAll(work, pack);
    if (isMessiah(*cur) || isTank(*cur) || isPubg(*cur) || isFrost(*cur)) DeleteFileW(pack.c_str());  // some GB, and made again in seconds
}

static unsigned offerLearn = 0;  // how many shaders it could recover; asked when the job ends
// The same question for ray tracing in Unreal 4.26 to 5.4: what the game left has type 0x21. First, with the engine's own
// shaders, how the process works; then the size of the payload; and last, with some of the materials', theirs.
static uint64_t compiledAt();
static void learnRays(const wstring& work) {
    std::string program = utf8(cur->host);
    for (char& c : program) c = (char)tolower((unsigned char)c);
    if (!exists(work + L"\\rays.bin")) { fail(L"This game has no ray tracing shaders that CacheSmith can compile"); return; }
    struct Log { FILE* f; ~Log() { if (f) fclose(f); } } log{_wfopen((work + L"\\learn_rays.txt").c_str(), L"wb")};
    if (!log.f) { fail(L"Could not write to the work folder"); return; }
    const uint64_t done = compiledAt();
    std::map<worker12::CacheKey, uint32_t> times;
    std::set<worker12::CacheKey> game;
    for (auto& e : worker12::cacheEntries(program)) if (e.type == 0x21) times[e.key] = e.when;
    // What the game asked for, as it was before the first test.
    std::vector<uint8_t> d;
    uint64_t when = 0;
    if (worker::readFile(raysAskedPath(*cur).c_str(), d) && d.size() >= 8 && (d.size() - 8) % 16 == 0) memcpy(&when, d.data(), 8);
    unsigned fresh = 0;
    for (auto& t : times) fresh += t.second > done;
    const bool kept = d.size() > 8 && (when == done || (!when && fresh < 20));  // 0: what the game had left before the first compile here
    if (kept) for (size_t i = 8; i < d.size(); i += 16) { worker12::CacheKey k; memcpy(&k.first, &d[i], 8); memcpy(&k.second, &d[i + 8], 8); game.insert(k); }
    else {
        for (auto& t : times) if (t.second > done) game.insert(t.first);
    }
    if (!kept || when != done) {
        if (game.size() >= 20) if (FILE* f = _wfopen(raysAskedPath(*cur).c_str(), L"wb")) {
            fwrite(&done, 8, 1, f);
            for (auto& k : game) { fwrite(&k.first, 8, 1, f); fwrite(&k.second, 8, 1, f); }
            fclose(f);
        }
    }
    if (game.size() < 20) { fail(L"The game has not left enough ray tracing in the cache: compile, play with it on for a few minutes and try again"); return; }
    fprintf(log.f, "The game asked for %u ray tracing shaders\n\n  found    new   created\n", (unsigned)game.size());
    const bool agility = [] { wstring dll; return ownRuntime(*cur, dll) != 0; }();
    unsigned step = 0, host = ~0u;
    bool broken = false;
    auto test = [&](const worker12::Spec& s, const unrealrays::Match& r, unsigned materials) -> unsigned {
        if (host != s.runtime) { if (!makeHost(work, s.runtime != 0)) { broken = true; return 0; } host = s.runtime; }
        unsigned made = 0, total = 0, found = 0, added = 0, dumps = 1, device = 1, slots = 1, states = 1;
        long long code = runHelper(hostPath(work), L"--tryrays12 \"" + work + L"\\plan.bin\" " + wide(s.text()) + L" " + wide(r.text()) + L" " + std::to_wstring(materials), work,
                                   [&](const std::string& w, unsigned a, unsigned b) { if (w == "TRIED") { made = a; total = b; } if (w == "AFTERMATH") { dumps = a; device = b; } if (w == "NVAPI") { slots = a; states = b; } });
        for (int i = 0; i < 20 && !cancel; i++) Sleep(100);
        if (cancel) return 0;
        for (auto& e : worker12::cacheEntries(program)) {
            if (e.type != 0x21) continue;
            auto t = times.find(e.key);
            if (t == times.end()) { added++; times[e.key] = e.when; continue; }
            if (t->second == e.when) continue;
            t->second = e.when;
            found += game.count(e.key);
        }
        fprintf(log.f, "%7u %6u   %u of %u  %s; rays %s%s", found, added, made, total, s.words().c_str(), r.text().c_str(), materials ? ", materials" : "");
        if (s.aftermath) fprintf(log.f, "  (Aftermath: %08X %08X)", dumps, device);
        if (s.extra & 0xE0000) fprintf(log.f, "  (NVIDIA's library: %d %d)", (int)slots, (int)states);
        if (!total) fprintf(log.f, "  (did not finish: %lld)", code);
        fputc('\n', log.f);
        fflush(log.f);
        update([&] { cur->st.step = std::min(++step, cur->st.total); });
        return found;
    };
    const worker12::Spec before = savedMatch(*cur);
    auto finish = [&](const worker12::Spec& s, const unrealrays::Match& r, bool found, unsigned engine, unsigned materials) {
        fprintf(log.f, "\nBest: %s; rays %s\n", s.words().c_str(), r.text().c_str());
        bool saved = false;
        if (found) if (FILE* f = _wfopen(raysMatchPath(*cur).c_str(), L"wb")) {
            saved = fputs((s.text() + " " + r.text()).c_str(), f) >= 0;
            saved = !fclose(f) && saved;
        }
        loadResult(*cur);
        update([&] { cur->st.message = !found ? wstring(L"No variation matched the game's ray tracing. See learn_rays.txt")
                                     : saved ? L"Ray tracing found (" + std::to_wstring(engine) + L" and " + std::to_wstring(materials) + L"): clean the cache and recompile"
                                             : wstring(L"Ray tracing found, but it could not be saved"); });
    };
    if (rulesOf(*cur)) {
        // Unreal 5: a few of the materials' shaders in every form the root signatures may have, in a process set up each time
        // in another way. When some come out equal to the game's, which of the forms it was.
        typedef unrealrays::Match W;
        struct Setup { unsigned extra, how, payload; int what; };
        std::vector<Setup> setups;
        for (unsigned payload : {0, 64}) {
            for (unsigned extra : {0xA0000, 0, 0x20000, 0x80000}) setups.push_back({extra, 0, payload, -1});
            for (unsigned extra : {0, 0x80000, 0xC0000, 0x40000}) setups.push_back({extra, W::THREAD, payload, -1});
            for (unsigned extra : {0xE0000, 0xC0000, 0x60000, 0x40000}) setups.push_back({extra, 0, payload, -1});
            if (agility) for (unsigned extra : {0, 0x20000, 0x80000, 0xA0000}) setups.push_back({extra, 0, payload, 0});
            if (agility) for (unsigned extra : {0, 0x80000}) setups.push_back({extra, W::THREAD, payload, 0});
            if (!payload) for (unsigned how : {(int)W::DEEP, (int)W::CLOSED, 1 * W::MORE, 2 * W::MORE}) for (unsigned extra : {0, 0xA0000}) setups.push_back({extra, how, payload, -1});
            if (!payload) for (int what : {1, 2}) setups.push_back({0, 0, payload, what});
        }
        const unsigned FEW = 100;
        const std::vector<unsigned> tables = {0, W::SLOT, W::SLOT | W::BEFORE, W::SLOT | W::FIRST}, numbers = {0, W::SIX, W::OLD, W::FOUR};
        update([&] { cur->st.phase = COMPARING; cur->st.step = 0; cur->st.total = (unsigned)setups.size() + 20; });
        // When the form is known already (a recording, or another game's), only the process is left to find: the engine's own
        // shaders are enough, and most games ask for many of them.
        worker12::Spec known;
        unrealrays::Match form;
        if (savedRays(*cur, known, form) && form.way) {
            for (auto& x : setups) {
                if (x.payload) continue;
                worker12::Spec s = before;
                s.extra |= x.extra;
                if (x.what >= 0) *s.at(x.what) = 1;
                unrealrays::Match r = form;
                r.way |= x.how;
                if (r.engine.empty()) r.engine = {0};
                const unsigned some = test(s, r, 0);
                if (cancel || broken) return;
                if (some < 3) continue;
                fprintf(log.f, "\nThe materials'\n");
                const unsigned most = test(s, r, 3000);
                if (cancel || broken) return;
                finish(s, r, true, some, most);
                return;
            }
        }
        for (auto& x : setups) {
            worker12::Spec s = before;
            s.extra |= x.extra;
            if (x.what >= 0) *s.at(x.what) = 1;
            unrealrays::Match r;
            r.way = x.how | W::SWEEP;
            r.engine = {0};
            r.material = x.payload;
            const unsigned some = test(s, r, FEW);
            if (cancel || broken) return;
            if (!some) continue;
            fprintf(log.f, "\nWhich form\n");
            unsigned top = 0;
            unrealrays::Match best = r;
            for (unsigned plain : {0, (int)W::PLAIN}) for (unsigned table : tables) for (unsigned n : numbers) {
                if (top * 2 > some) break;
                r.way = x.how | plain | table | n;
                const unsigned found = test(s, r, FEW);
                if (cancel || broken) return;
                if (found > top) { top = found; best = r; }
            }
            fprintf(log.f, "\nMore of them\n");
            const unsigned most = top ? test(s, best, 3000) : 0;
            if (cancel || broken) return;
            finish(s, best, top > 0, top, most);
            return;
        }
        finish(before, unrealrays::Match(), false, 0, 0);
        return;
    }
    struct Way { worker12::Spec s; unrealrays::Match r; };
    std::vector<Way> ways;
    auto add = [&](unsigned reports, unsigned extra = 0, unsigned how = 0, int what = -1) {
        Way w;
        w.s = before;
        w.s.aftermath = reports;
        w.s.extra |= extra;
        if (what >= 0) *w.s.at(what) = 1;
        w.r.way = how;
        w.r.engine = {24, 32};
        ways.push_back(w);
    };
    const unsigned mine = before.aftermath;
    enum { CLOSED = unrealrays::Match::CLOSED, THREAD = unrealrays::Match::THREAD, DEEP = unrealrays::Match::DEEP };
    add(mine);
    add(mine, 0xA0000);  // Wuthering Waves
    add(mine, 0x20000); add(mine, 0, THREAD); add(mine, 0x80000); add(mine, 0x40000); add(mine, 0xC0000); add(mine, 0xE0000);
    for (int what : {1, 2}) add(mine, 0, 0, what);
    if (agility) { add(mine, 0, 0, 0); add(mine, 0x20000, 0, 0); add(mine, 0x80000, 0, 0); add(mine, 0xA0000, 0, 0); }
    add(mine, 0, DEEP); add(mine, 0, CLOSED);
    if (exists(worker12::Aftermath::file(cur->dir).wstring()))
        for (unsigned a : {0, 4, 2, 44, 85, 74, 64, 94, 104, 54, 24, 34, 14, 154, 144, 174, 164}) if (a != mine) { add(a); if (!a) { add(a, 0x20000); add(a, 0, THREAD); } }
    std::vector<unsigned> sizes = {12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 96, 112, 128};
    update([&] { cur->st.phase = COMPARING; cur->st.step = 0; cur->st.total = (unsigned)(ways.size() + sizes.size() + 6); });
    unsigned top = 0;
    Way best = ways[0];
    for (auto& w : ways) {
        unsigned n = test(w.s, w.r, 0);
        if (cancel || broken) return;
        if (n > top) { top = n; best = w; }
        if (top >= 3) break;  // five of them are made by every game when it starts
    }
    fprintf(log.f, "\nPayload of the engine's shaders\n");
    std::vector<std::pair<unsigned, unsigned>> good;  // how many, payload
    for (unsigned p : sizes) {
        unrealrays::Match r = best.r;
        r.engine = {p};
        unsigned n = test(best.s, r, 0);
        if (cancel || broken) return;
        if (n) good.push_back({n, p});
    }
    std::sort(good.rbegin(), good.rend());
    best.r.engine.clear();
    if (good.size() >= 10) good.resize(1);  // any size gives the same: it is not part of what the driver looks at
    for (auto& g : good) best.r.engine.push_back(g.second);
    fprintf(log.f, "\nPayload of the materials' shaders\n");
    std::vector<unsigned> candidates = {0};
    for (auto& g : good) if (g.second > 32 && candidates.size() < 5) candidates.push_back(g.second);
    if (good.size() == 1) candidates.resize(1);
    if (good.empty()) candidates.push_back(64);
    unsigned most = 0;
    for (unsigned p : candidates) {
        unrealrays::Match r = best.r;
        r.material = p;
        unsigned n = test(best.s, r, 3000);
        if (cancel || broken) return;
        if (n > most) { most = n; best.r.material = p; }
    }
    const bool found = !good.empty() || most;
    finish(best.s, best.r, found, good.empty() ? 0 : good[0].first, most);
}

static const UINT WM_OFFER = WM_APP + 1, WM_CHOOSE = WM_APP + 2;

// After compiling and playing: how much of what was compiled the game used, read from the driver's cache.
// The overlay of Epic Online Services changes the key of every shader (The Outlast Trials: 2 of ours used with it, 7,850
// without it); see `overlayGame`. True if Windows has it on and the game brings Epic's library.
static const unsigned OVERLAY = ~0u;  // in offerLearn: tell about it instead
static bool epicOverlay(const Game& m) {
    wchar_t folder[1024];
    bool on = false;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        DWORD size = sizeof folder;
        on = on || (!RegGetValueW(root, L"SOFTWARE\\Epic Games\\EOS", L"OverlayPath", RRF_RT_REG_SZ, nullptr, folder, &size) && *folder && exists(wstring(folder) + L"\\EOSOVH-Win64-Shipping.dll"));
    }
    return on && hasEpic(m);
}
static bool hasEpic(const Game& m) {  // the game brings Epic's library
    static std::map<wstring, bool> known;  // the menu asks every time
    static std::mutex one;
    std::lock_guard<std::mutex> guard(one);
    auto it = known.find(m.dir);
    if (it != known.end()) return it->second;
    bool& has = known[m.dir];
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator i(m.dir, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && i != end; i.increment(ec))
        if (!_wcsicmp(i->path().filename().c_str(), L"EOSSDK-Win64-Shipping.dll")) return has = true;
    return has = false;
}

static void afterPlaying(const wstring& work) {
    loadResult(*cur);
    DWORD lasted = cur->st.elapsed;  // how long the last compile took
    update([&] { cur->st.phase = COMPARING; cur->st.step = cur->st.total = 0; });
    wstring index = work + L"\\cache_index.bin";
    DeleteFileW(index.c_str());
    // Not for League of Legends: Vanguard is running after playing, and the helper has the game's name.
    if (!isRiot(*cur) && !makeHost(work)) return;
    wchar_t self[32768];
    GetModuleFileNameW(nullptr, self, 32768);
    long long code = isRiot(*cur) ? runHelper(self, L"--index-of \"" + work + L"\\plan.bin\" \"" + cur->host + L"\"", work, [](const std::string&, unsigned, unsigned) {})
                                  : runHelper(hostPath(work), L"--index12 \"" + work + L"\\plan.bin\"", work, [](const std::string&, unsigned, unsigned) {});
    if (cancel) return;
    std::vector<uint8_t> d;
    if (code) { fail(L"Could not read the cache (code " + std::to_wstring(code) + L")"); return; }
    worker::readFile(index.c_str(), d);
    const uint64_t done = compiledAt();
    // Final code has type 0x41. When a game asks for it, the driver also writes a part of type 0x11, with the same key
    // plus 16; the improved versions (0x42) have keys of their own.
    using Key = std::pair<uint64_t, uint64_t>;
    std::map<Key, uint32_t> code41;
    std::vector<Key> asked;
    unsigned before11 = 0;
    unsigned whole = 0;  // 0x81: another part that goes with each shader the game reads
    unsigned ours = 0, used = 0, added = 0, improved = 0, same = 0;  // same: compiled by the game though ours had that very code
    std::set<uint64_t> codes;
    std::vector<uint64_t> theirs;
    for (size_t i = 0; i + 48 <= d.size(); i += 48) {
        uint32_t type, when;
        Key k;
        memcpy(&k.first, &d[i], 8);
        memcpy(&k.second, &d[i + 8], 8);
        memcpy(&type, &d[i + 16], 4);
        memcpy(&when, &d[i + 24], 4);
        if (type == 0x41) {
            uint64_t sum;
            memcpy(&sum, &d[i + 32], 8);
            code41.emplace(k, when);
            if (when <= done) { ours++; codes.insert(sum); } else { added++; theirs.push_back(sum); }
        }
        if (type == 0x11 && when > done) { k.first -= 16; asked.push_back(k); }
        if (type == 0x81 && when > done) whole++;
        if (type == 0x42 && when > done) improved++;
    }
    for (uint64_t sum : theirs) same += codes.count(sum) != 0;
    // DirectX 11 writes its parts without final code: a game with many of those, and none of the others, was played in that mode.
    unsigned elsewhere = 0;
    if (!code41.empty()) for (const Key& k : asked) elsewhere += !code41.count(k);
    if (plainUnity(*cur) ? cur->api != 12 : cur->api == 11) { code41.clear(); theirs.clear(); ours = added = improved = same = 0; }  // those are from its DirectX 12 mode
    if (code41.empty()) {
        // In DirectX 11 there is only the part of type 0x11. Using one renews its time where it is, so what this app
        // compiled is told apart by its place in the file: between the first and the last entry of that moment.
        uint64_t begin = done - std::min<uint64_t>(done, lasted / 1000 + 3);
        struct Entry { uint32_t type, when; };
        std::vector<Entry> file;
        auto count = [&] {
            size_t a = file.size(), b = 0;
            for (size_t i = 0; i < file.size(); i++) if (file[i].when >= begin && file[i].when <= done) { a = std::min(a, i); b = i + 1; }
            // The first ones may have been used by the game too, so their time no longer says they are from that moment.
            while (b && a && file[a - 1].when > done) a--;
            for (size_t i = 0; i < file.size(); i++) {
                if (file[i].type != 0x11) continue;
                bool mine = i >= a && i < b, later = file[i].when > done;
                ours += mine;
                used += mine && later;
                before11 += later && i < a;  // compiled before, by the game itself or in another compile
                added += later && i >= b;  // what comes before was there when the compile ended
            }
            file.clear();
        };
        for (size_t i = 0; i + 48 <= d.size(); i += 48) {
            if (!memcmp(&d[i], "FILE", 4) && std::all_of(&d[i + 32], &d[i] + 48, [](uint8_t c) { return !c; })) { count(); continue; }
            Entry e;
            memcpy(&e.type, &d[i + 16], 4);
            memcpy(&e.when, &d[i + 24], 4);
            file.push_back(e);
        }
        count();
        asked.clear();
    }
    // Ray tracing has its own type, 0x21; using one renews its time, so how many there were tells which are the game's.
    unsigned rays = 0, raysAsked = 0, raysBefore = cur->api == 11 ? 0 : (unsigned)atoi(readText(raysCountPath(*cur)).c_str());
    for (size_t i = 0; i + 48 <= d.size(); i += 48) {
        uint32_t type, when;
        memcpy(&type, &d[i + 16], 4);
        memcpy(&when, &d[i + 24], 4);
        if (type == 0x21 && memcmp(&d[i], "FILE", 4)) { rays++; raysAsked += when > done; }
    }
    // None compiled here (Unreal 5): those with a new time are the game's
    const unsigned raysAdded = raysBefore ? rays - std::min(rays, raysBefore) : cur->api == 11 ? 0 : raysAsked, raysUsed = std::min(raysAsked - std::min(raysAsked, raysAdded), raysBefore);
    // Final code keeps the time it was made, so what was there before this compile began can be told apart: it may be the
    // game's own, from having played before (Neverness to Everness: 22,449 of the 22,543 in use).
    const uint64_t began = done - std::min<uint64_t>(done, lasted / 1000 + 30);
    unsigned early = 0;  // the same key as ours or not: compiling something that is already there leaves nothing new
    if (lasted) for (const Key& k : asked) { auto c = code41.find(k); early += c != code41.end() && c->second < began; }
    early += before11;
    used += before11;
    for (const Key& k : asked) { auto c = code41.find(k); used += c != code41.end() && c->second <= done; }
    // Where Winds Meet renews the time of 0x11 in few of those it reads (743) and that of 0x81 in all (10,594; its recording has
    // 10,536 shaders). In Final Fantasy VII Rebirth both say the same (18,140 and 18,151).
    if (!code41.empty() && whole > added) used = std::max(used, std::min(ours, whole - added));
    // From driver 621.01 on, what DirectX 12 compiles is told by Windows' cache.
    std::string windowsSays;
    bool atLeast = false;  // `used` is only what shows: Windows does not say what was read
    const WindowsCache wc = windowsCache(*cur);
    if (cur->api != 11 && !wc.file.empty() && nvidiaNumber() >= 62101) {
        std::string error;
        const auto kinds = d3ds::count(wc.file, wc.last, wc.when + 1, error);
        windowsSays = "\nWindows' shader cache (D3DSCache), by kind: there before playing, used later, added\n";
        for (auto& k : kinds) windowsSays += "  " + k.first + "  " + std::to_string(k.second.ours) + "  " + std::to_string(k.second.used) + "  " + std::to_string(k.second.added) + "\n";
        if (!error.empty()) windowsSays += "  " + error + "\n";
        for (auto& x : d3ds::names(gameExe(*cur))) windowsSays += "  for " + utf8(x) + "\n";
        windowsSays += "NVIDIA's own: " + std::to_string(ours) + ", " + std::to_string(used) + ", " + std::to_string(added) + "\n";
        // What the game compiles leaves its final code in NVIDIA's files, as before. The rest of what it adds here are the versions
        // the driver improves in the background of the shaders the game is using (before, types 0x12, 0x82 and 0x102 there).
        auto code = kinds.find("10000000");
        if (code != kinds.end()) {
            improved = (unsigned)std::max(0ll, code->second.added - (long long)added);
            ours = (unsigned)code->second.ours;
            used = std::max({used, (unsigned)code->second.used, improved});
            atLeast = !code->second.used;
            const auto by = d3ds::levels(wc.file, wc.last);
            windowsSays += "Of what was added, by the driver's own mark: " + std::to_string(by.first) + " compiled when asked for, " + std::to_string(by.second) + " improved later\n";
            // Path of Exile 2: NVIDIA's file has only a few of what the game compiles (7 of thousands), so the mark says it.
            if (isPoe2(*cur) && by.first + by.second == code->second.added) {
                added = (unsigned)by.first;
                improved = (unsigned)by.second;
                used = improved > added ? improved - added : 0;  // what the game compiled may be improved too
                atLeast = true;
                d3ds::write(wc.file, wc.last, work + L"\\poe2_added.txt");
            }
        }
    }
    if (FILE* f = _wfopen((work + L"\\played.txt").c_str(), L"wb")) {
        fprintf(f, "DirectX %d\nCompiled before playing: %u\n  of those, seen in use by the game: %u\nCompiled by the game itself: %u\nImproved by the driver in the background: %u\n", cur->api == 11 || (!cur->paks && cur->api != 12) ? 11 : 12, ours, used, added, improved);
        fputs(windowsSays.c_str(), f);
        if (!code41.empty() && windowsSays.empty()) fprintf(f, "Of those compiled by the game:\n  with the same code as one of ours, asked for in another way: %u\n  not compiled by this app in any way: %u\n", same, added - same);
        if (early) fprintf(f, "Already in the cache before this compile began: %u of those in use\n", early);
        if (raysBefore || raysAdded) fprintf(f, "Ray tracing: %u compiled before playing, %u of them used by the game; %u compiled by the game\n", raysBefore, raysUsed, raysAdded);
        fclose(f);
    }
    loadResult(*cur);
    update([&] {
        cur->st.message = !ours ? wstring(L"Nothing compiled by this app is in the cache")
                        : !used && !added && elsewhere >= 20 && cur->api != 11 ? wstring(L"The game was played in DirectX 11: compile that mode, or start the game in 12")
                        : !used && !added ? wstring(L"The game has not added anything yet: play for a few minutes")
                        : early >= 100 && early > used / 10 ? L"The game used " + std::to_wstring(used - early) + L" of ours, " + std::to_wstring(early) + L" that were there before, and compiled " + std::to_wstring(added) + L" itself"
                        : (atLeast ? L"The game used at least " : L"The game used ") + std::to_wstring(used) + L" of ours and compiled " + std::to_wstring(added) + L" itself" + (raysBefore ? L". Ray tracing: " + std::to_wstring(raysUsed) + L" and " + std::to_wstring(raysAdded) : raysAdded ? L". Ray tracing: 0 and " + std::to_wstring(raysAdded) : wstring());
    });
    // Many with the same code: the game describes its pipelines in another way, which `learn` may find.
    offerLearn = cur->paks && !isPoe2(*cur) && !ownList(*cur) && cur->api != 11 && !exists(matchPath(*cur)) && ((same >= 100 && same > (used + added) / 10) || (added >= 1000 && used < added / 10)) ? std::max(same, added) : 0;
    if (cur->paks && !isPoe2(*cur) && cur->api != 11 && added >= 1000 && used < added / 10 && epicOverlay(*cur)) offerLearn = OVERLAY;
}

// When the last compile ended, as the driver's cache counts time.
static uint64_t compiledAt() {
    auto when = [](const wstring& file) {
        WIN32_FILE_ATTRIBUTE_DATA a = {};
        if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) return 0ull;
        return ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime) / 10000000 - 11644473600ull;
    };
    const uint64_t state = when(statePath(*cur));
    if (!state) return 0;  // never: everything there is the game's
    // The data folder of an older version may have been copied over it after compiling: result.txt tells when it really was. It is
    // only written in DirectX 12.
    return only12(*cur) || (isFrost(*cur) && cur->api != 11) ? std::max<uint64_t>(state, when(exeDir() + L"\\work\\" + cur->id + L"\\result.txt")) : state;
}
static wstring askedPath(const Game& m) { return dataDir() + L"\\asked_" + m.id + L".bin"; }
// What the game asked for after the last compile, as it was before the first `learn` touched the cache. Empty if none.
static std::vector<worker12::CacheKey> savedAsked() {
    std::vector<worker12::CacheKey> out;
    std::vector<uint8_t> d;
    uint64_t when = 0;
    if (!worker::readFile(askedPath(*cur).c_str(), d) || d.size() < 8 || (d.size() - 8) % 16) return out;
    memcpy(&when, d.data(), 8);
    if (when != compiledAt()) return out;
    for (size_t i = 8; i < d.size(); i += 16) { worker12::CacheKey k; memcpy(&k.first, &d[i], 8); memcpy(&k.second, &d[i + 8], 8); out.push_back(k); }
    return out;
}

// Some studios change the root signatures of their Unreal, so part of what is compiled here gets keys the game does not
// ask for. After playing, what the game asked for is in the driver's cache: this creates the same few pipelines with one
// variation after another, and keeps the one that renews the most of those entries. Leaves learn.txt and the match.
static void learn(const wstring& work) {
    const std::string program = [] { std::string s = utf8(cur->host); for (char& c : s) c = (char)tolower((unsigned char)c); return s; }();
    worker12::Spec before = savedMatch(*cur);
    before.first &= ~OVERLAYS;
    std::vector<worker12::CacheKey> list = savedAsked();
    std::map<worker12::CacheKey, uint32_t> times;
    std::vector<worker12::CacheEntry> all = worker12::cacheEntries(program);
    uint64_t done = compiledAt();
    bool fresh = list.empty();
    // With Epic's overlay on and off by turns, the game has used ours too: what is looked for is only what it compiled itself.
    std::set<worker12::CacheKey> itself;
    const bool overlay = epicOverlay(*cur);
    if (overlay) for (auto& e : all) if (e.type == 0x41 && e.when > done) itself.insert(e.key);
    const bool apart = itself.size() >= 1000;
    for (auto& e : all) if (e.type == 0x11) { times[e.key] = e.when; if (fresh && e.when > done && (!apart || itself.count(e.key))) list.push_back(e.key); }
    if (list.size() < 100) { fail(L"The game has not left enough in the cache: compile, play for a few minutes and try again"); return; }
    std::sort(list.begin(), list.end());
    list.erase(std::unique(list.begin(), list.end()), list.end());
    if (fresh) if (FILE* f = _wfopen(askedPath(*cur).c_str(), L"wb")) {
        fwrite(&done, 8, 1, f);
        for (auto& k : list) { fwrite(&k.first, 8, 1, f); fwrite(&k.second, 8, 1, f); }
        fclose(f);
    }
    // The code of what the game asked for: when a variation gives the same code but another key, what is left is not in
    // the root signature but in how the process works.
    std::set<uint64_t> codes;
    std::set<worker12::CacheKey> seen;
    for (auto& e : worker12::cacheEntries(program, [&](const worker12::CacheKey& k) { return std::binary_search(list.begin(), list.end(), k); }))
        if (e.type == 0x41) { seen.insert(e.key); if (e.sum) codes.insert(e.sum); }
    if (cancel) return;
    struct Log { FILE* f; ~Log() { if (f) fclose(f); } } log{_wfopen((work + L"\\learn.txt").c_str(), L"wb")};
    if (!log.f) { fail(L"Could not write to the work folder"); return; }
    if (unreal::manySamplers(rulesOf(*cur))) fprintf(log.f, "This version of Unreal has 32 samplers; below, \"samplers 32\" means 16 instead\n");
    fprintf(log.f, "The game asked for %u shaders\n\n  found  new   same   created\n", (unsigned)list.size());

    unsigned step = 0;
    std::map<std::string, unsigned> tried;
    unsigned alike = 0;  // the highest percentage of new code that is also the game's
    bool broken = false;
    unsigned most = 0;  // pipelines created in the best attempt
    unsigned others = 0;  // pipelines created in the last test of one class
    unsigned lastNew = 0, lastSame = 0;  // of the last test: new code, and how much of it is also the game's
    // Without a list of its own, what is tried is taken from the whole plan, and the game has asked for a small part of it:
    // even with everything right only that part can match (Beast of Reincarnation: 3.6%).
    const bool listless = rulesOf(*cur) != reengine::RULES && rulesOf(*cur) != redengine::RULES && readText(work + L"\\plan.txt").find("Game's own list: 0 usable") != std::string::npos;
    const double share = times.empty() ? 0 : (double)list.size() / times.size();
    if (listless) fprintf(log.f, "The game has no list of pipelines: of a sample of the plan, about %.1f%% can match\n\n", 100 * share);
    auto goal = [&] { return listless ? std::max(40u, (unsigned)(most * share / 2)) : most / 2; };
    auto test = [&](const worker12::Spec& s, const char* note, int only = -1) -> unsigned {
        unsigned xess = 0, before = 0, slots = 1, states = 1, made = 0, total = 0, found = 0, added = 0, dumps = 1, device = 1;
        long long code = runHelper(hostPath(work), L"--try12 \"" + work + L"\\plan.bin\" " + wide(s.text()) + (only != -1 ? L" " + std::to_wstring(only) : L""), work,
                                   [&](const std::string& w, unsigned a, unsigned b) { if (w == "TRIED") { made = a; total = b; } if (w == "AFTERMATH") { dumps = a; device = b; } if (w == "NVAPI") { slots = a; states = b; } if (w == "FIRST") before = a; if (w == "XESS") xess = a; });
        for (int i = 0; i < 30 && !cancel; i++) Sleep(100);  // the driver writes a little later
        if (cancel) return 0;
        if (!total && only == -1) { fail(helperError(code)); broken = true; return 0; }
        unsigned fresh41 = 0, same = 0;  // new code, and how much of it is also the game's
        for (auto& e : worker12::cacheEntries(program, [&](const worker12::CacheKey& k) { return !seen.count(k); })) {
            if (e.type == 0x41 && e.sum && seen.insert(e.key).second) { fresh41++; same += codes.count(e.sum); }
            if (e.type != 0x11) continue;
            auto t = times.find(e.key);
            if (t == times.end()) { added++; times[e.key] = e.when; continue; }
            if (t->second == e.when) continue;
            t->second = e.when;
            found += std::binary_search(list.begin(), list.end(), e.key);
        }
        lastNew = fresh41;
        lastSame = same;
        if (fresh41 >= 100) alike = std::max(alike, same * 100 / fresh41);
        fprintf(log.f, "%7u %5u %5s %6u of %u  %s%s", found, added, fresh41 ? (std::to_string(same * 100 / fresh41) + "%").c_str() : "-", made, total, s.words().c_str(), note);
        if (s.aftermath) fprintf(log.f, "  (Aftermath: %08X %08X)", dumps, device);  // 1 = working
        if (s.extra & 0xE0000) fprintf(log.f, "  (NVIDIA's library: %d %d)", (int)slots, (int)states);  // 0 = fine, 1 = not asked
        if (s.first) fprintf(log.f, "  (created first: %u)", before);
        if (xess) fprintf(log.f, "  (XeSS: error %u)", xess);
        fputc('\n', log.f);
        fflush(log.f);
        if (only != -1) { others = made; return found; }
        tried[s.text()] = found;
        most = std::max(most, made);
        update([&] { cur->st.step = std::min(++step, cur->st.total); });
        return found;
    };
    static const struct { int what; unsigned value; } changes[] = {  // numbers of Spec::at
        {10, 0x10000000}, {10, 0x10010000}, {10, 0x10000}, {10, 0x30000}, {10, 0x50000}, {10, 0x70000}, {10, 0xF0000}, {10, 0x20000}, {10, 0x40000}, {10, 0x60000}, {10, 0x100000}, {10, 0x110000}, {10, 0x200000}, {10, 0x210000}, {10, 0x400000},
        {5, 32}, {4, 128}, {6, 64}, {6, 32}, {4, 32}, {10, 0x300}, {10, 0x100}, {10, 0x200}, {9, 1}, {10, 0x1000}, {10, 0x2000}, {10, 0x4000},
        {8, 1}, {8, 2}, {7, 1}, {7, 2}, {4, 256}, {6, 8}, {10, 0x400}, {10, 0x800}, {10, 0xC00}, {10, 0x8000}};
    const unsigned count = sizeof changes / sizeof *changes;
    // NVIDIA's crash reports with shader data, left on by some games, change the code of every shader (Borderlands 4).
    static const unsigned reports[] = {84, 44, 85, 74, 64, 94, 104, 82, 42, 154, 144, 174, 164, 24, 34, 54, 4, 2};
    const bool aftermath = exists(worker12::Aftermath::file(cur->dir).wstring());
    update([&] { cur->st.phase = COMPARING; cur->st.step = 0; cur->st.total = count * 2 + 2 + (aftermath ? (unsigned)std::size(reports) : 0); });
    worker12::Spec best;
    best.runtime = before.runtime; best.level = before.level; best.atomics = before.atomics; best.code = before.code; best.aftermath = before.aftermath;
    unsigned top = test(best, ""), first = top;
    if (cancel || broken) return;
    const bool re = rulesOf(*cur) == reengine::RULES;
    auto enough = [&] { return re ? top >= 120 : top > goal(); };  // its plan has everything, and the game has asked for a part
    bool stop = false, known = re && enough();  // an earlier search already found something: go on from there
    if (before.text() != best.text()) {
        unsigned n = test(before, "  (found before)");
        if (cancel || broken) return;
        if (n > first + 100) { known = true; top = n; best = before; }
    }
    bool codeFound = false;
    auto tryReports = [&] {
        worker12::Spec base = best;
        for (unsigned a : reports) {
            worker12::Spec s = base;
            s.aftermath = a;
            if (tried.count(s.text())) continue;
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (enough()) break;  // most of them have two or more entries: this is the one
            // The code is the game's though its keys are not: go on from here, with everything else on top of it.
            if (listless && lastSame >= 30 && lastSame >= lastNew * share / 2) {
                best = s;
                codeFound = true;
                fprintf(log.f, "With this the code is the game's (%u of %u); what follows is tried together with it\n", lastSame, lastNew);
                break;
            }
        }
        update([&] { cur->st.step = (unsigned)std::size(reports) + 1; step = cur->st.step; });
    };
    if (re && !known) {  // its root signatures
        fprintf(log.f, "\nOther root signatures\n");
        std::vector<worker12::Spec> list;
        auto add = [&](unsigned data, unsigned extra, unsigned fixed = 0, unsigned samplers = 16, unsigned open = 0) { worker12::Spec s = best; s.data = data; s.extra |= extra; s.fixed = fixed; s.samplers = samplers; s.open = open; list.push_back(s); };
        for (unsigned data : {1, 2, 0}) for (unsigned extra : {0u, 0x8000000u, 0x800u, 0x8000800u}) if (data || extra) add(data, extra);
        for (unsigned data : {0, 1, 2}) { add(data, 0, 1); add(data, 0, 0, 32); add(data, 0, 0, 16, 1); }
        for (auto& s : list) {
            if (tried.count(s.text())) continue;
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (enough()) { known = true; break; }
        }
        fputc('\n', log.f);
    }
    // The overlay of Epic Online Services is on and the game brings Epic's SDK (The Outlast Trials): start that SDK first
    // (`first` 256), alone, with the DirectX 11 device kept, and with the crash reports that have helped there; always tried,
    // whatever was found before, so the answer about the overlay is in learn.txt.
    bool overlayOnly = false;
    if (overlay) {
        fprintf(log.f, "\nEpic's overlay: the pipeline it creates before the game's (2048 its root signature only, 512 with shaders of ours, 1024 with its own)\n");
        // The game has asked for a part of the plan, so only that part of the sample can match.
        const unsigned enoughHere = std::max(40u, (unsigned)(most * share / 3));
        fprintf(log.f, "Of the sample about %.0f can match; %u are enough\n", most * share, enoughHere);
        const unsigned tests[] = {2048, 512, 1024, 2048 | 64, 512 | 64, 512 | 32, 1024 | 256, 512 | 256};
        update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)std::size(tests); });
        for (unsigned ahead : tests) {
            worker12::Spec s = best;
            s.first = ahead;
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (top > enoughHere) break;
        }
        overlayOnly = true;  // the long searches never helped with the overlay on (The Outlast Trials, Ready or Not)
        known = stop = true;
        if (top <= enoughHere) { best = before; top = first; }
        fputc('\n', log.f);
    }
    // Not even the code is the game's, and the game brings NVIDIA's crash reports: that comes before anything else.
    if (aftermath && !before.aftermath && !known && alike < 5 && top < most / 4) {
        tryReports();
        if (cancel || broken) return;
        known = enough();
    }
    // Nothing yet: first what is quick and has been the cause in some game (Gears of War: E-Day, Borderlands 4), and
    // creating something else before anything (Stellar Blade with FSR; Lords of the Fallen has the same code, another key).
    if (rulesOf(*cur) != redengine::RULES && !known && top < most / 4) {
        std::vector<worker12::Spec> list;
        auto add = [&](unsigned more, unsigned ahead = 0, int what = -1, unsigned value = 1) {
            worker12::Spec s = best;
            s.extra |= more;
            s.first = ahead;
            if (what >= 0) *s.at(what) = value;
            if (what == 0 && value == 2) s.runtime = s.level = s.atomics = 1;
            list.push_back(s);
        };
        const unsigned C = 0x20000000, thread = 0x4000000, call = 0x2000000, nowhere = 0x80000000, table = 0x10000, parts = 0x40000000, noMesh = 0x10000000;
        for (unsigned ahead : {256, 256 | 64, 128, 160, 192, 16, 2, 18, 1, 8, 3, 4}) add(0, ahead);
        for (unsigned w : {thread, thread | C, call, call | C, nowhere, nowhere | C, parts, noMesh, 0x8000000u, table, table | thread, table | thread | C, table | noMesh, table | noMesh | thread | C, table | call, 0x20000u, 0x40000u, 0x80000u}) add(w);
        for (int what : {0, 1, 2, 8, 9}) add(0, 0, what);
        add(0, 0, 8, 2); add(0, 0, 0, 2);
        for (unsigned ahead : {16, 2, 18}) { add(thread, ahead); add(nowhere, ahead); add(0, ahead, 0, 2); }
        for (unsigned ahead : {1, 8}) { add(thread, ahead); add(0, ahead, 0, 2); }
        fprintf(log.f, "\nNVIDIA's extensions, and what is created first\n");
        update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)list.size(); });
        for (auto& s : list) {
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (top > first + goal()) { known = true; break; }
        }
        fputc('\n', log.f);
        // The code is already right: the long searches below are about what changes it.
        if (!known && alike >= 80 && top < most / 4) { stop = known = true; fprintf(log.f, "The code is the game's, so what is missing is none of this nor the root signature\n"); }
        update([&] { cur->st.step = step = 0; cur->st.total = count * 2 + 2 + (aftermath ? (unsigned)std::size(reports) : 0); });
    }
    // If they are already known to be on, first what else could be different.
    if (aftermath && !before.aftermath && !known && !codeFound) tryReports();
    if (cancel || broken) return;
    const unsigned reached = top;
    for (int round = 0; round < (re ? 1 : 3) && !known && !(aftermath && top > most); round++) {
        worker12::Spec base = best;
        unsigned from = top;
        for (auto& c : changes) {
            worker12::Spec s = base;
            unsigned& v = *s.at(c.what);
            v = c.what == 10 ? v | c.value : c.value;
            if (tried.count(s.text())) continue;
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (top > from + from / 2 + 50) break;  // clearly better: go on from there
        }
        if (top <= from + from / 20 + 5) { best = base; top = from; break; }
        update([&] { cur->st.step = count; step = count; });
    }
    if (aftermath && before.aftermath && !known && top < reached + 100 && !listless) tryReports();
    if (cancel || broken) return;
    // Other ways of starting the crash reports, each together with what is known to change the keys.
    if (listless && best.aftermath && !enough()) {
        std::vector<worker12::Spec> pairs;
        for (unsigned a : {44, 85, 74, 64, 144, 24, 54, 4}) for (int with = 0; with < 5; with++) {
            worker12::Spec s = best;
            s.aftermath = a;
            if (with < 3) s.first = with == 0 ? 16 : with == 1 ? 2 : 18;
            if (with == 3) s.extra |= 0x4000000;
            if (with == 4) s.runtime = s.level = s.atomics = 1;
            if (!tried.count(s.text())) pairs.push_back(s);
        }
        fprintf(log.f, "\nOther ways of starting the crash reports, with what may change the keys\n");
        update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)pairs.size(); });
        for (auto& s : pairs) {
            unsigned n = test(s, "");
            if (cancel || broken) return;
            if (n > top) { top = n; best = s; }
            if (enough()) break;
        }
    }
    if (cancel || broken) return;
    // What is found may hold for mesh shaders only, as in Gears of War: E-Day. With a few pipelines of every other class,
    // everything that could be different, several things at a time.
    if (!stop && rulesOf(*cur) && rulesOf(*cur) != redengine::RULES) {
        fprintf(log.f, "\nA few of every class without mesh shaders\n");
        unsigned n = test(best, "", -3);
        if (cancel || broken) return;
        if (others >= 20 && n < others / 2) {
            std::vector<worker12::Spec> list;
            auto add = [&](unsigned extra, unsigned reports, int what = -1, unsigned value = 0) {
                worker12::Spec s = best;
                s.extra = extra;
                s.aftermath = reports;
                if (what >= 0) *s.at(what) = value;
                list.push_back(s);
            };
            const unsigned ways[] = {0, 0x4000000, 0x2000000, 0x20000}, mine = best.aftermath;
            for (unsigned table : {0x10000u, 0u}) add(table | 0x10000000, mine);
            for (unsigned table : {0x10000u, 0u}) for (unsigned w : ways) add(table | w, mine);
            for (unsigned w : {0u, 0x4000000u}) for (unsigned table : {0x10000u, 0u}) for (unsigned deny : {0x8000000u, 0u})
                for (unsigned more : {0u, 0x400000u, 0x200000u, 0x100000u, 0x300000u, 0x600000u}) if (deny | more) add(w | table | deny | more, mine);
            for (unsigned w : {0u, 0x4000000u}) for (auto& x : {std::pair<int, unsigned>{9, 1}, {0, 1}, {1, 1}, {2, 1}, {3, 1}, {3, 2}, {8, 1}, {8, 2}}) add(w | 0x10000, mine, x.first, x.second);
            if (aftermath) for (unsigned w : {0u, 0x4000000u}) for (unsigned unit : {4u, 5u, 2u}) for (unsigned ten = 0; ten < 18; ten++) if (ten * 10 + unit != mine) add(w | 0x10000, ten * 10 + unit);
            update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)list.size(); });
            for (auto& s : list) {
                unsigned k = test(s, "", -3);
                if (cancel || broken) return;
                update([&] { cur->st.step = std::min(++step, cur->st.total); });
                if (k < n + 20) continue;
                unsigned all = test(s, "  (the usual sample)");
                if (cancel || broken) return;
                if (all > top) { top = all; best = s; }
                n = k;
                if (n > others / 2) break;
            }
        }
    }
    if (cancel || broken) return;
    // The same for compute shaders alone: in Gears of War: E-Day theirs is the same code with another key.
    if (rulesOf(*cur) && rulesOf(*cur) != redengine::RULES && top > first && !overlayOnly) {
        fprintf(log.f, "\nOnly compute shaders\n");
        unsigned n = test(best, "", -4);
        if (cancel || broken) return;
        if (others >= 20 && n < others / 2) {
            std::vector<worker12::Spec> list;
            auto add = [&](unsigned more, unsigned ahead = 0, int what = -1) {
                worker12::Spec s = best;
                s.extra |= more;
                s.first = ahead;
                if (what >= 0) *s.at(what) = 1;
                list.push_back(s);
            };
            const unsigned C = 0x20000000, thread = C | 0x4000000, call = C | 0x2000000, parts = 0x40000000, nowhere = C | 0x80000000;
            add(thread); add(call); add(parts); add(thread | parts); add(nowhere); add(nowhere | parts);
            for (unsigned ahead : {1, 2, 8, 4, 3, 5, 128, 192}) { add(0, ahead); add(thread, ahead); }
            for (unsigned states : {0x40000u, 0x80000u, 0xC0000u, 0x20000u}) { add(states); add(states | thread); }
            for (int what : {0, 1, 2, 3}) { add(0, 0, what); add(thread, 0, what); }
            update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)list.size(); });
            for (auto& s : list) {
                unsigned k = test(s, "", -4);
                if (cancel || broken) return;
                update([&] { cur->st.step = std::min(++step, cur->st.total); });
                if (k < n + 20) continue;
                unsigned all = test(s, "  (the usual sample)");
                if (cancel || broken) return;
                if (all > top) { top = all; best = s; }
                n = k;
                if (n > others / 2) break;
            }
        }
    }
    if (cancel || broken) return;
    if (rulesOf(*cur) && rulesOf(*cur) != redengine::RULES && top > first && !overlayOnly) {
        std::vector<std::pair<unsigned, unsigned>> classes;  // how many, which
        runHelper(hostPath(work), L"--try12 \"" + work + L"\\plan.bin\" " + wide(best.text()) + L" -2", work,
                  [&](const std::string& w, unsigned a, unsigned b) { if (w == "CLASS" && b >= 50) classes.push_back({b, a}); });
        // If the game has a list, only that: of the rest it asks for few, and it takes long.
        if (std::any_of(classes.begin(), classes.end(), [](const std::pair<unsigned, unsigned>& c) { return c.second & 1024; }))
            classes.erase(std::remove_if(classes.begin(), classes.end(), [](const std::pair<unsigned, unsigned>& c) { return !(c.second & 1024); }), classes.end());
        std::sort(classes.rbegin(), classes.rend());
        static const char* kinds[] = {"compute", "vertex+pixel", "vertex only", "geometry", "mesh", "tessellation"};
        auto name = [&](unsigned c) { return std::string(c & 1024 ? "in the game's list, " : "") + kinds[std::min(c / 64 % 16, 5u)] + ", flags " + std::to_string(c & 63); };
        if (classes.size() > 24) classes.resize(24);
        update([&] { cur->st.step = step = 0; cur->st.total = (unsigned)classes.size(); });
        fprintf(log.f, "\nEvery class of pipelines with the best so far\n");
        for (auto& c : classes) {
            test(best, ("  " + name(c.second) + ", " + std::to_string(c.first) + " in all").c_str(), (int)c.second);
            if (cancel || broken) return;
            update([&] { cur->st.step = std::min(++step, cur->st.total); });
        }
        fputc('\n', log.f);
    }
    if (cancel || broken) return;
    if (re) {  // which of the versions of the shaders
        fprintf(log.f, "\nWithout, and only, the shaders of the fifth table\n");
        for (int which : {-5, -6}) { test(best, which == -5 ? "  (without)" : "  (only)", which); if (cancel || broken) return; }
    }
    // Trying the first one again shows whether the count can be trusted.
    worker12::Spec plain;
    plain.runtime = before.runtime; plain.level = before.level; plain.atomics = before.atomics; plain.code = before.code; plain.aftermath = before.aftermath;
    unsigned again = test(plain, "  (again)");
    if (cancel || broken) return;
    bool better = top > first + (listless ? 20 : 5);  // a few more may be chance (The Outlast Trials: 9 to 10)
    fprintf(log.f, "\nBest: %s\n", best.words().c_str());
    bool saved = true;
    if (better) {
        FILE* f = _wfopen(matchPath(*cur).c_str(), L"wb");
        saved = f && fputs(best.text().c_str(), f) >= 0;
        if (f) saved = !fclose(f) && saved;
    }
    (void)again;
    loadResult(*cur);
    update([&] {
        cur->st.message = better ? L"Found (" + std::to_wstring(first) + L" to " + std::to_wstring(top) + (saved ? L"): clean the cache and recompile" : L"), but it could not be saved")
                                 : wstring(L"No variation was better. See learn.txt");
    });
}

// ---------------------------------------------------------------- Enshrouded (Vulkan)
// Entries in NVIDIA's cache for Vulkan: every .toc file has a 32-byte header and 24 or 32 bytes for each one.
static unsigned vulkanEntries(std::string* list = nullptr) {
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    uint64_t n = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator i(wstring(local) + L"\\NVIDIA\\GLCache", ec), end; !ec && i != end; i.increment(ec)) {
        if (i->path().extension() != L".toc") continue;
        std::error_code e;
        uint64_t size = std::filesystem::file_size(i->path(), e);
        if (e || size < 32) continue;
        unsigned char head[8] = {};  // version 4 of the file has 64-bit positions: 32 bytes for each entry
        if (FILE* f = _wfopen(i->path().c_str(), L"rb")) { if (fread(head, 1, 8, f) != 8) head[6] = 0; fclose(f); }
        size = (size - 32) / ((head[6] | head[7] << 8) >= 4 ? 32 : 24);
        n += size;
        if (list) *list += std::to_string(size) + " " + utf8(i->path().wstring()) + "\n";
    }
    return (unsigned)n;
}

static void keenJob(const wstring& work) {
    const wstring counts = work + L"\\vulkan_cache.txt";
    if (task == PLAYED) {
        loadResult(*cur);
        unsigned before = (unsigned)atoi(readText(counts).c_str()), now = vulkanEntries();
        update([&] {
            cur->st.message = !before || now < before ? wstring(L"Nothing to compare with: compile first, then play")
                            : now == before ? wstring(L"The game added nothing to NVIDIA's cache: it used what was compiled")
                            : L"The game added " + std::to_wstring(now - before) + L" entries to the " + std::to_wstring(before) + L" in NVIDIA's cache";
        });
        return;
    }
    if (task != ANALYZE && task != COMPILE) return;
    update([&] { cur->st.phase = ANALYZING; });
    if (!makeHost(work)) return;
    const wstring host = hostPath(work), args = L"--keen \"" + cur->dir + L"\" \"" + work + L"\" ";
    for (const wchar_t* old : {L"skipped.txt", L"crashed.txt", L"result.txt"}) DeleteFileW((work + L"\\" + old).c_str());
    std::string lists = "Before\n";
    const unsigned entries = vulkanEntries(&lists);
    unsigned first = 0, errors = 0, crashes = 0, total = 0;
    const unsigned long long size = cacheSize();
    for (;;) {
        bool finished = false;
        unsigned childErrors = 0;
        long long code = runHelper(host, args + std::to_wstring(first) + (task == ANALYZE ? L" plan" : L""), work, [&](const std::string& w, unsigned a, unsigned b) {
            if (w == "SHADERS") { total = b; update([&] { cur->st.shaders = a; cur->st.total = b; if (task == COMPILE) cur->st.phase = COMPILING; }); return; }
            finished |= w == "DONE";
            childErrors = b;
            update([&] { cur->st.step = a; cur->st.skipped = errors + b; });
        });
        if (cancel) return;
        errors += childErrors;
        if (task == ANALYZE && !code) {
            update([&] { cur->st.phase = PLANNED; cur->st.message = L"Plan ready: " + std::to_wstring(total) + L" Vulkan pipelines"; cur->st.elapsed = GetTickCount() - cur->st.started; });
            return;
        }
        if (finished) break;
        if (code == 9) { fail(L"Could not read the game. See plan.txt"); return; }
        if (code == 4) { fail(L"An NVIDIA graphics card is needed"); return; }
        if (code >= 2 && code <= 7) { fail(L"Vulkan could not start (code " + std::to_wstring(code) + L")"); return; }
        if (code < 0) { fail(L"Could not start the compile process"); return; }
        std::vector<uint8_t> raw;  // it stopped: go on without what it was compiling
        workervk::Flight flight = {};
        unsigned oldest = ~0u;
        if (++crashes <= 30 && worker::readFile((work + L"\\flight.bin").c_str(), raw) && raw.size() >= sizeof flight) {
            memcpy((void*)&flight, raw.data(), sizeof flight);
            FILE* f = _wfopen((work + L"\\crashed.txt").c_str(), L"ab");
            for (LONG i : flight.item) if (i > 0) { oldest = std::min(oldest, (unsigned)i - 1); if (f) fprintf(f, "%u\n", (unsigned)i - 1); }
            if (f) fclose(f);
        }
        if (oldest == ~0u) { fail(L"The compile process stopped (code " + std::to_wstring(code) + L")"); return; }
        first = oldest;
    }
    Sleep(1500);
    lists += "After\n";
    const unsigned now = vulkanEntries(&lists), added = now - std::min(now, entries);
    if (FILE* f = _wfopen(counts.c_str(), L"wb")) { fprintf(f, "%u entries now, %u of them new\n\n%s", now, added, lists.c_str()); fclose(f); }
    const unsigned long long after = cacheSize();
    update([&] {
        if (errors > total / 50 + 1) { cur->st.errors = errors; cur->st.skipped = 0; }
        cur->st.message = L"Compiled: " + std::to_wstring(added) + L" new entries in NVIDIA's cache, " + std::to_wstring(entries) + L" there before";
        cur->st.phase = DONE;
        cur->st.cacheMB = after > size ? (after - size) / 1048576.0 : 0;
        cur->st.elapsed = GetTickCount() - cur->st.started;
    });
    saveResult();
}

// ---------------------------------------------------------------- DirectX 9, through DXVK
// What is in the game's folder as d3d9.dll. Only DXVK's, byte for byte one of those in tools\\dx9, is ever put or taken out.
// Black Mesa brings its own DXVK, for its "Play DXVK" mode: there the game's file is kept next to it with another name.
enum Dxvk { NONE, OURS, THEIRS, ANOTHER };  // THEIRS: a DXVK that the person or the game put there, used as it is and never taken away
static const wchar_t* KEPT = L".original";
static wstring dxvkFile(int bits) { return exeDir() + L"\\tools\\dx9\\x" + (bits == 64 ? L"64" : L"32") + L"\\d3d9.dll"; }
static wstring dxvkFolder(const Game& m) { return hostFolder(m) + (m.bin ? L"\\" + wstring(m.bin) : wstring()); }
static wstring dxvkTarget(const Game& m) { return dxvkFolder(m) + L"\\d3d9.dll"; }
static Dxvk dxvkAt(const wstring& file) {
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) return NONE;
    struct Known { FILETIME time; DWORD size; Dxvk kind; };
    static std::map<wstring, Known> known;  // the window asks for it all the time
    static std::mutex m;
    std::lock_guard<std::mutex> own(m);
    auto i = known.find(file);
    if (i != known.end() && i->second.size == a.nFileSizeLow && !CompareFileTime(&i->second.time, &a.ftLastWriteTime)) return i->second.kind;
    dx9::Bytes there = dx9::read(file);
    if (there.empty()) return ANOTHER;  // it cannot be read now
    Dxvk kind = ANOTHER;
    for (int bits : {32, 64}) if (there == dx9::read(dxvkFile(bits))) kind = OURS;
    auto has = [&](const char* s) { return std::search(there.begin(), there.end(), s, s + strlen(s)) != there.end(); };
    if (kind == ANOTHER && has("DXVK_LOG_LEVEL") && has("DXVK_HUD") && !has("ReShade")) kind = THEIRS;
    known[file] = {a.ftLastWriteTime, a.nFileSizeLow, kind};
    return kind;
}
// XNA is in a folder of Windows, so it would never see the d3d9.dll of the game's. Two more files fix that: the game's .exe.config,
// which names a small .NET class of ours (xna\loader.cs), and that class, which loads DXVK before XNA asks for "d3d9.dll".
static wstring xnaDll(const Game& m) { return hostFolder(m) + L"\\ShaderWarmXna.dll"; }
static wstring xnaConfig(const Game& m) { return m.dir + L"\\" + m.exe + L".config"; }
static const char XNA_CONFIG[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<!-- Put here to load DXVK before XNA -->\r\n<configuration>\r\n  <runtime>\r\n"
    "    <appDomainManagerAssembly value=\"ShaderWarmXna, Version=1.0.0.0, Culture=neutral, PublicKeyToken=null\" />\r\n"
    "    <appDomainManagerType value=\"ShaderWarmXna\" />\r\n  </runtime>\r\n</configuration>\r\n";
static bool isXnaConfig(const wstring& file) { return readText(file).find("<appDomainManagerType value=\"ShaderWarmXna\" />") != std::string::npos; }  // of any version of ours
static bool xnaReady(const Game& m) { return !isXna(m) || (exists(xnaDll(m)) && isXnaConfig(xnaConfig(m))); }
static bool xnaTaken(const Game& m) { return isXna(m) && exists(xnaConfig(m)) && !isXnaConfig(xnaConfig(m)); }  // the game's own, or a mod's
static void removeXna(const Game& m) {
    if (!isXna(m)) return;
    if (!xnaTaken(m)) DeleteFileW(xnaConfig(m).c_str());  // first, as with it and without the class the game would not start
    if (!xnaTaken(m)) DeleteFileW(xnaDll(m).c_str());
}
static bool installXna(const Game& m) {
    if (!isXna(m)) return true;
    if (xnaTaken(m) || !CopyFileW((exeDir() + L"\\tools\\dx9\\xna\\ShaderWarmXna.dll").c_str(), xnaDll(m).c_str(), FALSE)) return false;
    FILE* f = _wfopen(xnaConfig(m).c_str(), L"wb");
    bool good = f && fputs(XNA_CONFIG, f) >= 0;
    if (f) good &= !fclose(f);
    if (!good) removeXna(m);
    return good;
}
static Dxvk dxvkIn(const Game& m) { const Dxvk d = dxvkAt(dxvkTarget(m)); return d == THEIRS && ownDxvk(m) ? ANOTHER : d; }  // Black Mesa's own is an old one, to replace
static bool dxvkThere(const Game& m) { const Dxvk d = dxvkIn(m); return xnaReady(m) && (d == OURS || d == THEIRS); }
static wstring dxvkConf(const Game& m) { return (ownDxvk(m) ? dxvkFolder(m) : hostFolder(m)) + L"\\dxvk.conf"; }  // DXVK looks for it next to the exe
static bool isOurConf(const wstring& file) { return readText(file).compare(0, 13, "# Put here by") == 0; }
static bool ourConf(const Game& m) { return isOurConf(dxvkConf(m)); }
// The file of the game, out of the way. An older one kept from before gives its place: Steam may have updated it.
static bool keep(const wstring& file) { return MoveFileExW(file.c_str(), (file + KEPT).c_str(), MOVEFILE_REPLACE_EXISTING); }
static bool putBack(const wstring& file) { return !exists(file + KEPT) || MoveFileExW((file + KEPT).c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING); }
// v80 used the folder bin, where the menu of the game has no letters
static void oldPlace(const Game& m) {
    if (!ownDxvk(m)) return;
    const wstring dll = hostFolder(m) + L"\\bin\\d3d9.dll", conf = hostFolder(m) + L"\\dxvk.conf";
    if (dxvkAt(dll) == OURS) DeleteFileW(dll.c_str());
    if (isOurConf(conf)) DeleteFileW(conf.c_str());
}
static bool installDxvk(const Game& m, int bits) {
    const wstring to = dxvkTarget(m);
    const Dxvk there = dxvkIn(m);
    if (there == ANOTHER && !ownDxvk(m)) return false;
    if (!installXna(m)) return false;
    if (there == OURS || there == THEIRS) return true;
    if (there == ANOTHER && !keep(to)) return false;
    if (CopyFileW(dxvkFile(bits).c_str(), to.c_str(), TRUE)) return true;
    putBack(to);
    removeXna(m);
    return false;
}
// What DXVK shows on the screen, and what Black Mesa's own copy of DXVK is set to.
static void writeConf(const Game& m) {
    if (exists(dxvkConf(m)) && !ourConf(m)) {
        if (!ownDxvk(m)) return;  // the person's own
        if (!keep(dxvkConf(m))) return;
    }
    std::string t = ownDxvk(m) ? "d3d9.deferSurfaceCreation = True\r\nd3d9.deviceLossOnFocusLoss = True\r\n" : "";
    t += "dxvk.hud = devinfo,fps,compiler\r\n";  // always: it is how the person knows that the game runs on DXVK
    if (FILE* f = _wfopen(dxvkConf(m).c_str(), L"wb")) { fputs(("# Put here by CacheSmith: settings of DXVK\r\n" + t).c_str(), f); fclose(f); }
}
static bool removeDxvk(const Game& m) {
    oldPlace(m);
    removeXna(m);
    if (ourConf(m)) { DeleteFileW(dxvkConf(m).c_str()); if (ownDxvk(m)) putBack(dxvkConf(m)); }
    if (dxvkIn(m) != OURS) return true;
    return DeleteFileW(dxvkTarget(m).c_str()) && (!ownDxvk(m) || putBack(dxvkTarget(m)));
}
// Steam gives each of its games a folder of its own for Vulkan's cache: <library>\steamapps\shadercache\<number>\nvidiav1
static wstring steamVulkan(const Game& m) {
    wstring apps;
    const wstring app = steamApp(m, &apps);
    return app.empty() ? app : apps + L"\\shadercache\\" + app + L"\\nvidiav1";
}

// The compiled shaders of one game on DXVK: NVIDIA's files and DXVK's own, which holds them turned into Vulkan's language.
static wstring driverList(const Game& m) { return dataDir() + L"\\vulkan" + suffix(m) + L".txt"; }  // not from Steam: NVIDIA's files that a compile wrote
typedef std::map<wstring, std::pair<uint64_t, long long>> CacheFiles;
static CacheFiles cacheFiles(const wstring& folder) {
    CacheFiles r;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator i(folder, ec), end; !ec && i != end; i.increment(ec)) {
        std::error_code e;
        wstring k = i->path().extension().wstring();
        if (i->is_regular_file(e) && (k == L".toc" || k == L".bin")) r[i->path().wstring()] = {i->file_size(e), (long long)i->last_write_time(e).time_since_epoch().count()};
    }
    return r;
}
// DXVK names its files after the exe: FNV-1a, 64 bits, of "\\<name>.exe"
static wstring dxvkCache(const Game& m) {
    wchar_t other[MAX_PATH] = L"", name[40];
    GetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", other, MAX_PATH);
    uint64_t h = 14695981039346656037ull;
    for (char c : "\\" + utf8(m.host)) h = (h ^ (uint8_t)c) * 1099511628211ull;
    swprintf(name, 40, L"\\%08x%08x.dxvk", (unsigned)(h >> 32), (unsigned)h);
    return (*other ? wstring(other) : localData() + L"\\dxvk") + name;
}
static wstring combosPath(const Game& m) { return dataDir() + L"\\combos" + suffix(m) + L".txt"; }
static wstring markPath(const Game& m) { return dataDir() + L"\\mark" + suffix(m) + L".txt"; }
static bool readsDxCache(const Game& m) { return !isDx9(m) && !isKeen(m); }
// DirectX 11 and 12: the driver's .nvph files of this program. Each one has the name of the exe that made it at byte 17.
static std::vector<wstring> dxCacheFiles(const Game& m, bool deep) {
    dxUnsure = false;
    std::string name = utf8(plainUnity(m) || !m.host ? m.exe : m.host);
    for (char& c : name) c = (char)tolower((unsigned char)c);
    std::vector<wstring> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator i(localData() + L"\\NVIDIA\\DXCache", ec), end; !ec && i != end; i.increment(ec)) {
        if (_wcsicmp(i->path().extension().c_str(), L".nvph")) continue;
        char head[320] = {};
        FILE* f = _wfopen(i->path().c_str(), L"rb");
        if (!f) { dxUnsure = true; continue; }
        const bool read = fread(head, 1, sizeof head, f) == sizeof head;
        fclose(f);
        if (read && !memcmp(head, "nvph", 4) && name.size() < 290 && !memcmp(head + 17, name.c_str(), name.size() + 1)) out.push_back(i->path().wstring());
    }
    std::set<wstring> dirs = {d3ds::folder(gameExe(m))};
    const wstring known = windowsCache(m).exe;
    if (!known.empty()) dirs.insert(d3ds::folder(known));
    if (deep) { for (auto& x : d3ds::names(gameExe(m))) dirs.insert(d3ds::folder(x)); dirs.insert(d3ds::folder(d3ds::onDisk(gameExe(m)))); }
    for (auto& d : dirs) for (std::filesystem::directory_iterator i(d, ec), end; !ec && i != end; i.increment(ec)) if (i->is_regular_file(ec)) out.push_back(i->path().wstring());
    return out;
}
static void clearCache(HWND owner, Game& m) {
    auto say = [&](const wstring& t, UINT icon) { MessageBoxW(owner, t.c_str(), L"CacheSmith", icon); };
    if (gameRunning(m)) { say(L"Close " + wstring(m.name) + L" first.", MB_ICONWARNING); return; }
    if (!isDx9(m)) {
        const std::vector<wstring> files = dxCacheFiles(m, true);
        unsigned long long bytes = 0;
        for (auto& x : files) { std::error_code e; auto n = std::filesystem::file_size(x, e); if (!e) bytes += n; }
        if (files.empty()) { say(L"There is no shader cache of this game to delete.", MB_ICONINFORMATION); return; }
        wchar_t size[40];
        swprintf(size, 40, L"%.1f MB", bytes / 1048576.0);
        if (MessageBoxW(owner, (L"Delete the compiled shaders of " + wstring(m.name) + L"? " + std::to_wstring(files.size()) + L" files, " + size + L", in\n" +
                                localData() + L"\\NVIDIA\\DXCache" + (std::any_of(files.begin(), files.end(), [](auto& x) { return x.find(L"\\D3DSCache\\") != wstring::npos; }) ? L" and D3DSCache" : L"") + L" (only this game's)\n\nThe game and its saves stay as they are. Compile again before playing, or the game will have to "
                                L"do it while you play.").c_str(), L"CacheSmith", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
        size_t left = 0;
        for (auto& x : files) left += !DeleteFileW(x.c_str());
        DeleteFileW(statePath(m).c_str());
        DeleteFileW(windowsPath(m).c_str());
        loadResult(m);
        refreshCaches();
        if (left) say(std::to_wstring(left) + L" of " + std::to_wstring(files.size()) + L" files could not be deleted: something is using them. Close the game and try again.", MB_ICONWARNING);
        else say(L"Deleted: " + wstring(size) + L".", MB_ICONINFORMATION);
        return;
    }
    const wstring steam = steamVulkan(m), base = dxvkCache(m);
    std::vector<wstring> files;
    if (!steam.empty()) for (auto& x : cacheFiles(steam + L"\\GLCache")) files.push_back(x.first);
    else {
        const wstring inside = localData() + L"\\NVIDIA\\GLCache\\";
        std::string all = readText(driverList(m)) + "\n", line;
        for (char c : all) {
            if (c != '\n') { line += c; continue; }
            wstring w = wide(line);
            if (w.size() > inside.size() && !_wcsnicmp(w.c_str(), inside.c_str(), inside.size()) && w.find(L"..") == wstring::npos && exists(w)) files.push_back(w);
            line.clear();
        }
    }
    for (const wchar_t* k : {L".bin", L".lut"}) if (exists(base + k)) files.push_back(base + k);
    unsigned long long bytes = 0;
    for (auto& x : files) { std::error_code e; auto n = std::filesystem::file_size(x, e); if (!e) bytes += n; }
    if (files.empty()) { say(L"There is no shader cache of this game to delete.", MB_ICONINFORMATION); return; }
    wchar_t size[40];
    swprintf(size, 40, L"%.1f MB", bytes / 1048576.0);
    wstring ask = L"Delete the compiled shaders of " + wstring(m.name) + L"? " + std::to_wstring(files.size()) + L" files, " + size + L":\n\n" +
                  (steam.empty() ? localData() + L"\\NVIDIA\\GLCache (only this game's)" : steam + L"\\GLCache") + L"\n" + base + L".*\n\n"
                  L"The game, its saves and DXVK stay as they are. Compile again before playing, or the game will have to do it while you play.";
    if (MessageBoxW(owner, ask.c_str(), L"CacheSmith", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
    size_t left = 0;
    for (auto& x : files) left += !DeleteFileW(x.c_str());
    DeleteFileW(driverList(m).c_str());
    DeleteFileW(statePath(m).c_str());
    DeleteFileW(markPath(m).c_str());
    DeleteFileW((exeDir() + L"\\work\\" + m.id + L"\\vulkan_keys24.bin").c_str());
    loadResult(m);
    if (left) say(std::to_wstring(left) + L" of " + std::to_wstring(files.size()) + L" files could not be deleted: something is using them. Close Steam and try again.", MB_ICONWARNING);
    else say(L"Deleted: " + wstring(size) + L".", MB_ICONINFORMATION);
}

// Which combinations the game uses: the ones that come with CacheSmith and the ones it learned here. `mark` is how long DXVK's
// list was after the last compile: what comes after it was asked for by the game.
static void writeMark(const Game& m) {
    std::error_code ec;
    auto n = std::filesystem::file_size(dxvkCache(m) + L".lut", ec);
    if (ec) { DeleteFileW(markPath(m).c_str()); return; }
    if (FILE* f = _wfopen(markPath(m).c_str(), L"wb")) { fprintf(f, "%llu", (unsigned long long)n); fclose(f); }
}

// A small window with up to three buttons. From 0; the last one if it is closed. `seconds`: without an answer in that time, the first one.
struct Choice { const wchar_t* title; wstring text; std::vector<const wchar_t*> buttons; int seconds; int picked; bool done; };
static void dx9Job(const wstring& work, const wstring& pack) {
    const wstring keys = work + L"\\vulkan_keys24.bin", steam = steamVulkan(*cur);
    wchar_t local[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::vector<std::filesystem::path> folders = {wstring(local) + L"\\NVIDIA\\GLCache"};
    if (!steam.empty()) folders.push_back(steam);
    if (task == PLAYED) {
        loadResult(*cur);
        dx9::Bytes b = dx9::read(keys);
        std::set<std::pair<uint64_t, uint64_t>> had;
        for (size_t k = 0; k + 16 <= b.size(); k += 16) { std::pair<uint64_t, uint64_t> y; memcpy(&y.first, &b[k], 8); memcpy(&y.second, &b[k + 8], 8); had.insert(y); }
        size_t fresh = 0;
        for (auto& k : dx9::cache(folders).keys) fresh += !had.count(k);
        if (FILE* f = _wfopen((work + L"\\played.txt").c_str(), L"wb")) { fprintf(f, "DirectX 9, through DXVK\nCompiled before playing: %zu\nAdded by the game: %zu\n", had.size(), fresh); fclose(f); }
        update([&] {
            cur->st.message = had.empty() ? wstring(L"Nothing to compare with: compile first, then play")
                            : !dxvkThere(*cur) ? wstring(L"DXVK is not in the game's folder: recompile to put it back")
                            : L"The game added " + std::to_wstring(fresh) + L" to the " + std::to_wstring(had.size()) + L" compiled before";
        });
        return;
    }
    if (task != ANALYZE && task != COMPILE) return;
    const dx9::Program exe = dx9::look(cur->dir + L"\\" + cur->exe);
    const Dxvk before = dxvkIn(*cur);
    const wstring dll = before == THEIRS ? dxvkTarget(*cur) : dxvkFile(exe.bits), helper = exeDir() + L"\\tools\\dx9\\x" + (exe.bits == 64 ? L"64" : L"32") + L"\\helper.exe";
    if (!exe.bits) { fail(L"The game's exe could not be read"); return; }
    if (!exists(dll) || !exists(helper)) { fail(L"tools\\dx9 is missing: extract the whole zip"); return; }
    if (task == COMPILE && before == ANOTHER && !ownDxvk(*cur)) { fail(L"The game's folder has another d3d9.dll (a mod?)"); return; }

    update([&] { cur->st.phase = ANALYZING; });
    ULARGE_INTEGER room = {};
    if (GetDiskFreeSpaceExW(work.c_str(), &room, nullptr, nullptr) && room.QuadPart < 2ull << 30) { fail(L"2 GB free are needed on CacheSmith's disk while it compiles"); return; }
    source::Result src;
    unsigned total = 0;
    FILE* plan = _wfopen((work + L"\\plan.txt").c_str(), L"wb");
    if (!plan) { fail(L"Could not write to the work folder"); return; }
    struct Closer { FILE*& f; ~Closer() { if (f) fclose(f); } } closer{plan};
    fprintf(plan, "Engine: %s. DirectX 9, %d bits\n", wcscmp(cur->engine, L"DirectX 9") ? utf8(cur->engine).c_str() : "not known", exe.bits);
    if (cur->newer) fprintf(plan, "It can also use %s: this is only for its DirectX 9 mode\n", utf8(cur->newer).c_str());
    fprintf(plan, "DXVK: %s\nSteam's folder for its Vulkan cache: %s\n\n", before == THEIRS ? "the one that was already in the game's folder" : "3.2.1", steam.empty() ? "none" : utf8(steam).c_str());
    if (isSource(*cur)) {
        std::vector<source::Entry> list = source::all(cur->dir);
        source::useful(list);
        update([&] { cur->st.step = 0; cur->st.total = (unsigned)list.size(); });
        source::Combos known;
        if (isGmod(*cur) || ownDxvk(*cur)) source::readCombos(readText(exeDir() + (isGmod(*cur) ? L"\\tools\\dx9\\garrysmod.txt" : L"\\tools\\dx9\\blackmesa.txt")), known);
        source::readCombos(readText(combosPath(*cur)), known);
        const dx9::Bytes lut = dx9::read(dxvkCache(*cur) + L".lut");
        const std::string mark = readText(markPath(*cur));
        const size_t from = mark.empty() ? 0 : (size_t)strtoull(mark.c_str(), nullptr, 10);
        const std::set<source::Name> game = from < lut.size() ? source::asked(lut, from) : std::set<source::Name>();
        if (!list.empty()) src = source::extract(list, pack, pack + L".idx", known, game, cancel, [](size_t done, size_t shaders) { update([&] { cur->st.step = (unsigned)done; cur->st.shaders = (unsigned)shaders; }); }, dx9any::MOST);
        total = (unsigned)(src.pixel + src.vertex);
        if (total) {
            fprintf(plan, "%zu pixel and %zu vertex shaders, %.1f MB, from %zu .vcs files (%zu not read whole)\n\n", src.pixel, src.vertex, src.bytes / 1048576.0, list.size(), src.bad);
            size_t learned = 0;
            for (auto& x : src.found) { learned += x.second.size(); known[x.first].insert(x.second.begin(), x.second.end()); }
            if (src.all) fprintf(plan, "Of the shaders with more than %zu combinations, %zu of %zu first: the ones known to be used, %zu of them learned now from what the game asked for (%zu shaders). Then the others, one of each at a time%s\n",
                                 source::MANY, src.combos, src.all, learned, game.size(), src.over ? ", up to the limit" : ": all of them");
            fprintf(plan, "%zu shaders without those others, %u with them (the limit is %zu, about 3 GB: NVIDIA's cache loses what is past 4 GB)\n\n", src.sure, total, dx9any::MOST);
            if (learned && !cancel) if (FILE* k = _wfopen(combosPath(*cur).c_str(), L"wb")) { const std::string t = source::writeCombos(known); fwrite(t.data(), 1, t.size(), k); fclose(k); }
            for (auto& x : src.log) fprintf(plan, "%s\n", x.c_str());
        } else fprintf(plan, "No .vcs file of version 6: read as the games of any other engine\n\n");
    }
    if (!total && !cancel) {
        dx9any::Pack out;
        if (!out.open(pack)) { fail(L"Could not write to the work folder"); return; }
        size_t bad = 0;
        if (isUnity9(*cur)) {
            std::error_code ec;
            for (std::filesystem::recursive_directory_iterator i(cur->dir + L"\\" + cur->paks, ec), end; !ec && i != end && !cancel; i.increment(ec)) {
                std::error_code e;
                const std::wstring x = i->path().extension().wstring(), n = i->path().filename().wstring();
                if (!i->is_regular_file(e) || (_wcsicmp(x.c_str(), L".assets") && !x.empty() && n.compare(0, 5, L"unity"))) continue;
                const size_t was = out.count();
                try { unity::blocks(i->path(), [&](const uint8_t* p, size_t n) { dx9any::carve(p, n, n, [&](const uint8_t* q, size_t l) { out.add(q, l); }); }); }
                catch (std::exception& e) { bad++; fprintf(plan, "Not read whole: %s (%s)\n", utf8(i->path().wstring()).c_str(), e.what()); }
                if (out.count() != was) fprintf(plan, "%zu from the shaders of %s\n", out.count() - was, utf8(i->path().wstring()).c_str());
                update([&] { cur->st.shaders = (unsigned)out.count(); });
            }
        }
        std::vector<dx9any::File> files = dx9any::files(cur->dir);
        if (isXna(*cur)) {  // the shaders of XNA itself, with which it draws what has none of its own
            wchar_t windows[MAX_PATH] = L"";
            GetWindowsDirectoryW(windows, MAX_PATH);
            const wstring xna = wstring(windows) + L"\\Microsoft.NET\\assembly\\GAC_32\\Microsoft.Xna.Framework.Graphics\\v4.0_4.0.0.0__842cf8be1de50553\\Microsoft.Xna.Framework.Graphics.dll";
            std::error_code e;
            if (exists(xna)) files.push_back({xna, std::filesystem::file_size(xna, e), "XNA itself (Windows)", 1});
        }
        update([&] { cur->st.step = 0; cur->st.total = (unsigned)files.size(); });
        const dx9any::Report report = dx9any::read(files, out, cancel, [&](size_t done) { const unsigned n = (unsigned)out.count(); update([&] { cur->st.step = (unsigned)done; cur->st.shaders = n; }); });
        const bool full = out.full();
        out.close();
        src.wrote = out.good;
        total = (unsigned)(out.pixel + out.vertex);
        fprintf(plan, "%zu pixel and %zu vertex shaders, %.1f MB, from %zu files (%.1f GB read); %zu of them not read whole\n", out.pixel, out.vertex, out.bytes / 1048576.0, report.files, report.bytes / 1073741824.0, report.unread + bad);
        if (full) fprintf(plan, "It has more: these are as many as NVIDIA's cache holds with some room left for the game\n");
        for (auto& x : out.models) fprintf(plan, "  %-8s %zu\n", x.first.c_str(), x.second);
        fprintf(plan, "\n");
        for (auto& x : report.log) fprintf(plan, "%s\n", x.c_str());
    }
    fclose(plan);
    plan = nullptr;
    if (cancel) return;
    if (!src.wrote) { fail(L"Could not write to the work folder (disk full?)"); return; }
    if (!total) { fail(L"No DirectX 9 shaders were found in its files: the game makes them while it runs"); return; }
    if (task == ANALYZE) {
        update([&] { cur->st.phase = PLANNED; cur->st.message = L"Plan ready: " + std::to_wstring(total) + L" shaders"; cur->st.elapsed = GetTickCount() - cur->st.started; });
        return;
    }
    if (src.over && src.sure < total) {
        auto number = [](size_t n) { wstring s = std::to_wstring(n); for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, L","); return s; };
        const wstring yes = L"Compile up to about 3 GB: " + number(total) + L" shaders", no = L"Skip the files with more than 1,000 combinations: " + number(src.sure) + L" shaders";
        Choice c = {L"CacheSmith", wstring(cur->name) + L" has more shaders than NVIDIA's cache can hold.\n\nThe cache of a game loses what is past 4 GB. A few of its files have more than 1,000 combinations of the same shader, and the game "
                                   L"uses only some of them.\n\nWith the first option 1 GB is left for what the game compiles by itself. What is not compiled now, the game compiles while you play."
                                   L"\n\nWithout an answer in two minutes, the first one is taken.", {yes.c_str(), no.c_str(), L"Cancel"}, 120, 0, false};
        SendMessageW(window, WM_CHOOSE, 0, (LPARAM)&c);
        if (c.picked == 2) { cancel = true; return; }
        if (c.picked == 1) total = (unsigned)src.sure;
        update([&] { cur->st.shaders = total; });
        if (FILE* f = _wfopen((work + L"\\plan.txt").c_str(), L"ab")) { fprintf(f, "\nChosen: %s\n", c.picked ? "without the files with more than 1,000 combinations" : "up to the limit"); fclose(f); }
    }

    const wstring host = hostPath(work), folder = host.substr(0, host.find_last_of(L'\\'));
    makeHostFolder(work);
    bool ready = CopyFileW(helper.c_str(), host.c_str(), FALSE) && CopyFileW(dll.c_str(), (folder + L"\\d3d9.dll").c_str(), FALSE);
    if (ready && !ownDxvk(*cur) && exists(dxvkConf(*cur)) && !ourConf(*cur)) CopyFileW(dxvkConf(*cur).c_str(), (folder + L"\\dxvk.conf").c_str(), FALSE);  // the person's own settings
    if (!ready) { fail(L"Could not create the compile process"); return; }
    // The same variables that Steam gives to its games, so that the driver writes where the game will read
    static const wchar_t* names[] = {L"__GL_SHADER_DISK_CACHE_PATH", L"__GL_SHADER_DISK_CACHE_APP_NAME", L"__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME", L"__GL_SHADER_DISK_CACHE_SKIP_CLEANUP"};
    if (!steam.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(steam, ec);
        const wchar_t* values[] = {steam.c_str(), L"steamapp_shader_cache", L"steam_shader_cache;steamapp_merged_shader_cache", L"1"};
        for (int i = 0; i < 4; i++) SetEnvironmentVariableW(names[i], values[i]);
    }
    struct Clean { bool on; ~Clean() { if (on) for (auto x : names) SetEnvironmentVariableW(x, nullptr); } } clean{!steam.empty()};
    const uint64_t size = dx9::cache(folders).bytes;
    const CacheFiles old = steam.empty() ? cacheFiles(folders[0].wstring()) : CacheFiles();
    update([&] { cur->st.phase = COMPILING; cur->st.step = 0; cur->st.total = total; });
    unsigned done = 0, refused = 0, crashed = 0;
    FILE* skipped = nullptr;
    long long last = 0;
    std::function<bool(unsigned, unsigned)> part = [&](unsigned from, unsigned count) {
        unsigned bads = 0;
        bool whole = false;
        long long code = runHelper(host, std::to_wstring(from) + L" " + std::to_wstring(count) + L" \"" + pack + L"\"", folder, [&](const std::string& w, unsigned a, unsigned b) {
            bads = b;
            whole |= w == "DONE";
            update([&] { cur->st.step = std::min(done + a, total); cur->st.skipped = refused + crashed + b; });
        }, 180000);
        if (cancel) return false;
        last = code;
        if (whole) { done += count; refused += bads; return true; }
        if (code < 0 || (code >= 2 && code <= 7)) return false;  // it cannot start at all
        if (count > 1) return part(from, count / 2) && part(from + count / 2, count - count / 2);
        crashed++;
        done++;
        if (!skipped) skipped = _wfopen((work + L"\\skipped.txt").c_str(), L"wb");
        if (skipped) fprintf(skipped, "shader %u: the process stopped, code %lld\n", from, code);
        return crashed < 200;
    };
    DeleteFileW((work + L"\\skipped.txt").c_str());
    bool ok = part(0, std::min(total, 8u));  // a few first: nothing is put in the game's folder if DXVK does not work here
    if (ok) oldPlace(*cur);
    if (ok && !installDxvk(*cur, exe.bits)) { fail(L"DXVK could not be copied to the game's folder"); return; }
    if (ok) writeConf(*cur);
    for (unsigned from = 8; ok && from < total; from += 8192) ok = part(from, std::min(8192u, total - from));
    if (skipped) fclose(skipped);
    if (isSource(*cur)) writeMark(*cur);
    if (cancel) return;
    if (!ok) {
        if (before != OURS && before != THEIRS) removeDxvk(*cur);
        fail(crashed ? wstring(L"Too many shaders stopped the compile process") : L"DXVK could not start (code " + std::to_wstring(last) + L"). It needs a recent NVIDIA driver");
        return;
    }
    dx9::Cache now = dx9::cache(folders);
    if (FILE* f = _wfopen(keys.c_str(), L"wb")) { for (auto& k : now.keys) { fwrite(&k.first, 8, 1, f); fwrite(&k.second, 8, 1, f); } fclose(f); }
    if (steam.empty()) {  // whose files they are is not written anywhere: those that changed, and those known from before
        std::string text = readText(driverList(*cur));
        for (auto& x : cacheFiles(folders[0].wstring())) {
            auto i = old.find(x.first);
            std::string line = utf8(x.first) + "\n";
            if ((i == old.end() || i->second != x.second) && text.find(line) == std::string::npos) text += line;
        }
        if (FILE* f = _wfopen(driverList(*cur).c_str(), L"wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
    }
    if (now.keys.empty()) { fail(L"The driver did not keep them. Is its shader cache turned off?"); return; }
    update([&] {
        cur->st.errors = 0;
        cur->st.skipped = refused + crashed;
        cur->st.step = total;
        cur->st.message = ownDxvk(*cur) ? L"Compiled. Start the game with \"Play DXVK\"" : cur->newer ? L"Compiled for its DirectX 9 mode: turn " + wstring(cur->newer) + L" off in the game" : L"Compiled. The game now runs on DXVK: start it as always";
        cur->st.phase = DONE;
        cur->st.cacheMB = now.bytes > size ? (now.bytes - size) / 1048576.0 : 0;
        cur->st.elapsed = GetTickCount() - cur->st.started;
    });
    saveResult();
}

// Before the first compile of a DirectX 9 game: the person decides about the file in the game's folder.
static bool dxvkAllowed(HWND owner, const Game& m) {
    const Dxvk there = dxvkIn(m);
    if ((there == OURS || there == THEIRS) && xnaReady(m)) return true;
    if (xnaTaken(m)) {
        MessageBoxW(owner, (L"This game already has its own\n" + xnaConfig(m) + L"\n\nCacheSmith does not change it, so DXVK cannot be used here.").c_str(), L"CacheSmith", MB_ICONWARNING);
        return false;
    }
    if (there == ANOTHER && !ownDxvk(m)) {
        MessageBoxW(owner, L"The game's folder already has a d3d9.dll from something else, such as a mod. CacheSmith does not replace it, so this game cannot be compiled.", L"CacheSmith", MB_ICONWARNING);
        return false;
    }
    wstring ask = L"In DirectX 9, NVIDIA's driver does not keep compiled shaders. With DXVK the game runs on Vulkan, and there it does.\n\n"
                  L"This copies one file, DXVK's d3d9.dll, to\n" + dxvkTarget(m) + L"\n\nTo go back to DirectX 9, choose \"Remove DXVK\" in this game's \x00B7\x00B7\x00B7 menu. "
                  L"\n\n";
    if (isXna(m)) ask += L"XNA games need two more small files next to it, ShaderWarmXna.dll and " + wstring(m.exe) + L".config, so that DXVK loads first. The same option removes them.\n\n";
    if (ownDxvk(m)) ask += L"This game brings an older DXVK there: its d3d9.dll and dxvk.conf are kept as \".original\", and \"Remove DXVK\" puts them back.\n\n"
                            L"Start it from Steam with \"Play DXVK\", and only in single player. The first visit to a level may still compile: CacheSmith learns from it for the next time.\n\n";
    else if (isSource(m)) ask += L"Compile, play a while and compile again: CacheSmith learns which shaders the game uses.\n\n";
    if (m.newer) ask += L"This game can also use " + wstring(m.newer) + L": this is only for its DirectX 9 mode, so turn the other one off in its settings or its launcher.\n\n";
    return MessageBoxW(owner, (ask + L"Copy it and compile?").c_str(), L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES;
}

// Before every compile of a DirectX 9 game with anti-cheat, the only ones that get a file (DXVK) in their folder: the person decides, and "No" is the default.
static bool antiCheatAllowed(HWND owner, const Game& m) {
    const wstring what = antiCheatIn(m.dir, 3);
    bool sure = true;
    const bool vac = usesVac(m, sure);
    if (what.empty() && !vac) return true;
    const wstring name = what.empty() ? wstring(L"VAC, Valve's anti-cheat") : what + (vac && sure ? L" and VAC" : L"");
    wstring t = !what.empty() || sure ? L"ANTI-CHEAT: " + wstring(m.name) + L" uses " + name + L".\n\n"
                                      : wstring(m.name) + L" may use VAC, Valve's anti-cheat: Steam's list of games could not be read to check it.\n\n";
    if (dxvkIn(m) != THEIRS)
        t += L"To compile it, DXVK's d3d9.dll goes in the game's folder and stays there while you play. An anti-cheat may take that as a modified game: IT MAY BAN YOUR ACCOUNT, and those bans are usually permanent. "
             L"Nobody can say that it is safe, and the risk is yours.\n\n" +
             wstring(vac && what.empty() ? L"The safest way is to play alone with  -insecure  (Steam: Properties > General > Launch options), which turns VAC off. " : L"Do not play online with it. ") +
             L"\"Remove DXVK\" in this game's \x00B7\x00B7\x00B7 menu takes it away.\n\n";
    else t += L"The DXVK that was already in the game's folder is used, and nothing else is put there. But an anti-cheat may take it as a modified game and ban your account.\n\n";
    return MessageBoxW(owner, (t + L"Continue anyway?").c_str(), L"CacheSmith", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

static void unrealJob(const wstring& work) {
    if (isDx9(*cur)) { dx9Job(work, work + L"\\shaders.bin"); return; }
    if (isKeen(*cur)) { keenJob(work); return; }
    if (task == PLAYED) {
        if (cur->api != 11 && !savedAsked().empty()) {
            // The count would include Learn's tests. But what they left can be studied next to what the game left.
            loadResult(*cur);
            update([&] { cur->st.phase = COMPARING; cur->st.step = cur->st.total = 0; });
            if (!makeHost(work)) return;
            long long code = runHelper(hostPath(work), L"--index12 \"" + work + L"\\plan.bin\" \"" + askedPath(*cur) + L"\"", work, [](const std::string&, unsigned, unsigned) {});
            if (cancel) return;
            loadResult(*cur);
            update([&] { cur->st.message = code ? L"Could not read the cache" : L"Learn's tests saved to study. To count again: clean, recompile and play"; });
            return;
        }
        afterPlaying(work);
        return;
    }
    if (cur->api == 11) { unreal11(work); return; }
    if (!analyze(work) || task == ANALYZE || cancel) return;
    if (task != CHECK && !makeHost(work, savedMatch(*cur).runtime)) return;
    if (task == COMPILE) { compileUnreal(work); return; }
    if (task == LEARN) { learn(work); return; }
    if (task == LEARNRAYS) { learnRays(work); return; }
    if (task == CHECK && isHalo(*cur)) {  // its root signatures, tried against what the game left in the cache
        if (!makeHost(work)) return;
        update([&] { cur->st.phase = COMPARING; cur->st.step = 0; cur->st.total = 1; });
        bool found = false, done = false;
        unsigned hits = 0;
        long long code = runHelper(hostPath(work), L"--find12 \"" + work + L"\\plan.bin\" " + wide(worker12::Spec().text()) + L" " + std::to_wstring(GetTickCount() & 0x7fffffff) + L" 1", work,
                                   [&](const std::string& w, unsigned a, unsigned b) {
            if (w == "VERDICT") { found = a > 0; hits = b; done = true; }
            else if (w == "CHECK") update([&] { cur->st.step = a; cur->st.total = b; });
        });
        if (cancel) return;
        if (!done) { fail(helperError(code)); return; }
        loadResult(*cur);
        update([&] {
            if (cur->st.phase != DONE) { cur->st.phase = PLANNED; cur->st.elapsed = 0; }
            cur->st.message = found ? L"Found the game's in the cache (" + std::to_wstring(hits) + L"). See check.txt; now compile" : L"Not found yet (" + std::to_wstring(hits) + L"). See check.txt";
        });
        return;
    }
    if (task == CHECK && !gameList) { fail(L"This game has no list to check with: compile, play and use \"Check after playing\""); return; }
    if (task == CHECK) {
        update([&] { cur->st.phase = COMPARING; cur->st.step = 0; cur->st.total = 1; });
        wstring dll;
        unsigned seed = GetTickCount() & 0x7fffffff, own = ownRuntime(*cur, dll) ? 1 : 0;
        std::vector<worker12::Spec> ways;  // how the process works; each one searches the root signatures
        auto way = [&](unsigned runtime, unsigned level, unsigned atomics, unsigned code, unsigned aftermath = 0) {
            worker12::Spec s;
            s.runtime = runtime; s.level = level; s.atomics = atomics; s.code = code; s.aftermath = aftermath;
            ways.push_back(s);
        };
        way(0, 0, 0, 0);  // as for the other games
        way(own, 1, 1, 0);
        if (exists(worker12::Aftermath::file(cur->dir).wstring()))  // the game brings NVIDIA's crash reports
            for (unsigned a : {63, 73, 43, 62, 72, 42, 61, 71, 41, 13, 23, 33, 53, 2, 3, 1, 12, 11, 22, 21, 32, 31, 52}) way(own, 1, 1, 0, a);
        way(own, 0, 0, 0);
        if (own) way(0, 1, 1, 0);
        way(own, 1, 0, 0);
        way(own, 1, 1, 2);
        way(own, 1, 1, 1);
        DeleteFileW((work + L"\\spec.txt").c_str());
        bool found = false, saved = false;
        unsigned graphics = 0;
        worker12::Spec spec;
        for (size_t i = 0; i < ways.size() && !found; i++) {
            if (!makeHost(work, ways[i].runtime)) return;
            bool done = false;
            long long code = runHelper(hostPath(work), L"--find12 \"" + work + L"\\plan.bin\" " + wide(ways[i].text()) + L" " + std::to_wstring(seed + i) +
                                       (i ? L" 0" : L" 1"), work, [&](const std::string& w, unsigned a, unsigned b) {
                if (w == "VERDICT") { found = a > 0; graphics = b; done = true; }
                else if (w == "CHECK") update([&] { cur->st.step = (unsigned)i * b + a; cur->st.total = (unsigned)ways.size() * b; });
            });
            if (cancel) return;
            if (!done) { fail(helperError(code)); return; }
        }
        if (!found) {
            if (!makeHost(work, false)) return;
            runHelper(hostPath(work), L"--index12 \"" + work + L"\\plan.bin\"", work, [](const std::string&, unsigned, unsigned) {});
            if (cancel) return;
        }
        std::vector<uint8_t> t;
        if (found && worker::readFile((work + L"\\spec.txt").c_str(), t) && !t.empty()) {
            t.push_back(0);
            if (spec.parse((const char*)t.data())) if (FILE* f = _wfopen(matchPath(*cur).c_str(), L"wb")) { saved = fputs(spec.text().c_str(), f) >= 0; fclose(f); }
        }
        loadResult(*cur);
        update([&] {
            if (cur->st.phase != DONE) { cur->st.phase = PLANNED; cur->st.elapsed = 0; }
            cur->st.message = !found ? wstring(L"Nothing from the game found in the cache. See check.txt")
                            : L"Match (" + wide(spec.words()) + L"), graphics " + std::to_wstring(graphics) + L"%" + (saved ? L". Now compile" : L". Could not be saved");
        });
        return;
    }
    update([&] { cur->st.phase = COMPARING; cur->st.step = cur->st.total = 0; });
    unsigned total = 0, missing = 0;
    bool done = false;
    long long code = runHelper(hostPath(work), L"--compare12 \"" + work + L"\\plan.bin\" \"" + recordingPath(*cur) + L"\" " + wide(savedMatch(*cur).text()), work,
                               [&](const std::string& w, unsigned a, unsigned b) { if (w == "COMPARED") { total = a; missing = b; done = true; } });
    if (cancel) return;
    if (!done) { fail(code == 9 ? wstring(L"There is no recording yet") : helperError(code)); return; }
    loadResult(*cur);  // back to the last result, with a remark
    update([&] {
        if (cur->st.phase != DONE) { cur->st.phase = PLANNED; cur->st.elapsed = 0; }
        cur->st.message = L"Recording: " + std::to_wstring(missing) + L" of " + std::to_wstring(total) + L" pipelines not covered";
    });
}

// Is the driver of Riot's Vanguard loaded? On up-to-date PCs, only while one of its games is open.
static bool vanguardRunning() {
    SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE s = m ? OpenServiceW(m, L"vgk", SERVICE_QUERY_STATUS) : nullptr;
    SERVICE_STATUS st = {};
    bool on = s && QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_RUNNING;
    if (s) CloseServiceHandle(s);
    if (m) CloseServiceHandle(m);
    return on;
}

static bool extractUnity(const wstring& work, const wstring& pack, std::vector<std::vector<uint32_t>>* groups = nullptr) {
    update([&] { cur->st.phase = SCANNING; cur->st.step = cur->st.total = 0; });
    unity::Result u;
    try {
        u = unity::extract(cur->dir, pack, work + L"\\shaders.txt", cancel, [](unsigned done, unsigned total, unsigned shaders) {
            update([&] { if (total) cur->st.phase = EXTRACTING; cur->st.step = done; cur->st.total = total; cur->st.shaders = shaders; });
        }, groups);
    } catch (std::exception& x) { u.error = std::string("Could not read the game: ") + x.what(); }
    if (cancel) return false;
    if (!u.error.empty()) { fail(wide(u.error)); return false; }
    update([&] { cur->st.shaders = u.shaders; cur->st.errors = 0; });
    return true;
}

// Snappy, as The Sims 4 keeps its shaders in res\Shaders_DX11.precomp: [varint size][elements]. Empty if it is not one.
static std::vector<uint8_t> unsnappy(const uint8_t* b, size_t avail, size_t limit) {
    size_t i = 0, n = 0;
    for (int shift = 0; i < avail && shift < 35; shift += 7) {
        n |= (size_t)(b[i] & 0x7f) << shift;
        if (!(b[i++] & 0x80)) break;
    }
    std::vector<uint8_t> out;
    if (n < 32 || n > limit) return out;
    out.reserve(n);
    while (out.size() < n && i < avail) {
        const uint8_t t = b[i++];
        size_t len, off;
        if (!(t & 3)) {
            len = t >> 2;
            if (len >= 60) {
                const size_t m = len - 59;
                if (i + m > avail) return {};
                len = 0;
                for (size_t k = 0; k < m; k++) len |= (size_t)b[i + k] << (8 * k);
                i += m;
            }
            len++;
            if (i + len > avail || out.size() + len > n) return {};
            out.insert(out.end(), b + i, b + i + len);
            i += len;
            continue;
        }
        if ((t & 3) == 1) { if (i >= avail) return {}; len = ((t >> 2) & 7) + 4; off = (size_t)(t >> 5) << 8 | b[i++]; }
        else if ((t & 3) == 2) { if (i + 2 > avail) return {}; len = (t >> 2) + 1; off = b[i] | (size_t)b[i + 1] << 8; i += 2; }
        else { if (i + 4 > avail) return {}; len = (t >> 2) + 1; off = b[i] | (size_t)b[i + 1] << 8 | (size_t)b[i + 2] << 16 | (size_t)b[i + 3] << 24; i += 4; }
        if (!off || off > out.size() || out.size() + len > n) return {};
        for (size_t k = 0; k < len; k++) out.push_back(out[out.size() - off]);
    }
    if (out.size() != n) out.clear();
    return out;
}

// The Sims 4: every intact DXBC container inside its exe, once each, into the pack ([u32 size][DXBC]...). Then the ones in
// res\Shaders_DX11.precomp, most of those the game uses: each is a Snappy block that begins with the size and a literal
// whose first bytes are "DXBC", so they are found from those letters, going back to the start of the block.
static bool extractExe(const wstring& work, const wstring& pack) {
    update([&] { cur->st.phase = SCANNING; cur->st.step = cur->st.total = 0; });
    std::vector<uint8_t> b;
    if (!worker::readFile((cur->dir + L"\\" + cur->exe).c_str(), b)) { fail(L"Could not read " + wstring(cur->exe)); return false; }
    FILE* out = _wfopen(pack.c_str(), L"wb");
    if (!out) { fail(L"Could not write the list of shaders"); return false; }
    std::set<std::string> seen;
    unsigned kinds[8] = {}, broken = 0;
    static const char tag[] = "DXBC";
    for (size_t at = 0; at + 32 <= b.size() && !cancel; at += 4) {
        at = std::search(b.begin() + at, b.end(), tag, tag + 4) - b.begin();
        if (at + 32 > b.size()) break;
        uint32_t n;
        memcpy(&n, &b[at + 24], 4);
        if (n < 32 || n > b.size() - at) continue;
        if (!dxbc::intact(&b[at], n)) { broken++; continue; }
        if (!seen.insert(std::string((const char*)&b[at + 4], 16)).second) { at += n - 4; continue; }
        fwrite(&n, 4, 1, out);
        fwrite(&b[at], 1, n, out);
        kinds[(int)dxbc::stage(&b[at], n) & 7]++;
        at += n - 4;
    }
    const size_t fromExe = seen.size();
    unsigned precomp = 0, notWhole = 0;
    std::vector<uint8_t> p;
    if (!cancel && worker::readFile((cur->dir + L"\\res\\Shaders_DX11.precomp").c_str(), p))
        for (size_t at = 0; !cancel && (at = std::search(p.begin() + at, p.end(), tag, tag + 4) - p.begin()) + 32 <= p.size(); at += 4) {
            if (seen.size() % 512 == 0) update([&] { cur->st.shaders = (unsigned)seen.size(); });
            std::vector<uint8_t> c;
            for (size_t from = at >= 8 ? at - 8 : 0; from + 2 <= at && c.empty(); from++) {
                // [varint size][literal tag, 0 to 4 bytes of length] and then the letters
                size_t j = from, n = 0;
                for (int shift = 0; j < at && shift < 35; shift += 7) { n |= (size_t)(p[j] & 0x7f) << shift; if (!(p[j++] & 0x80)) break; }
                if (n < 32 || n > (64u << 20) || j >= at || (p[j] & 3)) continue;
                const size_t extra = (p[j] >> 2) >= 60 ? (p[j] >> 2) - 59 : 0;
                if (j + 1 + extra != at) continue;
                c = unsnappy(&p[from], p.size() - from, n);
                if (c.size() < 32 || memcmp(c.data(), "DXBC", 4) || dxbc::u32(&c[24]) != c.size() || !dxbc::intact(c.data(), c.size())) c.clear();
            }
            if (c.empty()) { notWhole++; continue; }
            precomp++;
            if (!seen.insert(std::string((const char*)&c[4], 16)).second) continue;
            uint32_t n = (uint32_t)c.size();
            fwrite(&n, 4, 1, out);
            fwrite(c.data(), 1, n, out);
            kinds[(int)dxbc::stage(c.data(), n) & 7]++;
        }
    worker::closeSafely(out);
    if (FILE* f = _wfopen((work + L"\\shaders.txt").c_str(), L"wb")) {
        fprintf(f, "%s: %zu shaders, %u that looked like DXBC but were not whole\n", utf8(cur->exe).c_str(), fromExe, broken);
        fprintf(f, "res\\Shaders_DX11.precomp: %u shaders (%zu not in the exe), %u places with DXBC that were not a whole one\n", precomp, seen.size() - fromExe, notWhole);
        fprintf(f, "In all: %zu (stage kinds:", seen.size());
        for (int i = 0; i < 8; i++) if (kinds[i]) fprintf(f, " %d=%u", i, kinds[i]);
        fprintf(f, ")\n");
        fclose(f);
    }
    if (cancel) return false;
    if (seen.empty()) { fail(L"No DirectX 11 shaders found in " + wstring(cur->exe)); return false; }
    update([&] { cur->st.shaders = (unsigned)seen.size(); cur->st.errors = 0; });
    return true;
}

static void compileUnreal(const wstring& work);
static void unity12(const wstring& work, const wstring& pack) {
    std::vector<std::vector<uint32_t>> groups;
    if (!extractUnity(work, pack, &groups) || cancel) return;
    unityplan::Result p;
    try { p = unityplan::plan(pack, groups, work, cancel); } catch (std::exception& x) { p.error = std::string("Could not plan: ") + x.what(); }
    if (cancel) return;
    if (!p.error.empty()) { fail(wide(p.error)); return; }
    if (makeHost(work, savedMatch(*cur).runtime)) compileUnreal(work);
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
    const bool windows = task != PLAYED && !(isPoe2(*cur) && POE2_PART > 1) && readsDxCache(*cur) && !isRiot(*cur) && nvidiaNumber() >= 62101;
    const bool trial = isPoe2(*cur) && POE2_PART > 1 && task != PLAYED;  // what is compiled is only compared: it does not go to the game
    if (trial) { std::error_code ec; std::filesystem::remove_all(d3ds::folder(hostPath(work)), ec); }
    SetEnvironmentVariableW(L"SHADERWARM_WINDOWS_CACHE", windows || trial ? L"1" : nullptr);  // for the helper
    if (gameRunning(*cur)) fail(L"Close " + wstring(cur->name) + L" first");
    else if (ULARGE_INTEGER room = {}; isPoe2(*cur) && task == COMPILE && GetDiskFreeSpaceExW(d3ds::root().substr(0, 3).c_str(), &room, nullptr, nullptr) && room.QuadPart < 35ull << 30) fail(L"Path of Exile 2 needs 35 GB free on the disk with the shader cache");
    else if (windows && !lend(*cur, hostPath(work))) { giveBack(*cur); fail(L"Something is using the game's cache in D3DSCache: see windows_cache.txt"); }
    else if (cur->paks) {
        unrealJob(work);
        if (cur->host) removeTree(work + L"\\run");
        DeleteFileW((work + L"\\flight.bin").c_str());
        DeleteFileW((work + L"\\plan.bin").c_str());
        DeleteFileW((work + L"\\library_list.bin").c_str());
        DeleteFileW((work + L"\\library_everywhere.bin").c_str());
        for (int i = 0; DeleteFileW((work + L"\\library_" + std::to_wstring(i) + L".bin").c_str()); i++) {}
    } else if (task == PLAYED) afterPlaying(work);
    else if (isSims(*cur)) {
        if (extractExe(work, pack) && !cancel) {
            // The shaders the game was recorded creating, many of them not in its exe: added to what is compiled.
            const wstring rec = recordingPath(*cur), codes = rec.substr(0, rec.size() - 4) + L".shaders.bin";
            std::vector<uint8_t> a, b;
            if (worker::readFile(pack.c_str(), a) && worker::readFile(codes.c_str(), b) && !b.empty()) {
                std::set<std::string> have;
                for (size_t at = 0; at + 4 <= a.size();) { uint32_t n = dxbc::u32(&a[at]); if (n < 32 || at + 4 + (size_t)n > a.size()) break; have.insert(std::string((const char*)&a[at + 8], 16)); at += 4 + (size_t)n; }
                unsigned more = 0;
                if (FILE* f = _wfopen(pack.c_str(), L"ab")) {
                    for (size_t at = 0; at + 4 <= b.size();) {
                        uint32_t n = dxbc::u32(&b[at]);
                        if (n < 32 || at + 4 + (size_t)n > b.size()) break;
                        if (dxbc::intact(&b[at + 4], n) && have.insert(std::string((const char*)&b[at + 8], 16)).second) { fwrite(&b[at], 1, 4 + (size_t)n, f); more++; }
                        at += 4 + (size_t)n;
                    }
                    worker::closeSafely(f);
                }
                if (FILE* f = _wfopen((work + L"\\shaders.txt").c_str(), L"ab")) { fprintf(f, "From the recording, not in the exe: %u\n", more); fclose(f); }
                update([&] { cur->st.shaders += more; });
            }
            if (!cancel) compileAll(work, pack);
        }
        bool done = false;
        update([&] { done = cur->st.phase == DONE; });
        if (done && !cancel && exists(recordingPath(*cur))) replay11(work, pack);
    }
    else if (plainUnity(*cur) && cur->api == 12) {
        unity12(work, pack);
        DeleteFileW((work + L"\\flight.bin").c_str());
        DeleteFileW((work + L"\\plan.bin").c_str());
        removeTree(work + L"\\D3D12");
    }
    else if ((plainUnity(*cur) ? extractUnity(work, pack) : extract(work, pack)) && !cancel) compileAll(work, pack);
    // Only the logs stay: the pack and the compile process are rebuilt every time, and NVIDIA keeps
    // its cache elsewhere.
    DeleteFileW(pack.c_str());
    DeleteFileW((pack + L".idx").c_str());
    DeleteFileW((pack + L".tmp").c_str());
    DeleteFileW((work + L"\\" + cur->exe).c_str());
    removeTree(work + L"\\raw");
    removeTree(work + L"\\scan");
    if (trial) {
        long long n = 0;
        for (auto& f : d3ds::files(d3ds::folder(hostPath(work)))) n += d3ds::marks(f, work + L"\\poe2_marks.txt");
        std::error_code ec;
        std::filesystem::remove_all(d3ds::folder(hostPath(work)), ec);
        update([&] { if (cur->st.phase != FAILED_ && n) cur->st.message = L"Test finished: " + std::to_wstring(n) + L" keys saved. Nothing was given to the game"; });
    }
    if (windows && isPoe2(*cur) && task == COMPILE) for (auto& f : d3ds::files(d3ds::folder(hostPath(work)))) d3ds::codes(f, work + L"\\poe2_codes.bin");  // to study
    if (windows && !giveBack(*cur)) update([&] { cur->st.message = L"Compiled, but it could not be handed to the game: restart this app. See windows_cache.txt"; });
    if (cancel) loadResult(*cur);
    update([&] { if (cur->st.phase == FAILED_) cur->st.elapsed = GetTickCount() - cur->st.started; });
    unsigned offer = offerLearn;
    offerLearn = 0;
    WPARAM game = (WPARAM)(cur - games);
    busy = false;
    if (offer && !cancel) PostMessageW(window, WM_OFFER, game, offer);
    return 0;
}

static LRESULT CALLBACK choiceProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    Choice* c = (Choice*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (c && msg == WM_COMMAND && LOWORD(w) >= 100 && LOWORD(w) < 100 + c->buttons.size()) { c->picked = LOWORD(w) - 100; c->done = true; return 0; }
    if (c && (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL))) { c->done = true; return 0; }
    if (c && msg == WM_TIMER) { c->picked = 0; c->done = true; return 0; }
    return DefWindowProcW(h, msg, w, l);
}
static void choose(HWND owner, Choice& c) {
    static const ATOM cls = [] {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = choiceProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"CacheSmithChoice";
        return RegisterClassW(&wc);
    }();
    c.picked = (int)c.buttons.size() - 1;
    c.done = false;
    HFONT font = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HDC dc = GetDC(owner);
    HGDIOBJ old = SelectObject(dc, font);
    RECT room = {0, 0, S(528), 0};
    DrawTextW(dc, c.text.c_str(), -1, &room, DT_CALCRECT | DT_WORDBREAK);
    SelectObject(dc, old);
    ReleaseDC(owner, dc);
    const int text = room.bottom + S(12), each = S(38), whole = S(16) + text + each * (int)c.buttons.size() + S(10);
    RECT o, r = {0, 0, S(560), whole};
    GetWindowRect(owner, &o);
    AdjustWindowRect(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE);
    const int w = r.right - r.left, tall = r.bottom - r.top;
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, MAKEINTATOM(cls), c.title, WS_POPUPWINDOW | WS_CAPTION, (o.left + o.right - w) / 2, std::max(0L, (o.top + o.bottom - tall) / 2), w, tall, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) { DeleteObject(font); return; }
    auto add = [&](const wchar_t* kind, const wchar_t* what, DWORD style, int y, int high, int id) {
        HWND e = CreateWindowExW(0, kind, what, WS_CHILD | WS_VISIBLE | style, S(16), y, S(528), high, h, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(e, WM_SETFONT, (WPARAM)font, TRUE);
        return e;
    };
    add(L"STATIC", c.text.c_str(), SS_NOPREFIX, S(16), text, 0);
    HWND first = nullptr;
    for (size_t i = 0; i < c.buttons.size(); i++) { HWND b = add(L"BUTTON", c.buttons[i], WS_TABSTOP | (i ? 0 : BS_DEFPUSHBUTTON), S(16) + text + each * (int)i, S(32), 100 + (int)i); if (!i) first = b; }
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&c);
    if (c.seconds) SetTimer(h, 1, c.seconds * 1000, nullptr);
    EnableWindow(owner, FALSE);
    ShowWindow(h, SW_SHOW);
    SetFocus(first);
    MSG msg;
    while (!c.done) {
        if (GetMessageW(&msg, nullptr, 0, 0) <= 0) { PostQuitMessage(0); break; }
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnableWindow(owner, TRUE);
    DestroyWindow(h);
    DeleteObject(font);
}

// A small window that asks for one line of text. False if the person cancels.
struct Question { std::string text; HWND edit; bool done, ok; };
static LRESULT CALLBACK questionProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    Question* q = (Question*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (q && msg == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
        q->ok = LOWORD(w) == IDOK;
        wstring b((size_t)GetWindowTextLengthW(q->edit) + 1, 0);
        b.resize(GetWindowTextW(q->edit, &b[0], (int)b.size()));
        q->text = utf8(b);
        q->done = true;
        return 0;
    }
    if (q && msg == WM_CLOSE) { q->done = true; return 0; }
    return DefWindowProcW(h, msg, w, l);
}
static bool ask(HWND owner, const wchar_t* title, const wstring& label, std::string& answer, int more = 0, const wchar_t* no = L"Cancel") {  // more: extra height, for several lines
    static const ATOM cls = [] {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = questionProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ShaderWarmQuestion";
        return RegisterClassW(&wc);
    }();
    const int tall = more ? 40 : 0;  // the text is longer too
    RECT o, r = {0, 0, S(520), S(172 + more + tall)};
    GetWindowRect(owner, &o);
    AdjustWindowRect(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE);
    int w = r.right - r.left, t = r.bottom - r.top;
    Question q = {};
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, MAKEINTATOM(cls), title, WS_POPUPWINDOW | WS_CAPTION, (o.left + o.right - w) / 2,
                             std::max(0L, (o.top + o.bottom - t) / 2), w, t, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) return false;
    HFONT font = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    auto add = [&](const wchar_t* c, const wchar_t* text, DWORD style, int x, int y, int cw, int ch, int id) {
        HWND e = CreateWindowExW(!wcscmp(c, L"EDIT") ? WS_EX_CLIENTEDGE : 0, c, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(cw), S(ch), h,
                                 (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(e, WM_SETFONT, (WPARAM)font, TRUE);
        return e;
    };
    add(L"STATIC", label.c_str(), 0, 16, 12, 488, 74 + tall, 0);
    q.edit = add(L"EDIT", L"", WS_TABSTOP | (more ? ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL : ES_AUTOHSCROLL), 16, 90 + tall, 488, 26 + more, 10);
    if (more) SendMessageW(q.edit, EM_SETLIMITTEXT, 1 << 20, 0);
    add(L"BUTTON", more ? L"Add" : L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 312, 130 + more + tall, 92, 28, IDOK);
    add(L"BUTTON", no, WS_TABSTOP, 412, 130 + more + tall, 92, 28, IDCANCEL);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&q);
    EnableWindow(owner, FALSE);
    ShowWindow(h, SW_SHOW);
    SetFocus(q.edit);
    MSG msg;
    while (!q.done) {
        if (GetMessageW(&msg, nullptr, 0, 0) <= 0) { PostQuitMessage(0); break; }
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnableWindow(owner, TRUE);  // before closing, so that the app keeps the focus
    DestroyWindow(h);
    DeleteObject(font);
    answer = q.text;
    return q.ok;
}

// Looks for encrypted files before starting. If the shaders are in them, asks for the game's AES key until one
// opens them or the person gives up, and goes on with the files that key can open.
static bool unlocked(Game& m) {
    wstring paks = m.dir + L"\\" + m.paks;
    uint8_t raw[32];
    aes::Key key;
    if (savedKey(m, raw)) key.load(raw);
    auto attempt = [&](unreal::Locks& r) {
        try { r = unreal::tryKey(paks, key.set ? &key : nullptr); return true; } catch (std::exception&) { return false; }
    };
    unreal::Locks l;
    if (!attempt(l) || !l.closed || l.libraries || l.packed) return true;  // nothing locked, or the shaders can be read anyway
    wstring why = key.set ? L"The saved key no longer opens this game: an update may have changed it."
                          : wstring(m.name) + L" keeps " + std::to_wstring(l.closed) + L" of its " + std::to_wstring(l.paks) + L" .pak files encrypted.";
    for (;;) {
        std::string text;
        if (!ask(window, L"AES key needed", why + L"\n\nPaste its AES key: 0x followed by 64 digits, or base64. It is saved only on this PC, "
                                                  L"in the app's data folder.", text)) return false;
        if (!aes::parse(text, raw)) { why = L"That is not an AES-256 key: it should have 64 digits (0-9, A-F), or 44 base64 characters."; continue; }
        key.load(raw);
        if (!attempt(l)) return true;
        if (!l.libraries && !l.packed && !(l.loose && !l.closed)) {
            why = l.closed < l.paks ? L"That key opens " + std::to_wstring(l.paks - l.closed) + L" of " + std::to_wstring(l.paks) +
                                      L" files, but none with the game's shaders." : wstring(L"That key does not open any of this game's files.");
            continue;
        }
        FILE* f = _wfopen(keyPath(m).c_str(), L"wb");
        if (!f) { MessageBoxW(window, L"The key is right but could not be saved in the data folder.", L"CacheSmith", MB_ICONWARNING); return false; }
        fputs("0x", f);
        for (uint8_t b : raw) fprintf(f, "%02X", b);
        worker::closeSafely(f);
        wstring done = l.closed ? L"The key opens " + std::to_wstring(l.paks - l.closed) + L" of " + std::to_wstring(l.paks) +
                                  L" files. CacheSmith will work with those." : L"The key opens all " + std::to_wstring(l.paks) + L" files.";
        MessageBoxW(window, done.c_str(), L"CacheSmith", MB_ICONINFORMATION);
        return true;
    }
}

// Fortnite: some packages are locked, each with a key of its own. The person pastes those they have, and can add more later.
static void askRing(Game& m) {
    const wstring paks = m.dir + L"\\" + m.paks;
    std::vector<aes::Key> ring = savedRing(m);
    wstring note;
    for (;;) {
        unreal::Opened o;
        try { o = unreal::tryRing(paks, ring); } catch (std::exception&) { return; }
        std::string text;
        if (!ask(window, L"AES keys (optional)", note + (ring.empty() ? wstring(L"No keys saved yet.") : L"Saved keys: " + std::to_wstring(ring.size()) + L". They open:") +
                 L"\n    " + std::to_wstring(o.tocsOpen) + L" of " + std::to_wstring(o.tocs) + L" locked .utoc files (each one has a key of its own)\n    " + std::to_wstring(o.paksOpen) + L" of " +
                 std::to_wstring(o.paks) + L" locked .pak files (most share the main key)\n\nPaste one key or more; other text is ignored. They are saved only on this PC.", text, 130, L"Close")) return;
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) return;
        std::string kept = readText(ringPath(m));
        const size_t had = ring.size();
        auto now = aes::parseAll(kept + "\n" + text);
        if (now.size() == had) { note = aes::parseAll(text).empty() ? L"There is no key in that text.\n" : L"You had already saved that key.\n"; continue; }
        FILE* f = _wfopen(ringPath(m).c_str(), L"wb");
        if (!f) { MessageBoxW(window, L"The keys could not be saved in the data folder.", L"CacheSmith", MB_ICONWARNING); return; }
        for (auto& k : now) { fputs("0x", f); for (uint8_t b : k) fprintf(f, "%02X", b); fputs("\r\n", f); }
        worker::closeSafely(f);
        ring = savedRing(m);
        note = L"Added: " + std::to_wstring(now.size() - had) + L".\n";
    }
}

static void setApi(Game& m, int api) {
    if (FILE* f = _wfopen(apiPath(m).c_str(), L"wb")) { fprintf(f, "%d", api); fclose(f); }
    loadResult(m);
    m.api = api;
}

static void setMode(Game& m, int mode) {
    if (FILE* f = _wfopen(modePath(m).c_str(), L"wb")) { fprintf(f, "%d", mode); fclose(f); }
    loadResult(m);
    m.mode = mode;
}

static void startJob(Game& m, Task what) {
    if (busy) return;
    cacheBytes[&m - games] = -1;  // it is about to change
    if (only12(m) && m.api != 12) setApi(m, 12);
    if (only11(m) && m.api != 11) setApi(m, 11);
    if (m.paks && m.engine && !m.api) setApi(m, isMessiah(m) && readText(m.dir + L"\\LocalData\\last_graphics_api.tag").compare(0, 4, "dx11") == 0 ? 11 : 12);  // what the card shows until the person picks another
    if (m.paks && !isPoe2(m) && !ownList(m) && !isRe(m) && !isKeen(m) && !isOwn11(m) && !isDx9(m) && !isFortnite(m) && !unlocked(m)) return;  // Fortnite: only small packages are locked
    if (what == COMPILE && isDx9(m) && (!antiCheatAllowed(window, m) || !dxvkAllowed(window, m))) return;
    if (what == COMPILE && isRiot(m) && vanguardRunning() &&
        MessageBoxW(window, L"Riot Vanguard is running, so League of Legends or the Riot client may still be open.\n\n"
                            L"Compiling takes a process with the game's own name, and how Vanguard would see it is not known. It is safer to close "
                            L"them and wait a few seconds until it stops.\n\nCompile anyway?", L"CacheSmith", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    if (busy.exchange(true)) return;
    cancel = false;
    cur = &m;
    task = what;
    update([&] { m.st = State(); m.st.phase = EXTRACTING; m.st.started = GetTickCount(); });
    CloseHandle(CreateThread(nullptr, 0, job, nullptr, 0, nullptr));
}

// ---------------------------------------------------------------- adding games
static void saveGames() {
    FILE* f = _wfopen((dataDir() + L"\\games.txt").c_str(), L"wb");  // one "id=folder" per line, UTF-8
    if (!f) return;
    for (const Game& m : AllGames())
        if (!m.dir.empty()) fprintf(f, "%s=%s\n", utf8(m.id).c_str(), utf8(m.dir).c_str());
    fclose(f);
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

// ---- games found by their engine
struct UnrealFound { wstring dir, paks, host, exe, name; int major = 0, minor = 0; bool unity = false, red = false, messiah = false, tank = false, pubg = false, frost = false, stingray = false, halo = false, re = false, keen = false, riot = false, nier = false, poe2 = false, nine = false, source = false, rage = false, unity9 = false, xna = false, sims = false, any = false; wstring engine, bin, newer; };

// Name and engine version, which Unreal writes in the exe as its product version.
static void readExe(const wstring& exe, UnrealFound& f) {
    DWORD zero, size = GetFileVersionInfoSizeW(exe.c_str(), &zero);
    std::vector<uint8_t> b(size);
    if (!size || !GetFileVersionInfoW(exe.c_str(), 0, size, b.data())) return;
    VS_FIXEDFILEINFO* v = nullptr;
    UINT n = 0;
    if (VerQueryValueW(b.data(), L"\\", (void**)&v, &n) && v && n >= sizeof *v) { f.major = HIWORD(v->dwProductVersionMS); f.minor = LOWORD(v->dwProductVersionMS); }
    struct Lang { WORD language, page; } *lang = nullptr;
    if (!VerQueryValueW(b.data(), L"\\VarFileInfo\\Translation", (void**)&lang, &n) || !lang || n < sizeof *lang) return;
    wchar_t key[64];
    wchar_t* text = nullptr;
    // "++UE4+Release-4.26-CL-...": some studios put their own version in the numbers, but leave this.
    swprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\ProductVersion", lang->language, lang->page);
    if (VerQueryValueW(b.data(), key, (void**)&text, &n) && text && n) {
        const wstring whole(text, wcsnlen(text, n));
        const size_t at = whole.find(L"+Release-");
        int major = 0, minor = 0;
        if (at != wstring::npos && swscanf(whole.c_str() + at + 9, L"%d.%d", &major, &minor) == 2 && (major == 4 || major == 5)) { f.major = major; f.minor = minor; }
    }
    text = nullptr;
    swprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\ProductName", lang->language, lang->page);
    if (!VerQueryValueW(b.data(), key, (void**)&text, &n) || !text || !n) return;
    wstring name(text, wcsnlen(text, n));
    while (!name.empty() && name.back() <= L' ') name.pop_back();
    if (name.size() > 1 && name.find(L"Unreal") == wstring::npos) f.name = name;
}

// Some studios keep the exe elsewhere (Phantom Blade Zero: platform\steam\PBZ.exe): the biggest one, as Unreal's are
// well over 50 MB. `sub`: where to look, inside the game's folder.
static void biggestExe(const wstring& dir, const wstring& sub, int depth, wstring& best, unsigned long long& size) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + sub + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wstring n = fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth && n != L"." && n != L".." && _wcsicmp(n.c_str(), L"Engine") && _wcsicmp(n.c_str(), L"Content") && _wcsicmp(n.c_str(), L"Plugins") && _wcsicmp(n.c_str(), L"Saved"))
                biggestExe(dir, sub + n + L"\\", depth - 1, best, size);
            continue;
        }
        unsigned long long bytes = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        if (n.size() > 4 && !_wcsicmp(n.c_str() + n.size() - 4, L".exe") && bytes > std::max(size, 50ull << 20)) { size = bytes; best = sub + n; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Is `dir` the folder of an Unreal Engine game? It has <project>\Content\Paks and <project>\Binaries\Win64\*-Shipping.exe.
static bool unrealIn(const wstring& dir, UnrealFound& f) {
    std::vector<wstring> projects = subfolders(dir);
    projects.insert(projects.begin(), dir);
    for (const wstring& p : projects) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((p + L"\\Content\\Paks\\*.pak").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        FindClose(h);
        wstring inside = p == dir ? wstring() : p.substr(dir.size() + 1) + L"\\", exe;
        // Wuchang brings another one for the Steam Deck, which comes first by name.
        h = FindFirstFileW((p + L"\\Binaries\\Win64\\*-Win64-Shipping.exe").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) h = FindFirstFileW((p + L"\\Binaries\\Win64\\*-Shipping.exe").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) { FindClose(h); exe = inside + L"Binaries\\Win64\\" + fd.cFileName; }
        else {
            unsigned long long size = 0;
            biggestExe(dir, L"", 3, exe, size);
            if (exe.empty()) continue;
        }
        f = UnrealFound();
        f.dir = dir;
        f.paks = inside + L"Content\\Paks";
        f.exe = exe;
        f.host = exe.substr(exe.find_last_of(L'\\') + 1);
        f.name = dir.substr(dir.find_last_of(L'\\') + 1);
        readExe(dir + L"\\" + exe, f);
        if (!_wcsicmp(inside.c_str(), L"ProjectPBZ\\")) { f.major = 5; f.minor = 7; f.name = L"Phantom Blade Zero"; }  // its exe does not say
        if (!_wcsicmp(inside.c_str(), L"FortniteGame\\")) { f.major = 6; f.minor = 0; f.name = L"Fortnite"; }  // its exe gives the number of the game
        // A 4.26 of Square Enix with mesh shaders. Its root signatures are those of 5.1 with two changes (seen in a recording).
        if (!_wcsicmp(f.host.c_str(), L"ff7rebirth_.exe")) { f.major = 5; f.minor = 1; f.name = L"Final Fantasy VII Rebirth"; }
        if (!_wcsicmp(f.host.c_str(), L"HTGame.exe")) f.name = L"Neverness to Everness";
        if (!_wcsicmp(inside.c_str(), L"SilverPalace\\")) f.name = L"Silver Palace";
        if (!_wcsicmp(inside.c_str(), L"b1\\") && !_wcsicmp(f.host.c_str(), L"b1-Win64-Shipping.exe")) {
            // It says 5.0, but builds its root signatures as 5.1 does: only the tables each stage needs, and six numbers for
            // the triangle in ray tracing (seen in a recording).
            f.name = L"Black Myth: Wukong";
            f.major = 5;
            f.minor = 1;
        }
        return true;
    }
    // Neverness to Everness: its launcher is outside, and the game two folders further in.
    const wstring inner = dir + L"\\Client\\WindowsNoEditor";
    return exists(inner) && unrealIn(inner, f);
}

// Is it the folder of a Unity game? It has <name>.exe and <name>_Data.
static bool unityIn(const wstring& dir, UnrealFound& f) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.exe").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        wstring name = fd.cFileName;
        name.resize(name.size() - 4);
        wstring data = dir + L"\\" + name + L"_Data";
        if (!exists(data + L"\\globalgamemanagers") && !exists(data + L"\\data.unity3d")) continue;
        f = UnrealFound();
        f.dir = dir;
        f.host = fd.cFileName;
        f.paks = name + L"_Data";
        f.name = dir.substr(dir.find_last_of(L'\\') + 1);
        // A folder with a name that says nothing (SiNiSistar2: WIN\SiNiSistar2.exe): the exe's name instead
        for (const wchar_t* plain : {L"WIN", L"Windows", L"Win64", L"Win32", L"x64", L"x86", L"bin", L"Game", L"Build", L"StandaloneWindows64"})
            if (!_wcsicmp(f.name.c_str(), plain)) f.name = name;
        f.unity = found = true;
        const std::vector<int> modes = unity::graphics(data);
        if (!modes.empty() && modes[0] == 1) { f.unity = false; f.unity9 = true; f.exe = f.host; }  // DirectX 9 is its first mode
    } while (!found && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// REDengine 4: Cyberpunk 2077 is the only game with it so far.
static bool messiahIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\Engine\\Binaries\\Win64r\\wwm.exe")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"LocalData\\Cache\\LocalShaders\\dx12";
    f.host = L"wwm.exe";
    f.exe = L"Engine\\Binaries\\Win64r\\" + f.host;
    f.name = L"Where Winds Meet";
    f.messiah = true;
    return true;
}
static bool redIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\bin\\x64\\Cyberpunk2077.exe") || !exists(dir + L"\\engine\\shader_final.cache")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"engine";
    f.host = L"Cyberpunk2077.exe";
    f.exe = L"bin\\x64\\" + f.host;
    f.name = L"Cyberpunk 2077";
    f.red = true;
    return true;
}
// RE Engine: its .pak files have always these names.
static bool reIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\re_chunk_000.pak")) return false;
    wstring exe;
    unsigned long long size = 0;
    biggestExe(dir, L"", 0, exe, size);
    if (exe.empty()) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L".";
    f.host = f.exe = exe;
    f.name = !_wcsicmp(exe.c_str(), L"re4.exe") ? wstring(L"Resident Evil 4") : !_wcsicmp(exe.c_str(), L"MonsterHunterWilds.exe") ? wstring(L"Monster Hunter Wilds") : !_wcsicmp(exe.c_str(), L"re9.exe") ? wstring(L"Resident Evil Requiem") : !_wcsicmp(exe.c_str(), L"re2.exe") ? wstring(L"Resident Evil 2") : !_wcsicmp(exe.c_str(), L"re3.exe") ? wstring(L"Resident Evil 3") : !_wcsicmp(exe.c_str(), L"re7.exe") ? wstring(L"Resident Evil 7") : !_wcsicmp(exe.c_str(), L"OnimushaWotS.exe") ? wstring(L"Onimusha: Way of the Sword") : dir.substr(dir.find_last_of(L'\\') + 1);
    f.re = true;
    return true;
}
static bool keenIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\enshrouded.exe") || !keen::Game::here(dir)) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L".";
    f.host = f.exe = L"enshrouded.exe";
    f.name = L"Enshrouded";
    f.keen = true;
    return true;
}
// Path of Exile 2: only its files are read. It checks its own ones and tells its server (seen with our version.dll in the
// offline copy), so the recorder is never offered for it.
static bool poe2In(const wstring& dir, UnrealFound& f) {
    return false;  // still being tried
    if (!exists(dir + L"\\Bundles2\\ShadersDX12\\Folders")) return false;
    for (const wchar_t* exe : {L"PathOfExileSteam.exe", L"PathOfExile.exe"}) if (exists(dir + L"\\" + exe)) {
        f = UnrealFound();
        f.dir = dir;
        f.paks = L"Bundles2";
        f.host = f.exe = exe;
        f.name = L"Path of Exile 2";
        f.poe2 = true;
        return true;
    }
    return false;
}
static bool riotIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\Game\\League of Legends.exe") || !exists(dir + L"\\" + riot::ARCHIVE)) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"Game\\DATA\\FINAL";
    f.host = L"League of Legends.exe";
    f.exe = L"Game\\" + f.host;
    f.name = L"League of Legends";
    f.riot = true;
    return true;
}
// The one from Steam. The one from Battle.net keeps its files in another way.
static bool tankIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\Overwatch.exe") || !exists(dir + L"\\data\\data.000.000")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"data";
    f.host = f.exe = L"Overwatch.exe";
    f.name = L"Overwatch";
    f.tank = true;
    return true;
}
static bool pubgIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\TslGame\\Binaries\\Win64\\TslGame.exe") || !exists(dir + L"\\TslGame\\Content\\Paks\\pakchunk0-WindowsNoEditor.pak")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"TslGame\\Content\\Paks";
    f.exe = L"TslGame\\Binaries\\Win64\\TslGame.exe";
    f.host = L"TslGame.exe";
    f.name = L"PUBG";
    f.pubg = true;
    return true;
}
static bool frostIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\bfv.exe") || !exists(dir + L"\\Data\\Win32\\installation")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"Data\\Win32\\installation";
    f.host = f.exe = L"bfv.exe";
    f.name = L"Battlefield V";
    f.frost = true;
    return true;
}
static bool stingrayIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\bin\\helldivers2.exe") || !exists(dir + L"\\data\\bundles.nxa")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"data";
    f.host = L"helldivers2.exe";
    f.exe = L"bin\\" + f.host;
    f.name = L"Helldivers 2";
    f.stingray = true;
    return true;
}
static bool haloIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\game\\HaloInfinite.exe") || !exists(dir + L"\\deploy\\pc\\globals\\common-rtx-new.module")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"deploy";
    f.host = L"HaloInfinite.exe";
    f.exe = L"game\\" + f.host;
    f.name = L"Halo Infinite";
    f.halo = true;
    return true;
}
static bool nierIn(const wstring& dir, UnrealFound& f) {
    if (!exists(dir + L"\\NieRAutomata.exe") || !exists(dir + L"\\data\\data000.cpk")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"data";
    f.host = f.exe = L"NieRAutomata.exe";
    f.name = L"NieR:Automata";
    f.nier = true;
    return true;
}
// Unreal Engine 3 in DirectX 9: <project>\CookedPC...\*ShaderCache-PC-D3D-SM3.* and an exe in Binaries that loads d3d9.dll.
static bool nineIn(const wstring& dir, UnrealFound& f) {
    std::vector<wstring> projects = subfolders(dir);
    projects.insert(projects.begin(), dir);
    bool library = false;
    WIN32_FIND_DATAW fd;
    for (size_t i = 0; i < projects.size() && !library; i++) {
        HANDLE c = FindFirstFileW((projects[i] + L"\\CookedPC*").c_str(), &fd);
        if (c == INVALID_HANDLE_VALUE) continue;
        std::vector<wstring> cooked;
        do if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) cooked.push_back(projects[i] + L"\\" + fd.cFileName); while (FindNextFileW(c, &fd));
        FindClose(c);
        for (auto& x : cooked) {
            HANDLE h = FindFirstFileW((x + L"\\*ShaderCache*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do library |= dx9::isLibrary(fd.cFileName); while (!library && FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    if (!library) return false;
    wstring best;
    unsigned long long size = 0;
    for (auto& p : projects) for (const wchar_t* sub : {L"\\Binaries\\Win32", L"\\Binaries\\Win64", L"\\Binaries"}) {
        HANDLE h = FindFirstFileW((p + sub + L"\\*.exe").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            unsigned long long bytes = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
            wstring e = p + sub + L"\\" + fd.cFileName;
            if (bytes <= std::max(size, 3ull << 20) || !dx9::look(e).nine) continue;
            size = bytes;
            best = e.substr(dir.size() + 1);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (best.empty()) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L".";
    f.exe = best;
    f.host = best.substr(best.find_last_of(L'\\') + 1);
    f.name = dir.substr(dir.find_last_of(L'\\') + 1);
    if (dx9::look(dir + L"\\" + best).newer) f.newer = L"DirectX 10 or 11";
    f.nine = true;
    return true;
}
// Source: Black Mesa, which brings a DXVK of its own, and Garry's Mod of 64 bits. The others are found by `anyNine`.
static bool sourceIn(const wstring& dir, UnrealFound& f) {
    if (exists(dir + L"\\gmod_win64.exe") && exists(dir + L"\\bin\\win64\\shaderapidx9.dll") && exists(dir + L"\\garrysmod\\garrysmod_dir.vpk")) {
        f = UnrealFound();
        f.dir = dir;
        f.paks = L"garrysmod";
        f.host = f.exe = L"gmod_win64.exe";
        f.bin = L"bin\\win64";
        f.name = L"Garry's Mod";
        f.source = true;
        return true;
    }
    if (!exists(dir + L"\\bms.exe") || !exists(dir + L"\\bin\\shaderapidx9.dll") || !exists(dir + L"\\hl2\\hl2_misc_dir.vpk")) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"hl2";
    f.host = f.exe = L"bms.exe";
    f.bin = L"bin\\thirdparty\\dxvk-windows-x86";
    f.name = L"Black Mesa";
    f.source = true;
    return true;
}
// Any other game that draws with DirectX 9, whatever its engine.
static bool anyNine(const wstring& dir, UnrealFound& f) {
    dx9any::Found g;
    if (!exists(dir) || !dx9any::find(dir, g)) return false;
    const wstring full = dir + L"\\" + g.exe, folder = full.substr(0, full.find_last_of(L'\\')), stem = full.substr(folder.size() + 1, full.size() - folder.size() - 5);
    if (exists(folder + L"\\" + stem + L"_Data\\mainData")) return false;  // Unity 4 and older: its shaders are kept as text, which is not read
    if (!g.newer.empty()) {  // many of 32 bits name d3d9.dll and only draw with the later one: it has to have shaders for it
        std::atomic<bool> no{false};
        dx9any::Pack few;
        dx9any::read(dx9any::files(dir), few, no, [](size_t) {}, 256ull << 20, 16);
        if (!few.count()) return false;
    }
    f = UnrealFound();
    f.dir = dir;
    f.paks = L".";
    f.exe = g.exe;
    f.host = g.exe.substr(g.exe.find_last_of(L'\\') + 1);
    f.bin = g.bin;
    f.newer = wide(g.newer);
    f.engine = g.bin.empty() ? wide(dx9any::engine(dir, full)) : wstring(L"Source");
    f.name = dir.substr(dir.find_last_of(L'\\') + 1);
    f.any = true;
    return true;
}
// Rockstar's engine in DirectX 9: Grand Theft Auto IV. It keeps its shaders for each kind of graphics card in folders of common\shaders,
// and DXVK tells it that the card is not NVIDIA's: all the folders are compiled, as they share most shaders. Steam's has one folder more.
static bool rageIn(const wstring& dir, UnrealFound& f) {
    for (const wchar_t* sub : {L"", L"GTAIV\\"}) {
        const wstring in = dir + L"\\" + sub;
        if (!exists(in + L"GTAIV.exe") || !exists(in + L"common\\shaders\\win32_30\\gta_default.fxc")) continue;
        f = UnrealFound();
        f.dir = dir;
        f.paks = wstring(sub) + L"common\\shaders";
        f.exe = wstring(sub) + L"GTAIV.exe";
        f.host = L"GTAIV.exe";
        f.name = L"Grand Theft Auto IV";
        f.rage = true;
        return true;
    }
    return false;
}
// XNA 4, which is always DirectX 9 and of 32 bits: Terraria. FNA and MonoGame read the same files, but draw in other ways.
static bool xnaIn(const wstring& dir, UnrealFound& f) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\Content\\*.xnb").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    if (exists(dir + L"\\FNA.dll") || exists(dir + L"\\MonoGame.Framework.dll")) return false;
    h = FindFirstFileW((dir + L"\\*.exe").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    wstring best;
    unsigned long long size = 0;
    static const char name[] = "Microsoft.Xna.Framework.Graphics";
    do {
        const unsigned long long z = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        if (z <= size || z > 300ull << 20) continue;
        const dx9::Bytes b = dx9::read(dir + L"\\" + fd.cFileName);
        if (std::search(b.begin(), b.end(), name, name + sizeof name - 1) == b.end()) continue;
        best = fd.cFileName;
        size = z;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (best.empty()) return false;
    f = UnrealFound();
    f.dir = dir;
    f.paks = L"Content";
    f.exe = f.host = best;
    f.name = dir.substr(dir.find_last_of(L'\\') + 1);
    f.xna = true;
    return true;
}
// The Sims 4: Game\Bin\TS4_x64.exe is the DirectX 11 version (TS4_DX9_x64.exe, the old one, is left alone).
// Paused on 22-dic-2026 (v137): it worked (1,941 used / 2), but Gabo noticed no change in the game. The code stays; to bring it back, set it to false.
static const bool SIMS_PAUSED = true;
static bool simsIn(const wstring& dir, UnrealFound& f) {
    if (SIMS_PAUSED) return false;
    for (const wchar_t* inside : {L"\\Game\\Bin", L"\\Bin", L""}) {
        const wstring bin = dir + inside;
        if (!exists(bin + L"\\TS4_x64.exe") || !exists(bin + L"\\GraphicsRules.sgr")) continue;
        f = UnrealFound();
        f.dir = bin;
        f.host = f.exe = L"TS4_x64.exe";
        f.name = L"The Sims 4";
        f.sims = true;
        return true;
    }
    return false;
}
// CacheSmith, the public version (built with -DCACHESMITH by dev/cachesmith.py): Unity, RE Engine and Unreal 4/5 for now,
// Fortnite and DirectX 9 games, without the recorder. No other game of Unreal 6 has been seen.
// Those told by the files of their engine, in the very folder of the game.
static bool knownIn(const wstring& dir, UnrealFound& f) {
    // Not yet here: Path of Exile 2 (paused), Battlefield V (waits for more Frostbite games), NieR:Automata (Steam version unchecked),
    // Helldivers 2 (taken out for now, in experimental 4) and Halo Infinite (not working yet).
    if (riotIn(dir, f) || tankIn(dir, f) || pubgIn(dir, f) || redIn(dir, f) || messiahIn(dir, f) || reIn(dir, f) || keenIn(dir, f)) return true;
    if (unrealIn(dir, f)) return f.paks.compare(0, 13, L"FortniteGame\\") == 0 || f.major < 6;
    return unityIn(dir, f) || nineIn(dir, f) || sourceIn(dir, f) || rageIn(dir, f) || xnaIn(dir, f);
}
// Any other of DirectX 9 is looked for by its exe, in the folders inside too: with one for many games (D:\Games), that found
// the exe of one of them and took all of it for a game.
static bool engineIn(const wstring& dir, UnrealFound& f) {
    if (knownIn(dir, f)) return true;
    if (!anyNine(dir, f)) return false;
    UnrealFound g;
    if (f.exe.find(L'\\') != wstring::npos) for (const wstring& sub : subfolders(dir)) if (knownIn(sub, g)) return false;
    return true;
}

// The entry for that game in `games`, adding it at the end if it is new. Null if there is no room.
static Game* unrealGame(const UnrealFound& f) {
    wstring id = L"u_";
    const wstring last = f.dir.substr(f.dir.find_last_of(L'\\') + 1);
    for (wchar_t c : _wcsicmp(last.c_str(), L"WindowsNoEditor") && !f.sims ? last : f.name) if (iswalnum(c) && c < 128) id += (wchar_t)towlower(c);
    if (id.size() == 2) id += L"game";
    for (int i = 4; i < GAMES; i++) {
        if (!_wcsicmp(games[i].dir.c_str(), f.dir.c_str())) return &games[i];
        if (id == games[i].id && games[i].dir.empty()) return &games[i];  // removed before, now back
    }
    for (int n = 2, again = 1; again; n++) {
        again = 0;
        for (int i = 0; i < GAMES; i++) again |= id == games[i].id;
        if (again) id = id.substr(0, id.find(L'-')) + L"-" + std::to_wstring(n);
    }
    if (GAMES == MAX_GAMES) return nullptr;
    auto keep = [](const wstring& s) -> const wchar_t* { return _wcsdup(s.c_str()); };  // entries last as long as the app
    Game& g = games[GAMES];
    wstring exe = f.unity || f.sims ? f.host : f.exe, initials;
    bool start = true;
    for (wchar_t c : f.name) { if (start && iswalnum(c) && initials.size() < 2) initials += (wchar_t)towupper(c); start = !iswalnum(c); }
    static const COLORREF colors[] = {RGB(60, 84, 120), RGB(112, 62, 88), RGB(52, 104, 72), RGB(122, 84, 40), RGB(70, 70, 128)};
    g.id = keep(id);
    g.name = keep(f.name);
    g.initials = keep(initials);
    g.exe = keep(exe);
    g.data = g.studio = L"";
    g.icon = colors[GAMES % 5];
    g.tested = false;
    if (f.sims) {
        g.engine = L"Sims 4";
        GAMES++;
        return &g;
    }
    if (f.unity) {
        g.data = keep(f.paks);
        GAMES++;
        return &g;
    }
    g.paks = keep(f.paks);
    g.host = keep(f.host);
    if (f.poe2 || f.red || f.messiah || f.re || f.keen || f.riot || f.nier || f.tank || f.pubg || f.frost || f.stingray || f.halo || f.nine || f.source || f.rage || f.unity9 || f.xna || f.any) {
        g.nine = f.nine || f.source || f.rage || f.unity9 || f.xna || f.any;
        g.bin = f.bin.empty() ? nullptr : keep(f.bin);
        g.newer = f.newer.empty() ? nullptr : keep(f.newer);
        g.engine = f.any ? keep(f.engine) : f.xna ? L"XNA" : f.unity9 ? L"Unity 5" : f.rage ? L"RAGE" : f.source ? L"Source" : f.nine ? L"Unreal Engine 3" : f.keen ? L"Keen" : f.nier ? L"PlatinumGames" : f.tank ? L"Tank" : f.pubg ? L"TslGame" : f.frost ? L"Frostbite" : f.stingray ? L"Stingray" : f.halo ? L"Slipspace" : f.riot ? L"Riot" : f.poe2 ? L"PoE2" : f.re ? L"RE" : f.messiah ? L"Messiah" : L"RED 4";
        if (f.riot || f.nier || f.tank || f.pubg) g.api = 11;
        GAMES++;
        return &g;
    }
    bool known = f.major == 4 || f.major == 5 || f.major == 6;  // some studios write their own version there
    wstring engine = known ? std::to_wstring(f.major) + L"." + std::to_wstring(f.minor) : wstring(L"?");
    g.engine = keep(engine);
    g.blocked = known && unreal::rulesFor(f.major, f.minor) < 0 && !(f.major == 4 && f.minor >= 16 && f.minor < 26) ?  // those, in DirectX 11
        keep(L"Unreal Engine " + engine + L": not supported yet") : nullptr;
    GAMES++;
    return &g;
}

static void loadGames() {
    std::string all = readText(dataDir() + L"\\games.txt") + "\n", line;
    for (char c : all) {
        if (c == '\r') continue;
        if (c != '\n') { line += c; continue; }
        size_t eq = line.find('=');
        if (eq != std::string::npos)
            for (Game& m : AllGames())
                if (utf8(m.id) == line.substr(0, eq)) m.dir = wide(line.substr(eq + 1));
        UnrealFound f;
        if (line.compare(0, 2, "u_") == 0 && eq != std::string::npos && engineIn(wide(line.substr(eq + 1)), f))
            if (Game* g = unrealGame(f)) g->dir = f.dir;
        line.clear();
    }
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

// "steamapps\\common" of every Steam library. Read only.
static std::vector<wstring> steamFolders() {
    std::vector<wstring> out;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &k) != ERROR_SUCCESS) return out;
    wstring steam = regString(k, L"SteamPath");
    RegCloseKey(k);
    if (steam.empty()) return out;
    for (wchar_t& c : steam) if (c == L'/') c = L'\\';
    out.push_back(steam + L"\\steamapps\\common");
    std::string all = readText(steam + L"\\steamapps\\libraryfolders.vdf");
    for (size_t at = 0; (at = all.find("\"path\"", at)) != std::string::npos;) {
        at = all.find('"', at + 6);
        if (at == std::string::npos) break;
        std::string v;
        for (at++; at < all.size() && all[at] != '"'; at++) {
            if (all[at] == '\\' && at + 1 < all.size()) at++;
            v += all[at];
        }
        out.push_back(wide(v) + L"\\steamapps\\common");
    }
    return out;
}

// Installed folder of each game, or empty. Looks at the launcher's records first, then next to
// the games it (or the person) already knows about, where HoYoPlay usually installs the others.
static std::vector<wstring> findInstalled() {
    std::vector<wstring> places = launcherFolders();
    for (const Game& m : AllGames())
        if (added(m)) places.push_back(m.dir);
    size_t n = places.size();
    for (size_t i = 0; i < n; i++) {
        size_t slash = places[i].find_last_of(L'\\');
        if (slash != wstring::npos && slash > 2) places.push_back(places[i].substr(0, slash));
    }
    std::vector<wstring> found(4), steam = steamFolders();
    for (int i = 0; i < 4; i++)
        for (size_t p = 0; games[i].folder && p < steam.size() && found[i].empty(); p++)
            if (exists(steam[p] + L"\\" + games[i].folder + L"\\" + games[i].exe)) found[i] = steam[p] + L"\\" + games[i].folder;
    for (int i = 0; i < 4; i++)
        for (size_t p = 0; p < places.size() && found[i].empty(); p++) found[i] = gameIn(games[i], places[p]);
    return found;
}

// ---------------------------------------------------------------- interface
static RECT R(int x, int y, int w, int h) { return {S(x), S(y), S(x + w), S(y + h)}; }
// Unscaled layout: a toolbar, then one card per added game.
static const int WIDTH = 960, MIN_WIDTH = 760, MIN_HEIGHT = 260, TOP = 56, CARD = 164;
static int viewW = WIDTH;  // current client width, unscaled
static int scrollY = 0;    // how far the cards are scrolled, unscaled
static int rowY(int row) { return TOP + row * CARD - scrollY; }
static const RECT addButton = {12, 12, 132, 46}, libButton = {140, 12, 280, 46}, againButton = {288, 12, 448, 46};
static wstring againSays;     // what the Refresh button found, for a few seconds
static DWORD againSince = 0;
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

// For a Steam game whose exe has no icon (Resident Evil 7 without ray tracing): the picture Steam keeps for its library,
// read from Steam's own cache (appcache\librarycache), as a square of n pixels: the middle of the tall cover, else of the
// header. Null if there is none. Read only; decoded with Windows' WIC.
static HICON steamPicture(const wstring& dir, int n) {
    std::vector<wstring> commons = steamFolders();
    if (commons.empty()) return nullptr;
    const wstring root = commons[0].substr(0, commons[0].size() - wcslen(L"\\steamapps\\common"));
    const wstring folder = dir.substr(dir.find_last_of(L'\\') + 1);
    wstring app;
    for (const wstring& common : commons) {
        if (_wcsnicmp(dir.c_str(), (common + L"\\").c_str(), common.size() + 1)) continue;
        const wstring apps = common.substr(0, common.find_last_of(L'\\'));
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((apps + L"\\appmanifest_*.acf").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::string t = readText(apps + L"\\" + fd.cFileName);
            size_t at = t.find("\"installdir\"");
            if (at == std::string::npos || (at = t.find('"', at + 12)) == std::string::npos) continue;
            const size_t end = t.find('"', at + 1);
            if (end != std::string::npos && !_wcsicmp(wide(t.substr(at + 1, end - at - 1)).c_str(), folder.c_str())) {
                app = fd.cFileName;
                app = app.substr(12, app.size() - 16);  // appmanifest_<id>.acf
            }
        } while (app.empty() && FindNextFileW(h, &fd));
        FindClose(h);
        if (!app.empty()) break;
    }
    if (app.empty()) return nullptr;
    const wstring cache = root + L"\\appcache\\librarycache";
    std::vector<wstring> tries;
    for (const wchar_t* kind : {L"library_600x900", L"header"}) {
        tries.push_back(cache + L"\\" + app + L"\\" + kind + L".jpg");  // newer Steam
        tries.push_back(cache + L"\\" + app + L"_" + kind + L".jpg");      // older Steam
        std::error_code ec;  // newer Steam also keeps them one folder down
        for (auto it = std::filesystem::recursive_directory_iterator(cache + L"\\" + app, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            if (!_wcsicmp(it->path().filename().c_str(), (wstring(kind) + L".jpg").c_str())) tries.push_back(it->path().wstring());
    }
    static const GUID factoryClass = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
    static const GUID factoryId = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
    static const GUID bgra = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10}};  // 32bppPBGRA
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(factoryClass, nullptr, CLSCTX_INPROC_SERVER, factoryId, (void**)&wic)) || !wic) return nullptr;
    HICON result = nullptr;
    for (const wstring& file : tries) {
        if (result || !exists(file)) continue;
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICBitmapClipper* clip = nullptr;
        IWICBitmapScaler* scale = nullptr;
        IWICFormatConverter* conv = nullptr;
        UINT w = 0, h = 0;
        if (SUCCEEDED(wic->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &frame)) &&
            SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
            const UINT side = std::min(w, h);
            WICRect r = {(INT)(w - side) / 2, (INT)(h - side) / 2, (INT)side, (INT)side};
            std::vector<uint32_t> px((size_t)n * n);
            if (SUCCEEDED(wic->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(frame, &r)) && SUCCEEDED(wic->CreateBitmapScaler(&scale)) &&
                SUCCEEDED(scale->Initialize(clip, n, n, WICBitmapInterpolationModeFant)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(scale, bgra, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
                SUCCEEDED(conv->CopyPixels(nullptr, n * 4, (UINT)px.size() * 4, (BYTE*)px.data()))) {
                HBITMAP color = CreateBitmap(n, n, 1, 32, px.data()), mask = CreateBitmap(n, n, 1, 1, nullptr);
                ICONINFO ii = {TRUE, 0, 0, mask, color};
                result = color && mask ? CreateIconIndirect(&ii) : nullptr;
                if (color) DeleteObject(color);
                if (mask) DeleteObject(mask);
            }
        }
        for (IUnknown* x : {(IUnknown*)conv, (IUnknown*)scale, (IUnknown*)clip, (IUnknown*)frame, (IUnknown*)dec}) if (x) x->Release();
    }
    wic->Release();
    return result;
}

// The game's own icon, read from its installed exe (nothing is copied into this app). Null if it has none.
static HICON gameIcon(const Game& m) {
    static wstring from[MAX_GAMES];
    static HICON icon[MAX_GAMES];
    int i = (int)(&m - games);
    wstring exe = m.dir + L"\\" + m.exe;
    if (from[i] != exe) {
        if (icon[i]) DestroyIcon(icon[i]);
        icon[i] = nullptr;
        UINT id;
        if (PrivateExtractIconsW(exe.c_str(), 0, S(66), S(66), &icon[i], &id, 1, 0) != 1) icon[i] = nullptr;
        if (!icon[i]) icon[i] = steamPicture(m.dir, S(66));  // the exe has none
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
    text(dc, m.blocked ? L"Unreal " + wstring(m.engine) : wstring(isFortnite(m) ? (m.mode == 1 ? L"Performance" : L"Normal") : isDx9(m) ? L"DirectX 9 (DXVK)" : isKeen(m) ? L"Vulkan" : (m.paks && m.api != 11) || (plainUnity(m) && m.api == 12) ? L"DirectX 12" : L"DirectX 11"), R(162, y + 34, 116, 34), 13, white);
    {  // chevron, drawn so it does not depend on the font
        HPEN pen = CreatePen(PS_SOLID, S(2), grey);
        HGDIOBJ old = SelectObject(dc, pen);
        POINT v[3] = {{S(286), S(y + 49)}, {S(291), S(y + 54)}, {S(296), S(y + 49)}};
        Polyline(dc, v, 3);
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    text(dc, L"\x00B7\x00B7\x00B7", menuRect(row), 16, grey, true, DT_CENTER);

    bool working = s.phase == ANALYZING || s.phase == COMPARING || s.phase == SCANNING || s.phase == EXTRACTING || s.phase == COMPILING;
    bool has = added(m);
    bool stale = s.phase == DONE && m.outdated;
    bool locked = (busy && &m != cur) || m.blocked;  // another game is compiling, or this one cannot be
    bool first = has && !locked && (s.phase == IDLE || s.phase == PLANNED || stale);
    box(dc, buttonRect(row), first ? blue : cardColor, first ? blue : lineColor, 8);
    text(dc, working ? L"Cancel" : s.phase == IDLE || s.phase == PLANNED ? L"Compile" : L"Recompile", buttonRect(row), 13,
         first ? RGB(14, 18, 24) : has && !locked ? white : grey, false, DT_CENTER);

    text(dc, L"Shaders", R(318, y + 46, 100, 18), 11, grey, false, DT_CENTER);
    text(dc, s.shaders ? std::to_wstring(s.shaders) : L"--", R(318, y + 66, 100, 34), 24, white, true, DT_CENTER);

    wstring status = m.tested ? L"Not compiled" : L"Not compiled (experimental: not tested yet)";
    // Each version of DirectX keeps its own cache: a reminder while nothing is compiled.
    if (m.paks && m.engine && !only12(m) && !only11(m)) status = L"Not compiled \x00B7 pick the DirectX version the game is set to use";
    if (notOpened(m, m.api)) status = m.api == 11 ? L"Open the game once in DirectX 11 before compiling" : L"Open the game once in DirectX 12 before compiling";
    if (isFortnite(m)) status = m.mode == 1 ? L"Not compiled" : L"Not compiled \x00B7 Normal mode is experimental";
    if (has && s.phase == IDLE && cacheBytes[&m - games] > 0 && !notOpened(m, m.api)) {
        wchar_t mb[48];
        swprintf(mb, 48, L"%.0f MB", cacheBytes[&m - games] / 1048576.0);
        status = L"Not compiled here \x00B7 the driver already keeps " + wstring(mb) + L" of its shaders";
    }
    COLORREF color = grey;
    double frac = 0;
    if (!has) {
        status = L"Game not found. Remove it with \x00B7\x00B7\x00B7 and add it again";
        color = amber;
    } else if (m.blocked) {
        status = m.blocked + wstring(ignoresCache(m) ? L" \x00B7 known to ignore the cache" : L"");
        color = amber;
    } else if (s.phase == ANALYZING) {
        status = L"Reading shaders " + std::to_wstring(s.step) + L" / " + std::to_wstring(s.total);
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (s.phase == COMPARING) {
        status = !s.message.compare(0, 8, L"Finding ") ? s.message : s.total ? L"Looking for the game's shaders in the cache" : L"Comparing the recording with the plan";
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (s.phase == PLANNED) {
        status = s.message;
        color = green;
        frac = 1;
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
        status = (s.rays ? L"Compiling Raytracing " : L"Compiling ") + std::to_wstring(s.step) + L" / " + std::to_wstring(s.total);
        color = blue;
        frac = s.total ? (double)s.step / s.total : 0;
    } else if (stale) {
        status = m.outdated == 1 ? L"Game updated: recompile needed" : m.outdated == 2 ? L"NVIDIA driver updated: recompile needed" : m.outdated == 4 ? L"Epic's overlay was turned on or off: recompile needed" : L"Its shader cache was deleted: recompile needed";
        color = amber;
    } else if (s.phase == DONE) {
        status = s.errors ? L"Completed with errors" : L"Compiled";
        color = s.errors ? amber : green;
        frac = 1;
        if (!s.message.empty()) status = s.message;
        else if (ignoresCache(m)) { status += L", but this game ignores the cache in DirectX 12"; color = amber; }
        if (isDx9(m) && !busy && !dxvkThere(m)) { status = L"DXVK is not in the game's folder: recompile to put it back"; color = amber; }
    } else if (s.phase == FAILED_) {
        status = s.message;
        color = red;
    } else if (ignoresCache(m)) {
        status = L"This game is known to ignore the cache in DirectX 12";
        color = amber;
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
        text(dc, L"No games yet. Use Game library to find your installed games, or Add game to choose a folder.",
             R(24, TOP, viewW - 48, 152), 13, grey, false, DT_CENTER);
    }
    for (size_t row = 0; row < shown.size(); row++) paintCard(dc, games[shown[row]], (int)row);
    text(dc, L"Experimental build. Close the game before compiling.", R(16, height() - 26 - scrollY, viewW - 32, 18), 11, grey);
    // The toolbar stays put: cards scroll underneath it.
    RECT top = {0, 0, client.right, S(TOP - 4)};
    FillRect(dc, &top, bg);
    DeleteObject(bg);
    auto toolbar = [&](const RECT& u, const wchar_t* label) {
        RECT r = R(u.left, u.top, u.right - u.left, u.bottom - u.top);
        box(dc, r, cardColor, lineColor, 8);
        text(dc, label, r, 13, white, false, DT_CENTER);
    };
    toolbar(addButton, L"+  Add game");
    toolbar(libButton, L"Game library");
    toolbar(againButton, againSays.empty() ? L"Refresh" : againSays.c_str());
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
    if (changed && notOpened(m, 11) && notOpened(m, 12))  // with one of them ready, the card says it if the other is picked
        MessageBoxW(owner, (L"Before compiling " + wstring(m.name) + L", open it at least once, up to its main menu, and close it.\n\n"
                            L"It keeps its shaders packed, and only leaves them where CacheSmith can read them when it starts. DirectX 11 and DirectX 12 are apart: "
                            L"open it in the one you play with.\n\nAfter an update of the game, open it once again and recompile.").c_str(), L"CacheSmith", MB_ICONINFORMATION);
}

static void addGame(HWND owner) {
    BROWSEINFOW bi = {};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"Select the game's folder: any Unreal Engine, Unity or DirectX 9 game, Genshin Impact, Star Rail or Zenless Zone Zero";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_NONEWFOLDERBUTTON;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return;
    wchar_t path[MAX_PATH] = L"";
    SHGetPathFromIDListW(id, path);
    CoTaskMemFree(id);
    int hits = 0;
    wstring picked = path;
    while (!picked.empty() && picked.back() == L'\\') picked.pop_back();
    for (int i = 0; i < 4; i++) {
        wstring dir = gameIn(games[i], picked);
        if (dir.empty()) continue;
        setGame(owner, games[i], dir);
        hits++;
    }
    if (!hits) {
        // The folder itself, one inside it (some games nest theirs), or one above if a deeper one was picked.
        UnrealFound f;
        bool ok = engineIn(picked, f);
        wstring up = picked;
        for (int i = 0; i < 4 && !ok && up.find_last_of(L'\\') != wstring::npos && up.size() > 3; i++) {
            up = up.substr(0, up.find_last_of(L'\\'));
            const wstring rest = picked.substr(up.size() + 1), first = rest.substr(0, rest.find(L'\\')) + L"\\";
            const bool here = knownIn(up, f) || (!i && anyNine(up, f));
            // What was found above has to be of the folder picked, and not another game that is beside it
            ok = here && (!(f.rage || f.any) || f.exe.find(L'\\') == wstring::npos || !_wcsnicmp(f.exe.c_str(), first.c_str(), first.size()));
        }
        std::vector<wstring> inside = subfolders(picked);
        int many = 0;
        for (size_t i = 0; i < inside.size() && !ok && many < 2; i++) { UnrealFound g; if (engineIn(inside[i], g)) { f = g; many++; } }
        if (many > 1) {
            MessageBoxW(owner, L"There are several games in that folder. Choose the folder of one of them, or use Game library.", L"CacheSmith", MB_ICONINFORMATION);
            return;
        }
        Game* g = ok || many == 1 ? unrealGame(f) : nullptr;
        if (g) { setGame(owner, *g, f.dir); return; }
        MessageBoxW(owner, L"No supported game was found in that folder.\n\nChoose the main folder of Cyberpunk 2077, of Enshrouded, of League of Legends or of an Unreal Engine 4 or 5, Unity, RE Engine or DirectX 9 game, or the one that contains "
                           L"GenshinImpact.exe, StarRail.exe or ZenlessZoneZero.exe.", L"CacheSmith", MB_ICONWARNING);
    }
}

// ---------------------------------------------------------------- game library
// Every installed game, under the launcher that installed it. Only read: manifests, registry and the exes' icons.
struct LibEntry { wstring name, dir, exe; int known = -1; UnrealFound f; bool ok = false, have = false; };
struct LibGroup { wstring name, exe; std::vector<LibEntry> list; };

// The text after "key" in a Steam .acf file or an Epic .item file (the next quoted string, with \\ undone).
static std::string quotedAfter(const std::string& t, const std::string& key) {
    size_t at = t.find("\"" + key + "\"");
    if (at == std::string::npos) return "";
    at = t.find('"', at + key.size() + 2);
    if (at == std::string::npos) return "";
    std::string v;
    for (at++; at < t.size() && t[at] != '"'; at++) {
        if (t[at] == '\\' && at + 1 < t.size()) at++;
        v += t[at];
    }
    return v;
}

static wstring steamRoot() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &k) != ERROR_SUCCESS) return L"";
    wstring steam = regString(k, L"SteamPath");
    RegCloseKey(k);
    for (wchar_t& c : steam) if (c == L'/') c = L'\\';
    return steam;
}

// The exe that most likely is the game: the biggest one, first in the folder itself, then one or two levels down.
static wstring mainExe(const wstring& dir) {
    static const wchar_t* skip[] = {L"crash", L"unins", L"redist", L"setup", L"vc_", L"dxsetup", L"easyanticheat", L"eac", L"beservice", L"report",
                                    L"install", L"update", L"helper", L"cefprocess", L"dotnet", L"prereq", L"7za"};
    std::vector<wstring> level = {dir};
    for (int depth = 0; depth < 3 && !level.empty(); depth++) {
        wstring best;
        unsigned long long size = 0;
        std::vector<wstring> next;
        for (const wstring& d : level) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((d + L"\\*.exe").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    wstring n = fd.cFileName;
                    for (wchar_t& c : n) c = towlower(c);
                    bool bad = false;
                    for (const wchar_t* x : skip) bad |= n.find(x) != wstring::npos;
                    const unsigned long long z = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
                    if (!bad && z > size) { size = z; best = d + L"\\" + fd.cFileName; }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            if (depth < 2) for (const wstring& sub : subfolders(d)) next.push_back(sub);
        }
        if (!best.empty()) return best;
        if (next.size() > 400) next.resize(400);
        level.swap(next);
    }
    return L"";
}

// A small icon for a menu: 32-bit, premultiplied alpha. Null if the exe has none.
static HBITMAP menuIcon(const wstring& exe, HICON icon = nullptr) {
    const int n = S(16);
    UINT id = 0;
    if (!icon && (exe.empty() || PrivateExtractIconsW(exe.c_str(), 0, n, n, &icon, &id, 1, 0) != 1 || !icon)) return nullptr;
    ICONINFO ii = {};
    GetIconInfo(icon, &ii);
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), n, -n, 1, 32, BI_RGB};
    std::vector<uint32_t> color((size_t)n * n), mask((size_t)n * n);
    HDC dc = GetDC(nullptr);
    bool ok = ii.hbmColor && GetDIBits(dc, ii.hbmColor, 0, n, color.data(), &bi, DIB_RGB_COLORS) == n;
    if (ii.hbmMask) GetDIBits(dc, ii.hbmMask, 0, n, mask.data(), &bi, DIB_RGB_COLORS);
    bool alpha = false;
    for (uint32_t c : color) alpha |= (c >> 24) != 0;
    void* bits = nullptr;
    HBITMAP out = ok ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    ReleaseDC(nullptr, dc);
    if (out && bits) {
        uint32_t* px = (uint32_t*)bits;
        for (size_t i = 0; i < color.size(); i++) {
            uint32_t c = color[i], a = alpha ? c >> 24 : (mask[i] & 0xFFFFFF) ? 0 : 255;
            uint32_t r = (c >> 16 & 255) * a / 255, g = (c >> 8 & 255) * a / 255, b = (c & 255) * a / 255;
            px[i] = a << 24 | r << 16 | g << 8 | b;
        }
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    DestroyIcon(icon);
    return out;
}

// From the biggest exe, else from the one that draws (PUBG's is deeper than mainExe looks), else Steam's picture.
static HBITMAP entryIcon(const LibEntry& e) {
    HBITMAP b = menuIcon(e.exe);
    if (!b && !e.f.dir.empty()) b = menuIcon(e.f.dir + L"\\" + e.f.exe);
    if (!b) if (HICON picture = steamPicture(e.dir, S(16))) b = menuIcon(L"", picture);
    return b;
}

static wstring engineLabel(const UnrealFound& f) {
    return f.sims ? L"DirectX 11" : f.xna ? L"XNA (DirectX 9)" : f.poe2 ? L"DirectX 12" : f.tank || f.pubg || f.riot || f.nier ? L"DirectX 11" : f.messiah ? L"DirectX 11 and 12" : f.red ? L"REDengine" : f.frost ? L"Frostbite" : f.stingray ? L"Stingray" : f.halo ? L"Slipspace" : f.re ? L"RE Engine" : f.keen ? L"Vulkan" : f.nine ? L"Unreal Engine 3 (DirectX 9)" : f.source ? L"Source (DirectX 9)"
         : f.unity9 ? L"Unity (DirectX 9)" : f.rage ? L"RAGE (DirectX 9)" : f.unity ? L"Unity" : f.major == 4 || f.major == 5 ? L"Unreal Engine " + std::to_wstring(f.major) + L"." + std::to_wstring(f.minor)
         : L"Unreal Engine";
}

// Is it a game the app can compile? The four it knows by name first, then by engine.
static void classify(LibEntry& e, const std::vector<wstring>& known) {
    for (int i = 0; i < 4; i++)
        if (!known[i].empty() && (!_wcsicmp(known[i].c_str(), e.dir.c_str()) || !_wcsnicmp(known[i].c_str(), (e.dir + L"\\").c_str(), e.dir.size() + 1))) {
            e.known = i;
            e.ok = true;
            e.have = added(games[i]);
            e.dir = known[i];
            return;
        }
    UnrealFound f;
    if (!engineIn(e.dir, f)) return;
    if (!_wcsicmp(f.name.c_str(), e.dir.substr(e.dir.find_last_of(L'\\') + 1).c_str()) && !e.name.empty()) f.name = e.name;  // the launcher's name is better than the folder's
    e.f = f;
    e.ok = true;
    for (const Game& m : AllGames()) e.have |= added(m) && !_wcsicmp(m.dir.c_str(), f.dir.c_str());
}

static std::vector<LibGroup> findLibrary() {
    std::vector<wstring> known = findInstalled();
    std::vector<LibGroup> out;
    std::set<wstring> seen;  // folders already listed, in lower case
    auto lower = [](wstring w) { for (wchar_t& c : w) c = towlower(c); return w; };

    // Steam: one appmanifest_<id>.acf for each installed game, in every library.
    LibGroup steam;
    steam.name = L"Steam";
    const wstring root = steamRoot();
    if (!root.empty()) steam.exe = root + L"\\steam.exe";
    for (const wstring& common : steamFolders()) {
        const wstring apps = common.substr(0, common.find_last_of(L'\\'));
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((apps + L"\\appmanifest_*.acf").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::string t = readText(apps + L"\\" + fd.cFileName);
            LibEntry e;
            e.name = wide(quotedAfter(t, "name"));
            const wstring folder = wide(quotedAfter(t, "installdir"));
            if (folder.empty()) continue;
            e.dir = common + L"\\" + folder;
            if (e.name.empty()) e.name = folder;
            if (!exists(e.dir) || e.name.rfind(L"Steamworks", 0) == 0 || e.name.rfind(L"Proton", 0) == 0 || e.name.rfind(L"Steam Linux Runtime", 0) == 0) continue;
            if (!seen.insert(lower(e.dir)).second) continue;
            e.exe = mainExe(e.dir);
            classify(e, known);
            steam.list.push_back(e);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    // Epic: one .item for each installed game (DLC and unfinished installs left out); LauncherInstalled.dat
    // as a backup, for installs whose .item is gone. Folders come from the registry when Epic moved them.
    LibGroup epic;
    epic.name = L"Epic Games";
    {
        wchar_t data[MAX_PATH] = L"", x86[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
        GetEnvironmentVariableW(L"ProgramFiles(x86)", x86, MAX_PATH);
        wstring manifests = wstring(data) + L"\\Epic\\EpicGamesLauncher\\Data\\Manifests";
        HKEY k;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Epic Games\\EpicGamesLauncher", 0, KEY_READ, &k) == ERROR_SUCCESS ||
            RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Epic Games\\EpicGamesLauncher", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            wstring app = regString(k, L"AppDataPath");  // ...\Data\ ; Manifests is inside
            RegCloseKey(k);
            while (!app.empty() && (app.back() == L'\\' || app.back() == L'/')) app.pop_back();
            if (!app.empty() && exists(app + L"\\Manifests")) manifests = app + L"\\Manifests";
        }
        epic.exe = wstring(x86) + L"\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesLauncher.exe";
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"com.epicgames.launcher\\shell\\open\\command", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            wstring cmd = regString(k, L"");
            RegCloseKey(k);
            if (!cmd.empty() && cmd[0] == L'"') cmd = cmd.substr(1, cmd.find(L'"', 1) - 1);
            if (!cmd.empty() && exists(cmd)) epic.exe = cmd;
        }
        auto addEpic = [&](wstring dir, wstring name, wstring launch) {
            for (wchar_t& c : dir) if (c == L'/') c = L'\\';
            while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
            if (dir.empty() || !exists(dir) || !seen.insert(lower(dir)).second) return;
            LibEntry e;
            e.name = name;
            e.dir = dir;
            for (wchar_t& c : launch) if (c == L'/') c = L'\\';
            e.exe = !launch.empty() && exists(dir + L"\\" + launch) ? dir + L"\\" + launch : mainExe(dir);
            const bool unnamed = e.name.empty();
            if (unnamed) e.name = dir.substr(dir.find_last_of(L'\\') + 1);
            classify(e, known);
            if (unnamed && e.ok && !e.f.name.empty()) e.name = e.f.name;
            epic.list.push_back(e);
        };
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((manifests + L"\\*.item").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                std::string t = readText(manifests + L"\\" + fd.cFileName);
                const std::string app = quotedAfter(t, "AppName"), main = quotedAfter(t, "MainGameAppName");
                if (!main.empty() && main != app) continue;                                   // a DLC of another game
                if (t.find("\"bIsIncompleteInstall\": true") != std::string::npos) continue;  // still downloading
                addEpic(wide(quotedAfter(t, "InstallLocation")), wide(quotedAfter(t, "DisplayName")), wide(quotedAfter(t, "LaunchExecutable")));
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        // The new Epic Games Launcher (late 2026) drops the .item files: it keeps a log, one JSON line per install or
        // update, in %LOCALAPPDATA%\com.epicgames.eglv2\installations.jsonl (first line: a header). The last line of each
        // installationId counts; add-ons (parentInstallationId), unfinished installs ("complete": false) and other platforms are left out.
        {
            wchar_t local[MAX_PATH] = L"";
            GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
            if (exists(wstring(local) + L"\\Epic Games\\Launcher\\EpicGamesLauncher.exe") && !exists(epic.exe))
                epic.exe = wstring(local) + L"\\Epic Games\\Launcher\\EpicGamesLauncher.exe";
            const auto value = [](const std::string& s, const char* key) { return jsonValue(s, key); };
            std::map<std::string, std::string> last;  // installationId -> its newest line
            std::vector<std::string> order;
            const std::string log = readText(wstring(local) + L"\\com.epicgames.eglv2\\installations.jsonl");
            for (size_t at = 0; at < log.size();) {
                size_t end = log.find('\n', at);
                if (end == std::string::npos) end = log.size();
                std::string line = log.substr(at, end - at);
                at = end + 1;
                std::string id = value(line, "installationId");
                if (id.empty()) continue;
                if (!last.count(id)) order.push_back(id);
                last[id] = line;
            }
            for (const std::string& id : order) {
                const std::string& line = last[id];
                const std::string parent = value(line, "parentInstallationId");
                if (!parent.empty() && parent != "null") continue;
                if (value(line, "complete") == "false") continue;
                const std::string platform = value(line, "platform");
                if (!platform.empty() && platform != "Windows") continue;
                std::string name = value(line, "title");
                if (name.empty()) name = value(line, "displayName");
                std::string dir = value(line, "dir");  // "dir" on Gabo's PC (Dec 2026); "home" in other reports
                if (dir.empty()) dir = value(line, "home");
                addEpic(wide(dir), wide(name), wide(value(line, "launchExecutable")));
            }
        }
        const std::string all = readText(wstring(data) + L"\\Epic\\UnrealEngineLauncher\\LauncherInstalled.dat");
        for (size_t at = 0; (at = all.find("\"InstallLocation\"", at)) != std::string::npos; at += 17)
            addEpic(wide(quotedAfter(all.substr(at), "InstallLocation")), L"", L"");
    }

    // HoYoPlay: every game it has installed (from its registry records), and the ones the app knows by name.
    LibGroup hoyo;
    hoyo.name = L"HoYoPlay";
    {
        wchar_t pf[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
        for (const wchar_t* x : {L"\\HoYoPlay\\launcher.exe", L"\\HoYoPlay\\HYP.exe"})
            if (hoyo.exe.empty() && exists(wstring(pf) + x)) hoyo.exe = wstring(pf) + x;
    }
    for (int i = 0; i < 4; i++) {
        if (known[i].empty()) continue;
        bool listed = false;
        for (LibGroup* g : {&steam, &epic}) for (const LibEntry& e : g->list) listed |= e.known == i;
        if (listed || !seen.insert(lower(known[i])).second) continue;
        LibEntry e;
        e.name = games[i].name;
        e.dir = known[i];
        e.exe = known[i] + L"\\" + games[i].exe;
        e.known = i;
        e.ok = true;
        e.have = added(games[i]);
        hoyo.list.push_back(e);
    }
    for (const wstring& dir : launcherFolders()) {
        if (!exists(dir) || !seen.insert(lower(dir)).second) continue;
        LibEntry e;
        e.dir = dir;
        e.name = dir.substr(dir.find_last_of(L'\\') + 1);
        e.exe = mainExe(dir);
        classify(e, known);
        if (e.known >= 0) continue;  // one of the four, already above
        if (e.ok && !e.f.name.empty()) e.name = e.f.name;
        hoyo.list.push_back(e);
    }

    // Silver Palace's own launcher: %APPDATA%\\SilverPalaceLauncherGlobal\\game_install_binding.conf.dat, one JSON line with
    // "SilverPalacerPath" (and a checksum below). Other regions may have another end to the launcher's name.
    LibGroup silver;
    silver.name = L"Silver Palace Launcher";
    {
        wchar_t roaming[MAX_PATH] = L"", pf[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"APPDATA", roaming, MAX_PATH);
        GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((wstring(roaming) + L"\\SilverPalaceLauncher*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                wstring dir = wide(quotedAfter(readText(wstring(roaming) + L"\\" + fd.cFileName + L"\\game_install_binding.conf.dat"), "SilverPalacerPath"));
                for (wchar_t& c : dir) if (c == L'/') c = L'\\';
                while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
                if (dir.empty() || !exists(dir) || !seen.insert(lower(dir)).second) continue;
                const wstring launcher = wstring(pf) + L"\\" + fd.cFileName + L"\\Launcher.exe";
                if (silver.exe.empty() && exists(launcher)) silver.exe = launcher;
                LibEntry e;
                e.dir = dir;
                e.name = L"Silver Palace";
                e.exe = mainExe(dir);
                classify(e, known);
                silver.list.push_back(e);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    // Riot Client: %ProgramData%\\Riot Games\\Metadata\\<game>\\<game>.product_settings.yaml says where each game is; and as a
    // backup, "associated_client" in RiotClientInstalls.json, whose names are the folders. Nothing of the account is read.
    LibGroup riots;
    riots.name = L"Riot Client";
    {
        wchar_t data[MAX_PATH] = L"";
        GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
        const wstring base = wstring(data) + L"\\Riot Games";
        const std::string installs = readText(base + L"\\RiotClientInstalls.json");
        auto path = [](const std::string& t) {
            wstring w = wide(t);
            for (wchar_t& c : w) if (c == L'/') c = L'\\';
            while (!w.empty() && w.back() == L'\\') w.pop_back();
            return w;
        };
        for (const char* key : {"rc_live", "rc_default"}) if (riots.exe.empty()) riots.exe = path(jsonValue(installs, key));
        auto addRiot = [&](const wstring& dir, wstring name) {
            if (dir.empty() || !exists(dir) || !seen.insert(lower(dir)).second) return;
            LibEntry e;
            e.dir = dir;
            e.name = name.empty() ? dir.substr(dir.find_last_of(L'\\') + 1) : name;
            e.exe = mainExe(dir);
            classify(e, known);
            riots.list.push_back(e);
        };
        auto setting = [](const std::string& t, const std::string& key) {  // key: "value", at the beginning of a line
            const std::string all = "\n" + t;
            size_t at = all.find("\n" + key + ":");
            if (at == std::string::npos) return std::string();
            at += key.size() + 2;
            std::string v = all.substr(at, all.find_first_of("\r\n", at) - at);
            while (!v.empty() && (v[0] == ' ' || v[0] == '"')) v.erase(0, 1);
            while (!v.empty() && (v.back() == ' ' || v.back() == '"')) v.pop_back();
            return v;
        };
        for (const wstring& product : subfolders(base + L"\\Metadata")) {
            const std::string t = readText(product + L"\\" + product.substr(product.find_last_of(L'\\') + 1) + L".product_settings.yaml");
            wstring name = wide(setting(t, "shortcut_name"));
            if (name.size() > 4 && !_wcsicmp(name.c_str() + name.size() - 4, L".lnk")) name.resize(name.size() - 4); else name.clear();
            addRiot(path(setting(t, "product_install_full_path")), name);
        }
        size_t at = installs.find("\"associated_client\"");
        if (at != std::string::npos && (at = installs.find('{', at)) != std::string::npos)
            for (const size_t end = std::min(installs.find('}', at), installs.size()); at < end;) {
                const size_t a = installs.find('"', at), b = a < end ? installs.find('"', a + 1) : end, c = b < end ? installs.find('"', b + 1) : end, d = c < end ? installs.find('"', c + 1) : end;
                if (d >= end) break;
                addRiot(path(installs.substr(a + 1, b - a - 1)), L"");
                at = d + 1;
            }
    }

    // Games the person added from other folders.
    LibGroup other;
    other.name = L"Other folders";
    for (const Game& m : AllGames()) {
        if (!added(m)) continue;
        bool listed = false;
        for (LibGroup* g : {&steam, &epic, &hoyo, &silver, &riots}) for (const LibEntry& e : g->list) listed |= e.have && (e.known >= 0 ? &games[e.known] == &m : !_wcsicmp(e.f.dir.c_str(), m.dir.c_str()));
        if (listed) continue;
        LibEntry e;
        e.name = m.name;
        e.dir = m.dir;
        e.exe = exists(m.dir + L"\\" + m.exe) ? m.dir + L"\\" + m.exe : mainExe(m.dir);
        e.ok = e.have = true;
        other.list.push_back(e);
    }

    for (LibGroup* g : {&steam, &epic, &hoyo, &silver, &riots, &other}) {
        if (g->list.empty()) continue;
        std::sort(g->list.begin(), g->list.end(), [&](const LibEntry& a, const LibEntry& b) { return lower(a.name) < lower(b.name); });
        out.push_back(std::move(*g));
    }
    return out;
}

static void openLibrary(HWND owner) {
    HCURSOR wait = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    std::vector<LibGroup> groups = findLibrary();
    SetCursor(wait);
    HMENU menu = CreatePopupMenu();
    std::vector<HBITMAP> icons;
    std::vector<const LibEntry*> picks;  // by menu id - 1000
    auto withIcon = [&](UINT id, HBITMAP picture, bool header) {
        MENUITEMINFOW mi = {sizeof mi};
        mi.fMask = MIIM_BITMAP | (header ? MIIM_STATE : 0);
        mi.hbmpItem = picture;
        mi.fState = MFS_DEFAULT;  // bold: the launcher's name
        if (mi.hbmpItem) icons.push_back(mi.hbmpItem);
        if (mi.hbmpItem || header) SetMenuItemInfoW(menu, id, FALSE, &mi);
    };
    auto escape = [](const wstring& w) { wstring o; for (wchar_t c : w) o += c == L'&' ? L"&&" : wstring(1, c); return o; };
    int fresh = 0;
    UINT header = 900;
    for (const LibGroup& g : groups) {
        if (header != 900) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, header, escape(g.name).c_str());
        withIcon(header, exists(g.exe) ? menuIcon(g.exe) : nullptr, true);
        header++;
        for (const LibEntry& e : g.list) {
            wstring label = L"      " + escape(e.name);
            if (!e.ok) label += L"   -   not supported";
            else if (e.known >= 0) label += e.known < 3 ? L"   -   Unity (HoYoverse)" : L"   -   Unreal Engine 4";
            else if (!e.f.dir.empty()) label += L"   -   " + engineLabel(e.f);
            if (e.have) label += L"   (added)";
            else if (e.ok) fresh++;
            const UINT id = 1000 + (UINT)picks.size();
            picks.push_back(&e);
            AppendMenuW(menu, MF_STRING | (e.ok && !e.have ? 0 : MF_GRAYED), id, label.c_str());
            withIcon(id, entryIcon(e), false);
        }
    }
    if (groups.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 1, L"No installed games found");
    if (fresh > 1) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 100, L"Add all");
    }
    POINT p = {S(libButton.left), S(libButton.bottom)};
    ClientToScreen(owner, &p);
    int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
    for (HBITMAP b : icons) DeleteObject(b);
    for (size_t i = 0; i < picks.size(); i++) {
        const LibEntry& e = *picks[i];
        if ((pick != (int)(1000 + i) && pick != 100) || !e.ok || e.have) continue;
        if (e.known >= 0) { if (!added(games[e.known])) setGame(owner, games[e.known], e.dir); }
        else if (Game* g = unrealGame(e.f)) if (!added(*g)) setGame(owner, *g, e.f.dir);
    }
}

static void apiMenu(HWND owner, Game& m, int row) {
    if (isFortnite(m)) {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING | (busy ? MF_GRAYED : 0) | (m.mode == 0 ? MF_CHECKED : 0), 1, L"Normal   (experimental)");
        AppendMenuW(menu, MF_STRING | (busy ? MF_GRAYED : 0) | (m.mode == 1 ? MF_CHECKED : 0), 2, L"Performance");
        RECT r = apiRect(row);
        POINT p = {r.left, r.bottom};
        ClientToScreen(owner, &p);
        int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
        DestroyMenu(menu);
        if (pick && !busy && m.mode != pick - 1) setMode(m, pick - 1);
        return;
    }
    HMENU menu = CreatePopupMenu();
    UINT off = busy || m.blocked ? MF_GRAYED : 0;
    if (isDx9(m)) AppendMenuW(menu, MF_STRING | MF_CHECKED, 4, L"DirectX 9, on DXVK (Vulkan)");
    if (isKeen(m) || isDx9(m)) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 1, L"DirectX 11");
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 2, L"DirectX 12");
    } else if (m.paks) {
        AppendMenuW(menu, MF_STRING | (only12(m) ? MF_GRAYED : off) | (m.api == 11 ? MF_CHECKED : 0), 1, L"DirectX 11");
        AppendMenuW(menu, MF_STRING | (only11(m) ? MF_GRAYED : off) | (m.api != 11 ? MF_CHECKED : 0), 2, L"DirectX 12");
    }
    else {
        bool unity = plainUnity(m);
        AppendMenuW(menu, MF_STRING | (unity ? off : 0) | (m.api == 12 ? 0 : MF_CHECKED), 1, L"DirectX 11");
        AppendMenuW(menu, MF_STRING | (unity ? off | (m.api == 12 ? MF_CHECKED : 0) : MF_GRAYED), 2, unity ? L"DirectX 12" : L"DirectX 12   (soon)");
    }
    if (!isDx9(m)) AppendMenuW(menu, MF_STRING | (isKeen(m) ? MF_CHECKED : MF_GRAYED), 3, isKeen(m) ? L"Vulkan" : L"Vulkan   (soon)");
    RECT r = apiRect(row);
    POINT p = {r.left, r.bottom};
    ClientToScreen(owner, &p);
    int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
    int api = pick == 1 ? 11 : 12;
    if (plainUnity(m) && api == 11) api = 0;
    if ((m.paks || plainUnity(m)) && (pick == 1 || pick == 2) && !busy && m.api != api) setApi(m, api);
}


static void gameMenu(HWND owner, Game& m, int row) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Open game folder");
    wstring results = exeDir() + L"\\work\\" + m.id;
    // The releases keep the menu short; analysing, learning, recording and the other tools are for testing in CacheSmith.
    if (m.paks) AppendMenuW(menu, MF_STRING | (exists(statePath(m)) && !busy && added(m) ? 0 : MF_GRAYED), 8, L"Check after playing");
    if (isFortnite(m)) AppendMenuW(menu, MF_STRING | (busy || !added(m) ? MF_GRAYED : 0), 17, L"AES keys...");  // new ones come out all the time
    if (false) {
        UINT off = busy || !added(m) || m.blocked ? MF_GRAYED : 0;
        AppendMenuW(menu, MF_STRING | off, 4, L"Analyze only");
        UINT off12 = m.api == 11 ? MF_GRAYED : off, record = isFortnite(m) || isPoe2(m) || isMessiah(m) ? MF_GRAYED : off12;  // the recorder is a d3d12.dll, and never for Fortnite: it has anti-cheat
        if (m.engine && !isPoe2(m) && !ownList(m) && !isRe(m) && !isKeen(m) && !isOwn11(m) && !isDx9(m)) AppendMenuW(menu, MF_STRING | off12 | (exists(listOnlyPath(m)) ? MF_CHECKED : 0), 14, L"Only the game's own list (small cache)");
        if (isFortnite(m)) AppendMenuW(menu, MF_STRING | off, 17, L"AES keys...");
        if (isFortnite(m)) AppendMenuW(menu, MF_STRING | (busy ? MF_GRAYED : 0) | (exists(noSearchPath(m)) ? 0 : MF_CHECKED), 18, L"Search every file for shaders (experimental)");
        if (hasOlder(m)) AppendMenuW(menu, MF_STRING | off12 | (exists(olderPath(m)) ? MF_CHECKED : 0), 16, L"Compile everything, older versions too (much slower)");
        if ((!ownList(m) || isFrost(m)) && exists(results + L"\\rays.bin")) AppendMenuW(menu, MF_STRING | off12 | (exists(noRaysPath(m)) ? 0 : MF_CHECKED), 13, L"Compile ray tracing too");
        if (added(m) && isRecorder(recorderPath(m))) AppendMenuW(menu, MF_STRING | off, 5, L"Remove recorder");  // only to take away one put there by CacheSmith
        if ((!isPoe2(m) && !ownList(m) && !isRe(m) && !isKeen(m) && !isDx9(m)) || isHalo(m)) AppendMenuW(menu, MF_STRING | off12, 7, L"Check cache match...");
        AppendMenuW(menu, MF_STRING | (exists(statePath(m)) ? off : MF_GRAYED), 8, L"Check after playing");
        if (!isPoe2(m) && !ownList(m) && !isKeen(m) && !isDx9(m)) AppendMenuW(menu, MF_STRING | (exists(statePath(m)) || isRe(m) ? off12 : MF_GRAYED), 9, L"Learn from the game's cache...");
        if (m.engine && !isPoe2(m) && !ownList(m) && !isKeen(m) && !isOwn11(m) && !isDx9(m) && unreal::raysKnown(rulesOf(m)) && !only11(m)) AppendMenuW(menu, MF_STRING | (exists(statePath(m)) ? off12 : MF_GRAYED), 15, L"Learn its ray tracing...");
    }
    const bool on9 = isDx9(m) && added(m) && dxvkIn(m) == OURS;
    if (isDx9(m)) {
        AppendMenuW(menu, MF_STRING | (on9 && !busy ? 0 : MF_GRAYED), 11, L"Remove DXVK (back to DirectX 9)");
        AppendMenuW(menu, MF_STRING | (added(m) && !busy ? 0 : MF_GRAYED), 12, L"Delete its shader cache...");
    }
    if (!m.paks) AppendMenuW(menu, MF_STRING | (!busy && added(m) && exists(statePath(m)) ? 0 : MF_GRAYED), 8, L"Check after playing");
    if (readsDxCache(m)) AppendMenuW(menu, MF_STRING | (added(m) && !busy ? 0 : MF_GRAYED), 12, L"Delete its shader cache...");  // not Vulkan (Keen) nor DXVK
    if (plainUnity(m) && added(m) && isRecorder(recorderPath(m))) AppendMenuW(menu, MF_STRING | (busy ? MF_GRAYED : 0), 5, L"Remove recorder");  // only to take away one put there by CacheSmith
    if (isSims(m)) AppendMenuW(menu, MF_STRING | (busy || !added(m) ? MF_GRAYED : 0), 5, added(m) && isRecorder(recorderPath(m)) ? L"Remove recorder" : L"Install recorder (DirectX 11)...");
    if (plainUnity(m)) AppendMenuW(menu, MF_STRING | (exists(results + L"\\shaders.txt") ? 0 : MF_GRAYED), 3, L"Open report folder");
    if (m.paks) AppendMenuW(menu, MF_STRING | (exists(results + L"\\plan.txt") ? 0 : MF_GRAYED), 3, L"Open plan folder");
    AppendMenuW(menu, MF_STRING | (busy && &m == cur ? MF_GRAYED : 0), 2, L"Remove from this app");
    RECT r = menuRect(row);
    POINT p = {r.left, r.bottom};
    ClientToScreen(owner, &p);
    int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, owner, nullptr);
    DestroyMenu(menu);
    if (pick == 1) ShellExecuteW(owner, L"open", m.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (pick == 3) ShellExecuteW(owner, L"open", results.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (pick == 4) startJob(m, ANALYZE);
    if (pick == 5) toggleRecorder(owner, m);
    if (pick == 6) startJob(m, COMPARE);
    if (pick == 8) startJob(m, PLAYED);
    if (pick == 9 && MessageBoxW(owner, L"For games that compile again many shaders that CacheSmith had already compiled. It finds out how the game describes them, "
                                        L"by trying variations and looking at which ones the game left in NVIDIA's cache.\n\n"
                                        L"It needs the cache as it was left after compiling here and playing. Do not clean it before this.\n\n"
                                        L"It takes a few minutes. Start?", L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES) startJob(m, LEARN);
    if (pick == 15 && MessageBoxW(owner, L"Finds out how the game asks for its ray tracing shaders, from what it left in NVIDIA's cache.\n\n"
                                         L"It needs the cache as it was left after compiling here and playing with ray tracing on. Do not clean it before this, and close the game.\n\n"
                                         L"It may take about 15 minutes. Start?", L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES) startJob(m, LEARNRAYS);
    if (pick == 7 && MessageBoxW(owner, L"Checks whether the game would use what CacheSmith compiles. It needs a cache filled by the game alone:\n\n"
                                        L"1. Clean NVIDIA's cache.\n2. Play for about 10 minutes, then close the game.\n3. Run this check, before compiling.\n\n"
                                        L"Clean the cache again before repeating it. Have you done this?", L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES) startJob(m, CHECK);
    if (pick == 12 && !busy) clearCache(owner, m);
    if (pick == 17 && !busy) askRing(m);
    if (pick == 18 && !DeleteFileW(noSearchPath(m).c_str())) if (FILE* f = _wfopen(noSearchPath(m).c_str(), L"wb")) fclose(f);
    if (pick == 14 && !DeleteFileW(listOnlyPath(m).c_str())) if (FILE* f = _wfopen(listOnlyPath(m).c_str(), L"wb")) fclose(f);
    if (pick == 16 && !DeleteFileW(olderPath(m).c_str())) if (FILE* f = _wfopen(olderPath(m).c_str(), L"wb")) fclose(f);
    if (pick == 13 && !DeleteFileW(noRaysPath(m).c_str())) if (FILE* f = _wfopen(noRaysPath(m).c_str(), L"wb")) fclose(f);
    if (pick == 11 || (pick == 2 && on9 && MessageBoxW(owner, L"DXVK is in this game's folder. Remove it too? The game would go back to DirectX 9.", L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES)) {
        if (gameRunning(m)) { MessageBoxW(owner, (L"Close " + wstring(m.name) + L" first.").c_str(), L"CacheSmith", MB_ICONWARNING); return; }
        if (!removeDxvk(m)) { MessageBoxW(owner, L"DXVK could not be removed from the game's folder.", L"CacheSmith", MB_ICONWARNING); return; }
        if (pick == 11) MessageBoxW(owner, L"DXVK removed. The game uses DirectX 9 again.", L"CacheSmith", MB_ICONINFORMATION);
    }
    if (pick == 2) {  // forgets the folder only; nothing is deleted
        m.dir.clear();
        saveGames();
        fit(owner);
    }
}

// The Refresh button: whether the games are still there, were updated, or lost their shader cache.
static void refreshAll() {
    if (!busy) refreshCaches();
    checkUpdates(true);
    unsigned old = 0, gone = 0;
    for (Game& m : AllGames()) {
        if (m.dir.empty()) continue;
        gone += !added(m);
        old += added(m) && m.outdated != 0;
    }
    againSays = old || gone ? (old ? std::to_wstring(old) + L" to recompile" : wstring()) + (old && gone ? L", " : L"") + (gone ? std::to_wstring(gone) + L" not found" : wstring()) : wstring(L"All up to date");
    againSince = GetTickCount();
}

// ---- next to the clock
// Closing the window leaves the app there, so that a compile goes on. It ends with Exit in the menu of its icon.
static const UINT WM_TRAY = WM_APP + 3, WM_SHOW = WM_APP + 4;
static UINT taskbarAgain = 0;  // what Windows says when Explorer starts again: the icon has to be put back
static bool inTray = false;
static NOTIFYICONDATAW trayData(HWND h) {
    NOTIFYICONDATAW d = {};
    d.cbSize = sizeof d;
    d.hWnd = h;
    d.uID = 1;
    d.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    d.uCallbackMessage = WM_TRAY;
    d.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (!d.hIcon) d.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    return d;
}
static wstring traySays() {  // under the pointer
    if (!busy || !cur) return APP_TITLE;
    State s;
    update([&] { s = cur->st; });
    wstring t = wstring(cur->name).substr(0, 60);
    if (s.phase == COMPILING && s.total) return t + (s.rays ? L": compiling ray tracing, " : L": compiling, ") + std::to_wstring((unsigned)(100.0 * std::min(s.step, s.total) / s.total)) + L"%";
    return t + L": working";
}
static void trayBalloon(HWND h, const wstring& title, const wstring& words) {
    NOTIFYICONDATAW d = trayData(h);
    d.uFlags = NIF_INFO;
    d.dwInfoFlags = NIIF_NONE;
    wcsncpy(d.szInfoTitle, title.c_str(), 63);
    wcsncpy(d.szInfo, words.c_str(), 255);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}
static bool toTray(HWND h) {
    NOTIFYICONDATAW d = trayData(h);
    wcsncpy(d.szTip, traySays().c_str(), 127);
    if (!Shell_NotifyIconW(NIM_ADD, &d) && !Shell_NotifyIconW(NIM_MODIFY, &d)) return false;  // no such place: close as always
    inTray = true;
    return true;
}
static void fromTray(HWND h) {
    if (inTray) { NOTIFYICONDATAW d = trayData(h); Shell_NotifyIconW(NIM_DELETE, &d); inTray = false; }
    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(h);
}
static void leave(HWND h) {
    if (busy && MessageBoxW(IsWindowVisible(h) ? h : nullptr, L"CacheSmith is still working. If you exit now, it stops there.\n\nExit anyway?", L"CacheSmith", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) return;
    if (inTray) { NOTIFYICONDATAW d = trayData(h); Shell_NotifyIconW(NIM_DELETE, &d); inTray = false; }
    DestroyWindow(h);
}
static void trayTick(HWND h) {
    static bool worked = false;
    static wstring shown;
    if (inTray) {
        const wstring now = traySays();
        if (now != shown) {
            NOTIFYICONDATAW d = trayData(h);
            wcsncpy(d.szTip, now.c_str(), 127);
            Shell_NotifyIconW(NIM_MODIFY, &d);
            shown = now;
        }
        if (worked && !busy && cur) {
            State s;
            update([&] { s = cur->st; });
            trayBalloon(h, cur->name, s.phase == DONE ? s.message.empty() ? wstring(L"Compiled") : s.message : s.message.empty() ? wstring(L"Finished") : s.message);
        }
    } else shown.clear();
    // What was counted before the job, or while a question was open, is no longer true.
    if (worked && !busy) { refreshCaches(); checkUpdates(true); }
    worked = busy;
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (taskbarAgain && m == taskbarAgain) { if (inTray) toTray(h); return 0; }
    switch (m) {
    case WM_TIMER:
        trayTick(h);
        if (!againSays.empty() && GetTickCount() - againSince > 4000) againSays.clear();
        if (!IsWindowVisible(h) || IsIconic(h)) return 0;
        checkUpdates();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE && !HIWORD(w)) {
            static DWORD last = 0;
            if (!last || GetTickCount() - last > 5000) { if (!busy) refreshCaches(); checkUpdates(true); last = GetTickCount(); }
        }
        break;
    case WM_CLOSE: {
        if (!toTray(h)) { leave(h); return 0; }
        ShowWindow(h, SW_HIDE);
        const wstring told = dataDir() + L"\\tray_told.txt";
        if (!exists(told)) {  // only the first time
            trayBalloon(h, APP_TITLE, L"Still here, next to the clock. Right-click its icon and choose Exit to close it.");
            if (FILE* f = _wfopen(told.c_str(), L"wb")) fclose(f);
        }
        return 0;
    }
    case WM_SHOW: fromTray(h); return 0;
    case WM_TRAY:
        if (LOWORD(l) == WM_LBUTTONUP) fromTray(h);
        else if (LOWORD(l) == WM_RBUTTONUP) {
            if (!IsWindowEnabled(h)) { fromTray(h); return 0; }  // a question is waiting for an answer
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 1, L"Open");
            AppendMenuW(menu, MF_STRING, 2, L"Exit");
            POINT p;
            GetCursorPos(&p);
            SetForegroundWindow(h);  // so that the menu goes away when clicking elsewhere
            const int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
            PostMessageW(h, WM_NULL, 0, 0);
            DestroyMenu(menu);
            if (pick == 1) fromTray(h);
            if (pick == 2) leave(h);
        }
        return 0;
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
        RECT add = R(addButton.left, addButton.top, 120, 34), lib = R(libButton.left, libButton.top, 140, 34), again = R(againButton.left, againButton.top, 160, 34);
        if (PtInRect(&add, p)) addGame(h);
        else if (PtInRect(&lib, p)) openLibrary(h);
        else if (PtInRect(&again, p)) refreshAll();
        else if (p.y >= S(TOP - 4)) {  // nothing under the toolbar is clickable
            std::vector<int> shown = visibleGames();
            for (size_t row = 0; row < shown.size(); row++) {
                Game& game = games[shown[row]];
                RECT b = buttonRect((int)row), dots = menuRect((int)row), api = apiRect((int)row);
                if (PtInRect(&dots, p)) gameMenu(h, game, (int)row);
                else if (PtInRect(&api, p)) apiMenu(h, game, (int)row);
                else if (PtInRect(&b, p)) {
                    if (busy && &game == cur) cancel = true;
                    else if (!busy && added(game) && !game.blocked) startJob(game, COMPILE);
                } else continue;
                break;
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_CHOOSE: choose(h, *(Choice*)l); return 0;
    case WM_OFFER:
        if ((unsigned)l == OVERLAY) {
            if (w >= (WPARAM)GAMES) return 0;
            Game& m = games[w];
            const wstring why = wstring(m.name) + L" did not use what CacheSmith compiled. The overlay of Epic Online Services is on, and it may be why: with it, the game asks for its shaders in another way.\n\n";
            if (!busy && added(m) && !overlayGame(m)) {  // compiled as without it
                if (MessageBoxW(h, (why + L"CacheSmith can compile them that way. Close the game first.\n\nRecompile now for the game with the overlay?").c_str(), L"CacheSmith", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
                worker12::Spec s = savedMatch(m);
                s.first |= 2048;
                bool saved = false;
                if (FILE* f = _wfopen(matchPath(m).c_str(), L"wb")) { saved = fputs(s.text().c_str(), f) >= 0; saved = !fclose(f) && saved; }
                if (saved) startJob(m, COMPILE);
                return 0;
            }
            MessageBoxW(h, (why + L"To try without it, close the game and run this in PowerShell:\n\nRename-ItemProperty \"HKCU:\\SOFTWARE\\Epic Games\\EOS\" OverlayPath OverlayPath_off\n\n"
                            L"To turn it on again:\n\nRename-ItemProperty \"HKCU:\\SOFTWARE\\Epic Games\\EOS\" OverlayPath_off OverlayPath\n\n"
                            L"It affects every game that uses that overlay. Recompile afterwards. (Ctrl+C copies this text.)").c_str(),
                        L"CacheSmith", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        if (false &&
            MessageBoxW(h, (wstring(games[w].name) + L" compiled " + std::to_wstring((unsigned)l) + L" shaders, because it asks for them in another way than CacheSmith did.\n\n"
                            L"CacheSmith can find out how, by trying variations against NVIDIA's cache. It takes a few minutes; afterwards you clean the cache and recompile once.\n\nStart now?").c_str(),
                        L"CacheSmith", MB_YESNO | MB_ICONQUESTION) == IDYES) startJob(games[w], LEARN);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    _setmaxstdio(8192);  // each thread opens the game's files on its own, and some games have hundreds
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 4 && !wcscmp(argv[1], L"--frames")) return stutter::run(argv[2], argv[3]);  // as administrator
    if (argc >= 5 && !wcscmp(argv[1], L"--replay11")) {  // --replay11 <recording> <levels> <pack> [<pack>...]
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        std::vector<std::wstring> packs;
        for (int i = 4; i < argc; i++) packs.push_back(argv[i]);
        return worker::replay(packs, argv[2], _wtoi(argv[3]));
    }
    if (argc >= 3 && (!wcscmp(argv[1], L"--warm") || !wcscmp(argv[1], L"--warm12") || !wcscmp(argv[1], L"--rays12") || !wcscmp(argv[1], L"--unrealrays12")) && GetEnvironmentVariableW(L"SHADERWARM_WINDOWS_CACHE", nullptr, 0)) d3ds::doNotWait();
    if (argc >= 4 && !wcscmp(argv[1], L"--warm")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        return worker::run(argv[2], (unsigned)_wtoi(argv[3]), argc > 4, argc > 4 && !wcscmp(argv[4], L"unity") ? 1 : argc > 4 && !wcscmp(argv[4], L"all") ? 2 : argc > 4 && !wcsncmp(argv[4], L"level=", 6) ? (int)wcstoul(argv[4] + 6, nullptr, 16) : 0);
    }
    if (argc >= 5 && !wcscmp(argv[1], L"--keen")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        return workervk::run(argv[2], argv[3], (unsigned)_wtoi(argv[4]), argc > 5);
    }
    if (argc >= 3 && !wcscmp(argv[1], L"--rays12")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        return redrays::run(argv[2]);
    }
    if (argc >= 4 && !wcscmp(argv[1], L"--unrealrays12")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        worker12::Spec spec;  // the same settings as the rest: reports of Aftermath also change these
        const bool given = argc > 4 && spec.parse(std::string(argv[4], argv[4] + wcslen(argv[4])).c_str());
        unrealrays::Match match;
        const bool learned = argc > 5 && match.parse(std::string(argv[5], argv[5] + wcslen(argv[5])).c_str());
        { worker12::Job job; if (job.open(argv[2]) && job.rules == frostbite::OURS) return frostrays::run(argv[2], (unsigned)_wtoi(argv[3])); }
        return unrealrays::run(argv[2], (unsigned)_wtoi(argv[3]), given ? &spec : nullptr, nullptr, learned ? &match : nullptr);
    }
    if (argc >= 6 && !wcscmp(argv[1], L"--tryrays12")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        worker12::Spec spec;
        unrealrays::Match match;
        if (!spec.parse(std::string(argv[3], argv[3] + wcslen(argv[3])).c_str()) || !match.parse(std::string(argv[4], argv[4] + wcslen(argv[4])).c_str())) return 2;
        return unrealrays::attempt(argv[2], spec, match, (unsigned)_wtoi(argv[5]));
    }
    if (argc >= 4 && !wcscmp(argv[1], L"--index-of")) return worker12::index(argv[2], nullptr, argv[3]);
    if (argc >= 3 && !wcscmp(argv[1], L"--index12")) return worker12::index(argv[2], argc > 3 ? argv[3] : nullptr);
    if (argc >= 5 && !wcscmp(argv[1], L"--why12")) {
        worker12::Spec spec;
        if (!spec.parse(std::string(argv[3], argv[3] + wcslen(argv[3])).c_str())) return 2;
        return worker12::why(argv[2], spec, _wtoi(argv[4]) != 0);
    }
    if (argc >= 4 && !wcscmp(argv[1], L"--try12")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        worker12::Spec spec;
        if (!spec.parse(std::string(argv[3], argv[3] + wcslen(argv[3])).c_str())) return 2;
        return worker12::attempt(argv[2], spec, argc > 4 ? _wtoi(argv[4]) : -1);
    }
    if (argc >= 6 && !wcscmp(argv[1], L"--find12")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        worker12::Spec spec;
        if (!spec.parse(std::string(argv[3], argv[3] + wcslen(argv[3])).c_str())) return 2;
        return worker12::find(argv[2], spec, (unsigned)_wtoi(argv[4]), _wtoi(argv[5]) != 0);
    }
    if (argc >= 4 && (!wcscmp(argv[1], L"--warm12") || !wcscmp(argv[1], L"--compare12"))) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        worker12::Spec spec;
        if (argc > 4 && !spec.parse(std::string(argv[4], argv[4] + wcslen(argv[4])).c_str())) return 2;
        if (!wcscmp(argv[1], L"--compare12")) return worker12::compare(argv[2], argv[3], spec);
        return worker12::run(argv[2], (unsigned)_wtoi(argv[3]), spec, argc > 5 && !wcscmp(argv[5], L"again"));
    }
    // Already open, perhaps next to the clock: show that one. A copy in another folder is another app.
    struct Look { wstring self; HWND found; } look = {{}, nullptr};
    {
        wchar_t self[32768];
        GetModuleFileNameW(nullptr, self, 32768);
        look.self = self;
        EnumWindows([](HWND x, LPARAM p) -> BOOL {
            Look& k = *(Look*)p;
            wchar_t name[64] = L"", path[32768];
            GetClassNameW(x, name, 64);
            if (wcscmp(name, L"CacheSmith")) return TRUE;
            DWORD id = 0, n = 32768;
            GetWindowThreadProcessId(x, &id);
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
            if (h && QueryFullProcessImageNameW(h, 0, path, &n) && !_wcsicmp(path, k.self.c_str())) k.found = x;
            if (h) CloseHandle(h);
            if (k.found) AllowSetForegroundWindow(id);
            return !k.found;
        }, (LPARAM)&look);
    }
    if (look.found) { PostMessageW(look.found, WM_SHOW, 0, 0); return 0; }
    taskbarAgain = RegisterWindowMessageW(L"TaskbarCreated");
    InitializeCriticalSection(&lock);
    SetProcessDPIAware();
    HDC screen = GetDC(nullptr);
    dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);

    CoInitialize(nullptr);
    loadGames();
    for (Game& m : AllGames())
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
    window = CreateWindowW(wc.lpszClassName, APP_TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    RECT area, placed;  // never start taller than the screen; the rest is reached by scrolling
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    GetWindowRect(window, &placed);
    if (placed.bottom - placed.top > area.bottom - area.top)
        SetWindowPos(window, nullptr, placed.left, area.top, placed.right - placed.left, area.bottom - area.top,
                     SWP_NOZORDER);
    // Dark menus and title bar, like the rest of the window. uxtheme's functions for it have no names, only numbers
    // (Windows 10 1903 and later); where they are missing, the menus stay light.
    if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        typedef int(WINAPI * Mode)(int);
        typedef bool(WINAPI * Allow)(HWND, bool);
        typedef void(WINAPI * Flush)();
        if (auto mode = (Mode)GetProcAddress(ux, MAKEINTRESOURCEA(135))) mode(2);  // SetPreferredAppMode(ForceDark)
        if (auto allow = (Allow)GetProcAddress(ux, MAKEINTRESOURCEA(133))) allow(window, true);
        if (auto flush = (Flush)GetProcAddress(ux, MAKEINTRESOURCEA(136))) flush();  // FlushMenuThemes
    }
    if (HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        typedef HRESULT(WINAPI * Set)(HWND, DWORD, LPCVOID, DWORD);
        BOOL dark = TRUE;
        if (auto set = (Set)GetProcAddress(dwm, "DwmSetWindowAttribute"))
            if (FAILED(set(window, 20, &dark, sizeof dark))) set(window, 19, &dark, sizeof dark);  // DWMWA_USE_IMMERSIVE_DARK_MODE (19 before 20H1)
    }
    for (Game& m : AllGames()) if (exists(lentPath(m)) && !gameRunning(m)) giveBack(m);  // this app was closed while compiling
    for (Game& m : AllGames()) if (exists(windowsPath(m)) && !gameRunning(m)) d3ds::repair(windowsCache(m).exe);
    refreshCaches();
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
