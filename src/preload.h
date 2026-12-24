// Experimental (CacheSmith only): DLLs the person picks for a game, loaded by the helper before DirectX, the way the game
// loads them from its folder (ReShade as dxgi.dll / d3d12.dll / d3d11.dll, with its add-ons such as RenoDX). Their paths
// come in SHADERWARM_PRELOAD (separated by |), what happened goes to SHADERWARM_PRELOAD_LOG. Device and factory creation
// then go through the first of them that exports those functions, as a proxy DLL would be called by the game.
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <cstdio>

namespace preload {
inline std::vector<HMODULE>& modules() { static std::vector<HMODULE> m; return m; }

inline void note(const char* text, const wchar_t* path = L"") {
    wchar_t log[MAX_PATH * 2] = L"";
    if (!GetEnvironmentVariableW(L"SHADERWARM_PRELOAD_LOG", log, (DWORD)std::size(log))) return;
    if (FILE* f = _wfopen(log, L"ab")) { fprintf(f, "%lu %s %ls\n", GetCurrentProcessId(), text, path); fclose(f); }
}

// Loads them once; call before anything of DirectX.
inline void start() {
    static bool done = false;
    if (done) return;
    done = true;
    std::vector<wchar_t> all(32768);
    if (!GetEnvironmentVariableW(L"SHADERWARM_PRELOAD", all.data(), (DWORD)all.size())) return;
    std::wstring rest = all.data();
    while (!rest.empty()) {
        const size_t bar = rest.find(L'|');
        const std::wstring path = rest.substr(0, bar);
        rest = bar == std::wstring::npos ? L"" : rest.substr(bar + 1);
        if (path.empty()) continue;
        // Its own folder first, so that it finds its .ini and add-ons and the DLLs it brings (as when the game loads it).
        const std::wstring folder = path.substr(0, path.find_last_of(L"\\/"));
        SetDllDirectoryW(folder.c_str());
        HMODULE h = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        SetDllDirectoryW(nullptr);
        if (h) modules().push_back(h);
        char line[64];
        snprintf(line, sizeof line, h ? "loaded" : "NOT loaded (error %lu):", h ? 0ul : GetLastError());
        note(line, path.c_str());
    }
}

// That function from the first loaded DLL that exports it, else from Windows' own DLL.
inline FARPROC find(const char* name, const wchar_t* system) {
    start();
    for (HMODULE h : modules())
        if (FARPROC p = GetProcAddress(h, name)) {
            note((std::string(name) + " from").c_str(), L"the loaded DLL");
            return p;
        }
    if (!modules().empty()) note((std::string(name) + " from").c_str(), system);
    HMODULE s = LoadLibraryW(system);
    return s ? GetProcAddress(s, name) : nullptr;
}

inline HRESULT factory1(REFIID id, void** out) {
    auto f = (HRESULT(WINAPI*)(REFIID, void**))(void*)find("CreateDXGIFactory1", L"dxgi.dll");
    return f ? f(id, out) : E_FAIL;
}
}  // namespace preload
