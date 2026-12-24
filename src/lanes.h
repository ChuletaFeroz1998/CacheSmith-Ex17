// Hands out the pipelines to the threads. The driver compiles some big shaders almost one at a time, however many threads
// ask (in Phantom Blade Zero about 500 neighbours took 17 of 52 minutes with the CPU idle; other programs see the same).
// So when some take long, what comes next to them is put aside for a few threads, and the others go on further ahead.
// When there is nothing else left, every thread helps with what was put aside.
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

struct Lanes {
    static const unsigned NONE = ~0u, SLOW_MS = 2500, SLOW = 3, ASIDE = 512, KEEPERS = 3;
    struct Range { unsigned at, end; };
    std::mutex m;
    unsigned next, total;
    std::deque<Range> aside;
    struct Busy { unsigned item = NONE; uint64_t since = 0; bool slowLane = false; };
    std::vector<Busy> busy;
    unsigned moved = 0;  // how many were put aside, for the report

    Lanes(unsigned first, unsigned n, unsigned threads) : next(first), total(n), busy(threads) {}

    // The next one for thread `t`, or NONE. `now` in milliseconds.
    unsigned take(unsigned t, uint64_t now) {
        std::lock_guard<std::mutex> hold(m);
        busy[t] = Busy();
        unsigned slow = 0, keepers = 0, newest = 0;
        for (const Busy& b : busy) {
            if (b.item == NONE) continue;
            if (b.slowLane) { keepers++; continue; }
            if (now - b.since >= SLOW_MS) { slow++; newest = std::max(newest, b.item); }
        }
        // Only if the long ones are around here: after moving on, those still running are left behind.
        if (slow >= SLOW && busy.size() > KEEPERS * 2 && next < total && next - std::min(next, newest) <= busy.size() * 2) {
            unsigned end = std::min(total, next + ASIDE);
            if (end < total) {
                if (!aside.empty() && aside.back().end == next) aside.back().end = end;
                else aside.push_back({next, end});
                moved += end - next;
                next = end;
            }
        }
        bool lane = !aside.empty() && (keepers < std::min<size_t>(KEEPERS, busy.size()) || next >= total);
        unsigned item = NONE;
        if (lane) {
            item = aside.front().at++;
            if (aside.front().at >= aside.front().end) aside.pop_front();
        } else if (next < total) item = next++;
        if (item != NONE) busy[t] = {item, now, lane};
        return item;
    }
    // Everything before this one is done: where to go on from after a crash.
    unsigned low() {
        std::lock_guard<std::mutex> hold(m);
        unsigned v = next;
        for (const Range& r : aside) v = std::min(v, r.at);
        for (const Busy& b : busy) if (b.item != NONE) v = std::min(v, b.item);
        return v;
    }
};
