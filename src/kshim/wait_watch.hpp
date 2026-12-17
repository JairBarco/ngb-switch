// SPDX-License-Identifier: GPL-3.0-or-later
// Wait watch: a diagnostics table of the blocking waits in progress (guest Ke/Nt waits and critical sections in the
// kernel shim, the file I/O completion wait, zpack's in-flight block wait), with their wall-clock start, so a stall
// watchdog on another host thread can name what is stuck: "WAIT <api> obj=<type>@<guest addr> by thread t<id> for
// <s> s (signalled by: <expected source>)". It does not change any wait: begin/end only record. Header-only (inline
// state, C++17) so every module that waits can use it without a link change. Thread-safe (one small mutex; waits are
// not hot enough for it to matter). Holds guest addresses and our own names only, no game bytes.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace ngb::kshim::waitwatch {

constexpr unsigned kSlots = 64;

struct Slot {
    bool used = false;
    uint64_t serial = 0;
    const char* api = "";      // static string: the kernel export or the host wait's name
    const char* source = "";   // static string: who is expected to end the wait
    char what[64] = {};        // "obj=SynchronizationEvent@0x80012340 +2"
    uint32_t tid = 0;          // guest thread (0 = a host thread)
    int64_t wall_ns = 0;       // steady clock at begin
    int64_t guest_ns = -1;     // guest clock at begin (-1 unknown)
    int64_t timeout_ms = -1;   // -1 = none
    int64_t logged_ns = 0;     // last WAIT line for this wait (0 = none yet)
};

struct State {
    std::mutex mu;
    Slot slots[kSlots];
    uint64_t serial = 0;
    uint64_t overflow = 0;   // begins with no free slot (not tracked)
};
inline State& state() {
    static State s;
    return s;
}
inline int64_t wall_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// NT DISPATCHER_HEADER Type byte -> name and the usual signaller (NT layout as the kernel shim keeps it).
inline const char* type_name(int type) {
    switch (type) {
        case 0: return "NotificationEvent";
        case 1: return "SynchronizationEvent";
        case 2: return "Mutant";
        case 3: return "Process";
        case 4: return "Queue";
        case 5: return "Semaphore";
        case 6: return "Thread";
        case 8: return "NotificationTimer";
        case 9: return "SynchronizationTimer";
        default: return "Object";
    }
}
inline const char* expected_source(int type) {
    switch (type) {
        case 0:
        case 1: return "KeSetEvent/NtSetEvent from a guest thread, DPC or ISR";
        case 2: return "the owning thread releasing the mutant";
        case 4: return "KeInsertQueue from another thread";
        case 5: return "KeReleaseSemaphore from another thread";
        case 6: return "the thread exiting";
        case 8:
        case 9: return "the scheduler timer expiring (guest clock)";
        default: return "unknown";
    }
}

// Starts tracking a wait; returns a token for end() (0 = not tracked: the table was full).
inline uint64_t begin(const char* api, const char* source, const char* what, uint32_t tid, int64_t guest_ns,
                      int64_t timeout_ms) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    for (Slot& sl : s.slots) {
        if (sl.used) continue;
        sl.used = true;
        sl.serial = ++s.serial;
        sl.api = api ? api : "";
        sl.source = source ? source : "";
        std::snprintf(sl.what, sizeof sl.what, "%s", what ? what : "");
        sl.tid = tid;
        sl.wall_ns = wall_now_ns();
        sl.guest_ns = guest_ns;
        sl.timeout_ms = timeout_ms;
        sl.logged_ns = 0;
        return sl.serial;
    }
    ++s.overflow;
    return 0;
}
inline void end(uint64_t token) {
    if (!token) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    for (Slot& sl : s.slots)
        if (sl.used && sl.serial == token) {
            sl.used = false;
            return;
        }
}
// RAII form.
struct Scope {
    uint64_t token;
    Scope(const char* api, const char* source, const char* what, uint32_t tid = 0, int64_t guest_ns = -1,
          int64_t timeout_ms = -1)
        : token(begin(api, source, what, tid, guest_ns, timeout_ms)) {}
    ~Scope() { end(token); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

inline std::string format(const Slot& sl, int64_t now) {
    char b[320];
    char to[32] = "none";
    if (sl.timeout_ms >= 0) std::snprintf(to, sizeof to, "%lld ms", (long long)sl.timeout_ms);
    char who[16] = "host";
    if (sl.tid) std::snprintf(who, sizeof who, "t%u", sl.tid);
    std::snprintf(b, sizeof b, "WAIT %s %s by thread %s for %lld s (timeout %s, guest_ms %lld) (signalled by: %s)", sl.api,
                  sl.what, who, (long long)((now - sl.wall_ns) / 1000000000), to,
                  (long long)(sl.guest_ns < 0 ? -1 : sl.guest_ns / 1000000), sl.source);
    return b;
}

// Lines to log now: each wait open for at least first_ns gets one line, then one every repeat_ns while it lasts.
// Call from one thread (the watchdog). now = wall_now_ns() unless a test passes its own.
inline std::vector<std::string> report(int64_t first_ns, int64_t repeat_ns, int64_t now = 0) {
    if (!now) now = wall_now_ns();
    std::vector<std::string> out;
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    for (Slot& sl : s.slots) {
        if (!sl.used || now - sl.wall_ns < first_ns) continue;
        if (sl.logged_ns && now - sl.logged_ns < repeat_ns) continue;
        sl.logged_ns = now;
        out.push_back(format(sl, now));
    }
    return out;
}
// Every open wait, oldest first, for a stall snapshot (several lines; empty when none).
inline std::string dump(int64_t now = 0) {
    if (!now) now = wall_now_ns();
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    std::vector<const Slot*> v;
    for (const Slot& sl : s.slots)
        if (sl.used) v.push_back(&sl);
    for (size_t i = 1; i < v.size(); ++i)
        for (size_t j = i; j > 0 && v[j]->wall_ns < v[j - 1]->wall_ns; --j) std::swap(v[j], v[j - 1]);
    std::string r;
    for (const Slot* sl : v) r += format(*sl, now) + "\n";
    if (s.overflow) r += "WAIT table overflow: " + std::to_string(s.overflow) + " waits not tracked\n";
    return r;
}
// Tests.
inline void reset() {
    State& s = state();
    std::lock_guard<std::mutex> g(s.mu);
    for (Slot& sl : s.slots) sl.used = false;
    s.overflow = 0;
}

}  // namespace ngb::kshim::waitwatch
