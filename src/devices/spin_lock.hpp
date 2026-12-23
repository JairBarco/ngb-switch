// SPDX-License-Identifier: GPL-3.0-or-later
// The NV2A device lock (ADR 0033 section 2): a spin lock, acquire on lock and release on unlock; a bounded spin with the
// CPU's yield hint, then the waiter parks on the ticket word (addr_wait.hpp: the kernel's address wait, async-signal-safe,
// so the MMIO fault handler may take it) until unlock() wakes it. It used to nanosleep 3 us in a loop instead: on the
// console that was 5 M sleeps per 14 minutes of play (rc6 PUSHER lock_sleeps), each one a kernel round trip that woke
// the waiter whether or not the lock was free, and a waiter could oversleep a release by a whole sleep.
// It is a ticket lock rather than the ADR's plain test-and-set exchange: a guest that polls an MMIO register in a tight
// loop re-takes a test-and-set lock before the pusher thread ever sees it free (the async tests starved the pusher: a
// few hundred software-method round trips in 100 M polls, in an optimised build); with tickets the two alternate, so the
// guest waits at most one pusher chunk. Uncontended cost is the same two atomics. Not recursive: a debug build asserts
// when the owner takes it again (a sink or IRQ callback that calls back into the model, which ADR 0033 forbids).
// Critical sections are one MMIO access or one pusher chunk (about 5 us).
// Adaptive spin (set_adaptive, off by default; NGB_PUSHER_PARK=1): the spin bound is what a park costs on this
// platform, measured (SpinBudget below), instead of the fixed 256. Parking and waking are the same in both modes.
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <ctime>

#include "addr_wait.hpp"
#include "../platform/prof_hooks.hpp"   // RC12: a contended wait shows as the guest's "lock" zone and a trace span

namespace ngb::dev {

// Contention counters (ADR 0041: the console's ticket-lock risk is a preempted holder or queued waiter). Relaxed atomics,
// written only on the slow path, so the uncontended cost is unchanged. Readable at any time (racy totals).
struct SpinLockStats {
    uint64_t contended = 0;   // lock() calls that found another ticket being served
    uint64_t sleeps = 0;      // parks after the bounded spin (a holder that did not release within 256 spins); each
                              // park ends at a release or after a 1 ms bound, and the waiter re-checks its ticket
    uint64_t wait_ns = 0;     // total time in the slow path
    uint64_t max_wait_ns = 0; // longest single slow-path wait
    uint64_t spins = 0;       // spin iterations (CPU yield hints) in the slow path, all waits together
    uint64_t parks = 0;       // slow-path waits that parked at least once (sleeps counts every park, re-parks included)
    uint64_t wakes = 0;       // parked waits whose release was time-stamped (the holder saw the waiter before it released)
    uint64_t wake_ns = 0;     // those waits: total time from the release to the waiter running again (wake latency)
    uint64_t max_wake_ns = 0; // longest single wake latency
    uint32_t spin_bound = 0;  // spins before a park right now (256 unless adaptive)
};

// How long to spin before parking: about as long as a park costs. A waiter that spins for one park's worth of time
// and then parks never pays more than twice the best choice (the competitive spin-then-block rule of Karlin et al.),
// and with a ticket lock it matters more than that: a holder that releases to a waiter that is still waking up queues
// behind it, parks in turn, and the two then hand the lock over at one kernel wake per acquisition (a convoy) unless
// they spin through a wake. Both terms are measured at run time, so the bound fits the platform:
//   parked(n, ns)  a wait spun n times in ns and then parked: the spin rate (totals, so a coarse clock averages out).
//   woke(ns)       a parked wait ran again ns after the release that served it: the park cost (moving average, 1/8).
// bound() = rate x park cost, clamped to [kMin, max]; the initial bound until both are known. One budget per lock,
// shared by its waiters; relaxed atomics (a lost update only delays the adaptation).
class SpinBudget {
public:
    static constexpr uint32_t kMin = 16;
    static constexpr uint64_t kMaxWakeNs = 200000;   // one wake sample counts for at most this (a descheduled waiter)
    explicit SpinBudget(uint32_t initial_bound = 256, uint32_t max_bound = 4096) noexcept { reset(initial_bound, max_bound); }
    uint32_t bound() const noexcept { return bound_.load(std::memory_order_relaxed); }
    uint32_t max() const noexcept { return max_.load(std::memory_order_relaxed); }
    void reset(uint32_t initial_bound, uint32_t max_bound) noexcept {
        const uint32_t m = max_bound < kMin ? kMin : max_bound;
        max_.store(m, std::memory_order_relaxed);
        bound_.store(initial_bound < kMin ? kMin : (initial_bound > m ? m : initial_bound), std::memory_order_relaxed);
        spins_.store(0, std::memory_order_relaxed);
        spin_ns_.store(0, std::memory_order_relaxed);
        wake_ns_.store(0, std::memory_order_relaxed);
    }
    void parked(uint32_t spun, uint64_t spin_ns) noexcept {
        if (spun == 0) return;
        uint64_t n = spins_.load(std::memory_order_relaxed) + spun;
        uint64_t t = spin_ns_.load(std::memory_order_relaxed) + spin_ns;
        if (n > (1u << 24)) {   // keep the totals recent (the rate changes with the clock speed and the core)
            n /= 2;
            t /= 2;
        }
        spins_.store(n, std::memory_order_relaxed);
        spin_ns_.store(t, std::memory_order_relaxed);
        update();
    }
    void woke(uint64_t wake_ns) noexcept {
        const uint64_t w = wake_ns > kMaxWakeNs ? kMaxWakeNs : (wake_ns ? wake_ns : 1);
        const uint64_t e = wake_ns_.load(std::memory_order_relaxed);
        wake_ns_.store(e == 0 ? w : (e * 7 + w + 7) / 8, std::memory_order_relaxed);
        update();
    }

private:
    void update() noexcept {
        const uint64_t n = spins_.load(std::memory_order_relaxed), t = spin_ns_.load(std::memory_order_relaxed);
        const uint64_t w = wake_ns_.load(std::memory_order_relaxed);
        if (n == 0 || t == 0 || w == 0) return;   // not measured yet: the initial bound stays
        const uint64_t b = w * n / t, m = max();   // w <= 200000 and n <= 2^25: no overflow
        bound_.store(b < kMin ? kMin : (b > m ? uint32_t(m) : uint32_t(b)), std::memory_order_relaxed);
    }
    std::atomic<uint32_t> bound_{256}, max_{4096};
    std::atomic<uint64_t> spins_{0}, spin_ns_{0};   // spin rate: totals over waits that parked
    std::atomic<uint64_t> wake_ns_{0};              // park cost: moving average of the wake latency; 0 = none yet
};

class SpinLock {
public:
    void lock() noexcept {
        assert(!held_by_me() && "NV2A device lock re-entered: a sink or IRQ callback called back into the model");
        const uint32_t my = next_.fetch_add(1, std::memory_order_relaxed);
        if (serving_.load(std::memory_order_acquire) != my) lock_slow(my);
        set_owner();
    }
    void unlock() noexcept {
        clear_owner();
        const uint32_t next = serving_.load(std::memory_order_relaxed) + 1;
        // A parked waiter: stamp the release for the ticket served next (the wake latency: a counter, and the park
        // cost the adaptive spin bound follows). Only the holder writes these, and the waiter reads them after it has seen
        // its ticket, so the pair is consistent. Diagnostics only: a waiter that parks after this check is not stamped.
        if (waiters_.load(std::memory_order_relaxed) != 0) {
            release_ns_.store(now_ns(), std::memory_order_relaxed);
            release_for_.store(next, std::memory_order_release);
        }
        // seq_cst store then seq_cst load: pairs with the waiter's waiters_ increment and ticket re-check (either the
        // waiter sees the new ticket, or this thread sees the waiter and wakes it). Uncontended: two extra loads.
        serving_.store(next, std::memory_order_seq_cst);
        if (waiters_.load(std::memory_order_seq_cst) != 0) addr::wake_all(serving_);
    }
    // For the holder: another thread has taken a ticket and waits (it will be served at the next unlock). Racy by
    // design (relaxed loads); the async pusher reads it between words to end its chunk early (ADR 0033 G3).
    bool has_waiter() const noexcept {
        return next_.load(std::memory_order_relaxed) - serving_.load(std::memory_order_relaxed) > 1;
    }
    // Adaptive spin bound (SpinBudget) instead of the fixed kSpins. Any thread, any time; off by default.
    void set_adaptive(bool on) noexcept { adaptive_.store(on, std::memory_order_relaxed); }
    bool adaptive() const noexcept { return adaptive_.load(std::memory_order_relaxed); }
    SpinLockStats stats() const noexcept {
        SpinLockStats s;
        s.spins = spins_.load(std::memory_order_relaxed);
        s.parks = parks_.load(std::memory_order_relaxed);
        s.wakes = wakes_.load(std::memory_order_relaxed);
        s.max_wake_ns = max_wake_ns_.load(std::memory_order_acquire);   // before the total, as max_wait_ns below
        s.wake_ns = wake_ns_.load(std::memory_order_relaxed);
        s.spin_bound = adaptive() ? budget_.bound() : kSpins;
        s.contended = contended_.load(std::memory_order_relaxed);
        s.sleeps = sleeps_.load(std::memory_order_relaxed);
        // Longest wait first (acquire, pairs with the release below): the total read after it already holds that wait,
        // so a snapshot taken while another thread finishes a wait still has max_wait_ns <= wait_ns.
        s.max_wait_ns = max_wait_ns_.load(std::memory_order_acquire);
        s.wait_ns = wait_ns_.load(std::memory_order_relaxed);
        return s;
    }
    bool held_by_me() const noexcept {
#ifndef NDEBUG
        return owner_.load(std::memory_order_relaxed) == tag();
#else
        return false;
#endif
    }

private:
    static constexpr uint32_t kSpins = 256;   // the fixed spin bound (not adaptive)
    static void relax() noexcept {
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
    static uint64_t now_ns() noexcept {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);   // async-signal-safe (POSIX)
        return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
    }
    static void raise_max(std::atomic<uint64_t>& max, uint64_t v) noexcept {
        uint64_t m = max.load(std::memory_order_relaxed);
        while (v > m && !max.compare_exchange_weak(m, v, std::memory_order_release, std::memory_order_relaxed)) {}
    }
    void lock_slow(uint32_t my) noexcept {
        ngb::prof::GuestScope zone(ngb::prof::kHostLock);
        const uint64_t t0 = now_ns();
        const bool adaptive = adaptive_.load(std::memory_order_relaxed);
        const uint32_t bound = adaptive ? budget_.bound() : kSpins;
        uint64_t slept = 0;
        uint32_t spun = 0;
        bool mine = false;
        while (spun < bound && !mine) {
            mine = serving_.load(std::memory_order_acquire) == my;
            if (!mine) {
                relax();
                ++spun;
            }
        }
        const bool parked = !mine;
        uint64_t t_park = 0;
        if (parked) {
            if (adaptive) t_park = now_ns();
            // Park on the ticket word. Every waiter wakes on every release and re-checks its own ticket (at most three
            // threads take this lock: guest, pusher, render); the 1 ms bound covers a platform without an address wait.
            waiters_.fetch_add(1, std::memory_order_seq_cst);
            for (;;) {
                const uint32_t s = serving_.load(std::memory_order_seq_cst);
                if (s == my) break;
                addr::wait(serving_, s, 1000000);
                ++slept;
            }
            waiters_.fetch_sub(1, std::memory_order_relaxed);
        }
        // Clamped: macOS CLOCK_MONOTONIC was seen stepping back ~12 us between two reads on one thread, which wrapped w
        // to ~2^64 (max_wait_ns huge, wait_ns wrapped below it in the stress run of the pusher test).
        const uint64_t t1 = now_ns();
        const uint64_t w = t1 > t0 ? t1 - t0 : 0;
        contended_.fetch_add(1, std::memory_order_relaxed);
        if (spun) spins_.fetch_add(spun, std::memory_order_relaxed);
        if (slept) sleeps_.fetch_add(slept, std::memory_order_relaxed);
        wait_ns_.fetch_add(w, std::memory_order_relaxed);
        raise_max(max_wait_ns_, w);
        if (!parked) return;
        if (adaptive) budget_.parked(spun, t_park > t0 ? t_park - t0 : 0);
        parks_.fetch_add(1, std::memory_order_relaxed);
        // The release that served this ticket, if its holder stamped it (it saw a parked waiter before it released).
        if (release_for_.load(std::memory_order_acquire) != my) return;
        const uint64_t rel = release_ns_.load(std::memory_order_relaxed);
        const uint64_t wake = t1 > rel ? t1 - rel : 0;
        wakes_.fetch_add(1, std::memory_order_relaxed);
        wake_ns_.fetch_add(wake, std::memory_order_relaxed);
        raise_max(max_wake_ns_, wake);
        if (adaptive) budget_.woke(wake);
    }
#ifndef NDEBUG
    static const void* tag() noexcept {
        static thread_local char t;
        return &t;
    }
    void set_owner() noexcept { owner_.store(tag(), std::memory_order_relaxed); }
    void clear_owner() noexcept { owner_.store(nullptr, std::memory_order_relaxed); }
    std::atomic<const void*> owner_{nullptr};
#else
    void set_owner() noexcept {}
    void clear_owner() noexcept {}
#endif
    std::atomic<uint32_t> next_{0}, serving_{0};
    std::atomic<uint32_t> waiters_{0};  // threads parked (or about to park) in lock_slow
    std::atomic<uint64_t> contended_{0}, sleeps_{0}, wait_ns_{0}, max_wait_ns_{0};
    std::atomic<uint64_t> spins_{0}, parks_{0}, wakes_{0}, wake_ns_{0}, max_wake_ns_{0};
    std::atomic<uint64_t> release_ns_{0};            // when the holder released for ticket release_for_ (stamped unlocks)
    std::atomic<uint32_t> release_for_{0xFFFFFFFFu};
    std::atomic<bool> adaptive_{false};
    SpinBudget budget_{kSpins, 4096};
};

class SpinGuard {
public:
    explicit SpinGuard(SpinLock& l) : l_(l) { l_.lock(); }
    ~SpinGuard() { l_.unlock(); }
    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;

private:
    SpinLock& l_;
};

}  // namespace ngb::dev
