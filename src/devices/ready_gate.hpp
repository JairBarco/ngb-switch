// SPDX-License-Identifier: GPL-3.0-or-later
// Ready gates (docs/perf/BOOT_TIME.md section 11): the game NRO starts the guest boot thread in parallel with the display,
// the renderer and the audio engine. A gate is the one place where the guest waits for such a service, and only when it
// first needs it: the NV2A model waits for Id::Gpu at the first push-buffer kick (the first method, hence the first draw
// and flip), the APU model waits for Id::Audio at the first voice-processor frame (the first audio buffer). Nothing else
// the guest does needs either (its 60 Hz vblank is a timer of the runtime, not of the presenter).
//
// States: Open (never armed: host harness and tests, the wait is one atomic load), Pending (armed, the service is still
// coming up), Ready, Unavailable (the service failed to start, the user quit, or the wait ran out of budget: the guest
// goes on without it, as it did before the display opened in the old order). Only a Pending gate makes anyone wait, and
// every wait is bounded, so a failed init can never hang the guest.
//
// No allocation, no lock and no condition variable on the wait path (the model's MMIO callbacks may run in a fault
// handler on the host; a gate is only ever armed by the game NRO, where they do not). The log callback is called only on
// the slow path, when a wait really happens; it is how "WAIT" lines reach boot-ui.log (boot_runtime.cpp).
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace ngb::dev::gate {

enum class Id : unsigned { Gpu = 0, Audio = 1 };
constexpr unsigned kIds = 2;
enum class State : std::uint8_t { Open, Pending, Ready, Unavailable };

// Longest a guest thread waits at a gate. A display, Vulkan device and pipeline-cache load that takes longer than this is
// a hang; the guest then goes on without the service (logged).
constexpr std::int64_t kBudgetMs = 30000;

using LogFn = void (*)(const char* line);

struct Shared {
    std::atomic<std::uint8_t> state[kIds] = {{static_cast<std::uint8_t>(State::Open)}, {static_cast<std::uint8_t>(State::Open)}};
    std::atomic<std::int64_t> waited_ms[kIds] = {{0}, {0}};
    std::atomic<std::int64_t> budget_ms{kBudgetMs};
    std::atomic<bool> held{false};
    std::atomic<LogFn> log{nullptr};
};
inline Shared& shared() {
    static Shared s;
    return s;
}

inline const char* name(Id id) { return id == Id::Gpu ? "gpu" : "audio"; }
inline const char* state_name(State s) {
    switch (s) {
        case State::Open: return "open";
        case State::Pending: return "pending";
        case State::Ready: return "ready";
        case State::Unavailable: return "unavailable";
    }
    return "?";
}
inline State state(Id id) {
    return static_cast<State>(shared().state[static_cast<unsigned>(id)].load(std::memory_order_acquire));
}
inline void set_log(LogFn f) { shared().log.store(f, std::memory_order_release); }
inline void set_budget_ms(std::int64_t ms) { shared().budget_ms.store(ms, std::memory_order_relaxed); }
// Main thread: a deliberate, visible wait before the services open (rc10: the first-launch shader prewarm). While held,
// a waiting guest's budget does not run down; it restarts in full when the hold ends. The guest is still released at once
// by open(), fail() or release_all().
inline void hold(bool on) { shared().held.store(on, std::memory_order_release); }
inline bool held() { return shared().held.load(std::memory_order_acquire); }
// Wall milliseconds the guest spent waiting at the gate so far (0 when it never had to).
inline std::int64_t waited_ms(Id id) { return shared().waited_ms[static_cast<unsigned>(id)].load(std::memory_order_relaxed); }

// Main thread, before the guest thread exists: the service is on its way. Counters are reset.
inline void arm(Id id) {
    shared().waited_ms[static_cast<unsigned>(id)].store(0, std::memory_order_relaxed);
    shared().state[static_cast<unsigned>(id)].store(static_cast<std::uint8_t>(State::Pending), std::memory_order_release);
}
// The service is up (its hooks installed). Only a Pending gate changes: false when the guest had already given up.
inline bool open(Id id) {
    std::uint8_t p = static_cast<std::uint8_t>(State::Pending);
    return shared().state[static_cast<unsigned>(id)].compare_exchange_strong(p, static_cast<std::uint8_t>(State::Ready),
                                                                            std::memory_order_acq_rel);
}
// The service will not come: the guest goes on without it. Wakes a waiting guest at once.
inline void fail(Id id) {
    std::uint8_t p = static_cast<std::uint8_t>(State::Pending);
    shared().state[static_cast<unsigned>(id)].compare_exchange_strong(p, static_cast<std::uint8_t>(State::Unavailable),
                                                                     std::memory_order_acq_rel);
}
// User quit, display failure: every Pending gate becomes Unavailable.
inline void release_all() {
    for (unsigned i = 0; i < kIds; ++i) fail(static_cast<Id>(i));
}
// Back to the never-armed state (tests, a second boot in one process).
inline void reset() {
    for (unsigned i = 0; i < kIds; ++i) {
        shared().state[i].store(static_cast<std::uint8_t>(State::Open), std::memory_order_release);
        shared().waited_ms[i].store(0, std::memory_order_relaxed);
    }
    shared().budget_ms.store(kBudgetMs, std::memory_order_relaxed);
    shared().held.store(false, std::memory_order_release);
}

// Guest side. Returns at once unless the gate is Pending. True: the service is ready (or the gate was never armed).
// False: it is unavailable, so the caller runs without it. A wait is bounded by the budget; when it runs out the gate
// becomes Unavailable for good and the guest goes on (the service, if it still arrives, finds the gate closed).
inline bool await(Id id, const char* where) {
    const unsigned i = static_cast<unsigned>(id);
    State s = state(id);
    if (s != State::Pending) return s != State::Unavailable;
    using clock = std::chrono::steady_clock;
    const clock::time_point t0 = clock::now();
    auto note = [&](const char* what, long long a, const char* extra) {
        if (LogFn f = shared().log.load(std::memory_order_acquire)) {
            char b[240];
            std::snprintf(b, sizeof b, "WAIT ready-gate %s: %s at %s, %lld ms%s", name(id), what, where, a, extra);
            f(b);
        }
    };
    const std::int64_t budget = shared().budget_ms.load(std::memory_order_relaxed);
    note("guest blocked", 0, ", waiting for the service");
    clock::time_point budget_t0 = t0;   // a hold() restarts the budget
    for (;;) {
        s = state(id);
        if (s != State::Pending) break;
        const clock::time_point now = clock::now();
        if (held()) budget_t0 = now;
        const std::int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - budget_t0).count() >= budget) {
            fail(id);   // a no-op when the service came up in the same instant
            s = state(id);
            if (s == State::Unavailable) note("gave up", ms, ", the guest goes on without it");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const std::int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
    shared().waited_ms[i].store(ms, std::memory_order_relaxed);
    note("released", ms, s == State::Ready ? ", ready" : ", unavailable");
    return s == State::Ready;
}

}  // namespace ngb::dev::gate
