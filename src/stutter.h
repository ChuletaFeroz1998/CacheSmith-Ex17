// Measures a game's frames from outside it, to know whether its stutters are shaders. Nothing goes into the game: Windows itself
// tells when each program presents a frame (its event tracing, the same that PresentMon uses), which needs administrator
// rights, so this runs as a process of its own: CacheSmith.exe --frames <exe> <file>. The processor and disk use of the game come from
// Windows' list of processes, as in the Task Manager: the game's process is never opened, so it serves for games with anti-cheat.
// It waits for the game, stops when the game closes, and compares each stutter with the times of NVIDIA's cache.
#pragma once
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tlhelp32.h>
#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "worker12.h"

namespace stutter {
static const GUID DXGI = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
static const wchar_t* const SESSION = L"CacheSmith frames";

struct Frame { long long at; uint64_t chain; };
struct Sample { long long at; uint64_t cpu, read; };
static std::mutex guard;
static std::vector<Frame> frames;  // of `game`
static DWORD game;

static void WINAPI onEvent(EVENT_RECORD* e) {
    const USHORT id = e->EventHeader.EventDescriptor.Id;
    if (!IsEqualGUID(e->EventHeader.ProviderId, DXGI) || (id != 42 && id != 55)) return;  // Present, and with several planes: start
    std::lock_guard<std::mutex> l(guard);
    if (!game || e->EventHeader.ProcessId != game || frames.size() > 20000000) return;
    uint64_t chain = 0;
    uint32_t flags = 0;
    const size_t wide = e->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER ? 4 : 8;
    const auto* d = (const uint8_t*)e->UserData;
    if (e->UserDataLength >= wide + 4) { memcpy(&chain, d, wide); memcpy(&flags, d + wide, 4); }
    if (id == 42 && (flags & 1)) return;  // DXGI_PRESENT_TEST: shows nothing
    frames.push_back({e->EventHeader.TimeStamp.QuadPart, chain});
}

static DWORD find(const std::wstring& exe) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W p = {};
    p.dwSize = sizeof p;
    DWORD id = 0, last = 0;
    for (BOOL ok = Process32FirstW(s, &p); ok; ok = Process32NextW(s, &p)) if (!_wcsicmp(p.szExeFile, exe.c_str())) { id = p.th32ProcessID; last = id; }
    CloseHandle(s);
    return last;
}
// Processor time (100 ns) and bytes read so far by a process, from Windows' list of processes
static bool used(DWORD id, uint64_t& cpu, uint64_t& read) {
    struct Process {  // SYSTEM_PROCESS_INFORMATION, 64 bits
        ULONG next, threads; LARGE_INTEGER own[3], created, user, kernel; USHORT length, room; wchar_t* name; LONG priority; HANDLE id, parent; ULONG handles, session;
        ULONG_PTR key; SIZE_T sizes[2]; ULONG faults; SIZE_T memory[9]; LARGE_INTEGER reads, writes, others, readBytes, writeBytes, otherBytes;
    };
    static_assert(sizeof(void*) == 8 && offsetof(Process, id) == 80 && offsetof(Process, readBytes) == 232, "layout");
    typedef LONG(WINAPI * Query)(int, void*, ULONG, ULONG*);
    static const Query query = (Query)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    static std::vector<uint64_t> room(1u << 17);
    if (!query) return false;
    ULONG got = 0;
    LONG e;
    while ((e = query(5, room.data(), (ULONG)(room.size() * 8), &got)) == (LONG)0xC0000004 && room.size() < 1u << 23) room.resize(room.size() * 2);
    if (e < 0) return false;
    for (const uint8_t* d = (const uint8_t*)room.data();;) {
        const auto* p = (const Process*)d;
        if ((DWORD)(ULONG_PTR)p->id == id) { cpu = (uint64_t)(p->user.QuadPart + p->kernel.QuadPart); read = (uint64_t)p->readBytes.QuadPart; return true; }
        if (!p->next) return false;
        d += p->next;
    }
}
static long long now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static uint32_t seconds() { FILETIME f; GetSystemTimeAsFileTime(&f); return (uint32_t)(((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10000000 - 11644473600ull); }

struct Session {
    std::vector<uint8_t> room;
    TRACEHANDLE handle = 0, trace = INVALID_PROCESSTRACE_HANDLE;
    std::thread reader;
    EVENT_TRACE_PROPERTIES* props() {
        room.assign(sizeof(EVENT_TRACE_PROPERTIES) + 512, 0);
        auto* p = (EVENT_TRACE_PROPERTIES*)room.data();
        p->Wnode.BufferSize = (ULONG)room.size();
        p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p->Wnode.ClientContext = 1;  // times are those of QueryPerformanceCounter
        p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p->FlushTimer = 1;
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        return p;
    }
    ULONG open() {
        ControlTraceW(0, SESSION, props(), EVENT_TRACE_CONTROL_STOP);  // one left from before
        ULONG e = StartTraceW(&handle, SESSION, props());
        if (e != ERROR_SUCCESS) return e;
        e = EnableTraceEx2(handle, &DXGI, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION, 0, 0, 0, nullptr);
        if (e != ERROR_SUCCESS) { close(); return e; }
        EVENT_TRACE_LOGFILEW l = {};
        l.LoggerName = (LPWSTR)SESSION;
        l.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
        l.EventRecordCallback = onEvent;
        trace = OpenTraceW(&l);
        if (trace == INVALID_PROCESSTRACE_HANDLE) { e = GetLastError(); close(); return e ? e : 1; }
        reader = std::thread([this] { ProcessTrace(&trace, 1, nullptr, nullptr); });
        return ERROR_SUCCESS;
    }
    void close() {
        if (handle) ControlTraceW(handle, nullptr, props(), EVENT_TRACE_CONTROL_STOP);
        handle = 0;
        if (trace != INVALID_PROCESSTRACE_HANDLE) CloseTrace(trace);
        trace = INVALID_PROCESSTRACE_HANDLE;
        if (reader.joinable()) reader.join();
    }
};

struct Hitch { double at, ms, usual, cpu, read; unsigned compiled, asked, improved; };  // at: seconds from the first frame
// Frames far above what was usual just before. What is over 2 seconds is a loading screen, or the window without the focus.
static std::vector<Hitch> hitches(const std::vector<long long>& t, const std::vector<Sample>& s, double hz, double& average) {
    std::vector<Hitch> out;
    double usual = 0, sum = 0;
    size_t n = 0;
    for (size_t i = 1; i < t.size(); i++) {
        const double ms = (double)(t[i] - t[i - 1]) * 1000 / hz;
        if (ms < 500) { sum += ms; n++; }
        if (!usual) usual = std::min(ms, 50.0);
        if (ms > 20 && ms > usual * 1.8) {
            Hitch h = {(double)(t[i] - t[0]) / hz, ms, usual, -1, -1, 0, 0, 0};
            auto a = std::upper_bound(s.begin(), s.end(), t[i - 1], [](long long v, const Sample& x) { return v < x.at; });
            auto b = std::lower_bound(s.begin(), s.end(), t[i], [](const Sample& x, long long v) { return x.at < v; });
            if (a != s.begin() && b != s.end()) {
                a--;
                const double span = (double)(b->at - a->at) * 1000 / hz;
                if (span > 0) { h.cpu = (double)(b->cpu - a->cpu) / 10000 / span; h.read = (double)(b->read - a->read) / 1048576; }
            }
            out.push_back(h);
        }
        usual += (std::min(ms, usual * 2) - usual) * 0.05;
    }
    average = n ? sum / (double)n : 0;
    return out;
}

inline int run(const std::wstring& exe, const std::wstring& file) {
    auto tell = [](const std::wstring& s, UINT icon) { MessageBoxW(nullptr, s.c_str(), L"CacheSmith - stutter", icon | MB_SETFOREGROUND | MB_TOPMOST); };
    HANDLE only = CreateMutexW(nullptr, TRUE, L"CacheSmithFrames");
    if (only && GetLastError() == ERROR_ALREADY_EXISTS) { tell(L"It is already measuring, or waiting for a game.", MB_ICONINFORMATION); return 1; }
    Session session;
    if (ULONG e = session.open()) { tell(L"Windows did not allow measuring frames (error " + std::to_wstring(e) + L").", MB_ICONWARNING); return 2; }
    std::string program;
    for (wchar_t w : exe) program += (char)(w < 128 ? tolower((int)w) : '?');
    std::set<worker12::CacheKey> before;  // in DirectX 11 what the game compiles is told only by its key not being there
    for (auto& e : worker12::cacheEntries(program)) if (e.type == 0x11 || e.type == 0x21) before.insert(e.key);
    DWORD id = 0;
    for (int i = 0; i < 3600 && !(id = find(exe)); i++) Sleep(500);  // half an hour
    if (!id) { session.close(); tell(L"The game was not opened, so nothing was measured.", MB_ICONINFORMATION); return 3; }
    LARGE_INTEGER rate;
    QueryPerformanceFrequency(&rate);
    const long long zero = now();
    const uint32_t clock = seconds();
    { std::lock_guard<std::mutex> l(guard); game = id; }
    std::vector<Sample> samples;
    for (unsigned k = 0;; k++) {
        if (k % 50 == 49) {
            const DWORD is = find(exe);
            if (!is) break;
            if (is != id) {  // a small one that opens the real one
                id = is;
                std::lock_guard<std::mutex> l(guard);
                game = id;
                samples.clear();
                frames.clear();
            }
        }
        uint64_t cpu, read;
        if (used(id, cpu, read)) samples.push_back({now(), cpu, read});
        Sleep(20);
    }
    Sleep(2500);  // the last events, and what the driver writes
    session.close();

    // A game may show more than one thing: the one with most frames is it.
    std::map<uint64_t, std::vector<long long>> by;
    { std::lock_guard<std::mutex> l(guard); for (const Frame& f : frames) by[f.chain].push_back(f.at); }
    std::vector<long long> t;
    for (auto& x : by) if (x.second.size() > t.size()) t = x.second;
    std::sort(t.begin(), t.end());
    if (t.size() < 100) { tell(L"The game closed, but Windows told nothing of its frames.", MB_ICONWARNING); return 4; }
    const double hz = (double)rate.QuadPart;
    double average = 0;
    std::vector<Hitch> bad = hitches(t, samples, hz, average);

    std::map<uint32_t, unsigned> compiled, asked, improved;  // by second
    const auto entries = worker12::cacheEntries(program, nullptr, true);
    std::set<worker12::CacheKey> code;  // DirectX 12: the final code, with a time that using it does not change
    for (auto& e : entries) if (e.type == 0x41) code.insert(e.key);
    // Played in DirectX 12, a part of type 0x11 without final code is one of the small shaders the driver makes for itself when the
    // game starts (Battlefield V: 25), whose time is renewed later by using them: not something the game compiles then.
    const bool twelve = std::any_of(entries.begin(), entries.end(), [&](auto& e) { return e.when >= clock && e.type == 0x11 && code.count(e.key); });
    for (auto& e : entries) if (e.when >= clock && (e.type == 0x12 || e.type == 0x82 || e.type == 0x102)) improved[e.when] += e.type == 0x12;
    for (auto& e : entries) if (e.when >= clock && (e.type == 0x11 || e.type == 0x41 || e.type == 0x21)) (e.type == 0x41 || (e.type == 0x21 && !before.count(e.key)) || (e.type == 0x11 && !twelve && !before.count(e.key) && !code.count(e.key)) ? compiled : asked)[e.when]++;
    unsigned shaders = 0, loads = 0, plain = 0;
    for (Hitch& h : bad) {
        const double end = (double)clock + (double)(t[0] - zero) / hz + h.at;
        for (uint32_t s = (uint32_t)(end - h.ms / 1000 - 0.5); s <= (uint32_t)(end + 1); s++) {
            auto a = compiled.find(s), b = asked.find(s), c = improved.find(s);
            if (c != improved.end()) h.improved += c->second;
            if (a != compiled.end()) h.compiled += a->second;
            if (b != asked.end()) h.asked += b->second;
        }
        if (h.ms > 2000) loads++; else if (h.compiled) shaders++; else plain++;
    }
    if (FILE* f = _wfopen(file.c_str(), L"wb")) {
        fprintf(f, "%s\nQ %lld %lld\nstarted %u, first frame %.3f s later\nframes %zu, average %.2f ms, stutters %u with shaders compiled by the game in that second, %u without, %u over 2 s\n\n"
                   "second  frame ms  usual  processors in use  MB read  compiled by the game  asked of the cache  improved by the driver\n",
                program.c_str(), zero, (long long)rate.QuadPart, clock, (double)(t[0] - zero) / hz, t.size(), average, shaders, plain, loads);
        for (const Hitch& h : bad) fprintf(f, "H %8.2f %8.1f %6.1f %6.1f %8.1f %5u %5u %5u\n", h.at, h.ms, h.usual, h.cpu, h.read, h.compiled, h.asked, h.improved);
        fprintf(f, "\nframes, ms\n");
        for (size_t i = 1; i < t.size(); i++) fprintf(f, "%.2f%c", (double)(t[i] - t[i - 1]) * 1000 / hz, i % 20 ? ' ' : '\n');
        fprintf(f, "\n\nprocessors in use and MB read, every half second\n");
        for (size_t i = 0, last = 0; i < samples.size(); i++) {
            const double span = (double)(samples[i].at - samples[last].at) / hz;
            if (span < 0.5) continue;
            fprintf(f, "S %.2f %.2f %.1f\n", (double)(samples[i].at - t[0]) / hz, (double)(samples[i].cpu - samples[last].cpu) / 1e7 / span, (double)(samples[i].read - samples[last].read) / 1048576);
            last = i;
        }
        fprintf(f, "\nwhat changed in NVIDIA's cache: seconds after the first frame, type, key\n");
        for (auto& e : entries) if (e.when >= clock) fprintf(f, "E %.1f %x %016llx%016llx\n", (double)e.when - (double)clock - (double)(t[0] - zero) / hz, e.type, (unsigned long long)e.key.first, (unsigned long long)e.key.second);
        fclose(f);
    }
    wchar_t w[600];
    swprintf(w, 600, L"Measured %.1f minutes, %.1f ms per frame on average.\n\nStutters: %u\n  while the game was compiling shaders: %u\n  without compiling any: %u\nPauses over 2 seconds (loading): %u",
             (double)(t.back() - t[0]) / hz / 60, average, shaders + plain, shaders, plain, loads);
    tell(w, MB_ICONINFORMATION);
    return 0;
}
}  // namespace stutter
