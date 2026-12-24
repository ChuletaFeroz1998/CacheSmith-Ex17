// Does Steam say that a game uses VAC, Valve's anti-cheat? It is not in any file of the game: Steam's own list of games
// (appcache\appinfo.vdf, or its newer 256 pieces) marks it with "category_8". Only read. As in SCSKiller's PR #425 (GPL-3.0),
// by the same author, but only looking for that mark.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include "dx9.h"
namespace vac {
namespace fs = std::filesystem;
enum Answer { NO, YES, UNKNOWN };
// The names in a table, each one ended by a zero: which one is `want`, or -1
inline long long key(const uint8_t* p, const uint8_t* end, const char* want) {
    for (long long i = 0; p < end; i++) {
        const uint8_t* z = (const uint8_t*)memchr(p, 0, end - p);
        if (!z) break;
        if (!strcmp((const char*)p, want)) return i;
        p = z + 1;
    }
    return -1;
}
// The mark in the data of one game: a text or a number of that name
inline bool marked(const uint8_t* p, size_t n, long long key) {
    if (key < 0) {  // the older form writes the names themselves
        static const char name[] = "\x02" "category_8";
        for (size_t i = 0; i + sizeof name <= n; i++) if ((p[i] == 1 || p[i] == 2) && !memcmp(p + i + 1, name + 1, sizeof name - 1)) return true;
        return false;
    }
    const uint32_t k = (uint32_t)key;
    for (size_t i = 0; i + 9 <= n; i++) if (p[i] == 2 && !memcmp(p + i + 1, &k, 4) && dx9::u32(p + i + 5) == 1) return true;
    return false;
}
inline Answer ask(const std::wstring& steam, uint32_t app) {
    // Valve's own games with VAC, as some of them do not have the mark
    for (uint32_t x : {10u, 80u, 240u, 300u, 320u, 440u, 500u, 550u, 570u, 730u, 4000u, 1422450u}) if (app == x) return YES;
    if (steam.empty() || !app) return UNKNOWN;
    const fs::path cache = fs::path(steam) / L"appcache";
    dx9::Bytes b = dx9::read(cache / L"appinfo.vdf");
    if (b.size() > 24 && (dx9::u32(&b[0]) == 0x07564429 || dx9::u32(&b[0]) == 0x07564428)) {
        long long names = -1;
        size_t at = 8, end = b.size();
        if (dx9::u32(&b[0]) == 0x07564429) {
            uint64_t table;
            memcpy(&table, &b[8], 8);
            if (table > b.size() - 4) return UNKNOWN;
            names = key(&b[table] + 4, b.data() + b.size(), "category_8");
            at = 16;
            end = table;
            if (names < 0) return UNKNOWN;
        }
        while (at + 8 <= end && dx9::u32(&b[at])) {
            const uint32_t id = dx9::u32(&b[at]), size = dx9::u32(&b[at + 4]);
            at += 8;
            if (size > end - at) return UNKNOWN;
            if (id == app) return size > 60 ? (marked(&b[at + 60], size - 60, names) ? YES : dx9::u32(&b[at]) == 2 ? NO : UNKNOWN) : UNKNOWN;
            at += size;
        }
        return UNKNOWN;
    }
    for (int i = 0; i < 256; i++) {  // the newer form
        wchar_t name[24];
        swprintf(name, 24, L"appinfo_%02x.vdf", i);
        b = dx9::read(cache / L"appinfo" / name);
        if (b.size() < 44 || dx9::u32(&b[0]) != 0x0756442A) return UNKNOWN;
        const uint64_t apps = dx9::u32(&b[16]), index = dx9::u32(&b[20]), keys = dx9::u32(&b[28]), data = dx9::u32(&b[32]), end = 44 + index;
        if (end + keys + data != b.size()) return UNKNOWN;
        uint64_t at = 44;
        for (uint64_t n = 0; n < apps && at + 66 <= end; n++) {
            const uint32_t id = dx9::u32(&b[at]), place = dx9::u32(&b[at + 4]), size = dx9::u32(&b[at + 8]);
            if (id == app) {
                if (size < 20 || (uint64_t)place + size > data) return UNKNOWN;
                const long long k = key(&b[end], &b[end] + keys, "category_8");
                return k >= 0 && marked(&b[end + keys + place] + 20, size - 20, k) ? YES : b[at + 32] == 0 ? NO : UNKNOWN;
            }
            at += 66 + 4ull * dx9::u32(&b[at + 62]) + 13;
            while (at < end && b[at]) at++;
            at++;
        }
    }
    return UNKNOWN;
}
}  // namespace vac
