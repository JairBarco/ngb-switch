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
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <ctime>

#include "addr_wait.hpp"

namespace ngb::dev {

// Contention counters (ADR 0041: the console's ticket-lock risk is a preempted holder or queued waiter). Relaxed atomics,
// written only on the slow path, so the uncontended cost is unchanged. Readable at any time (racy totals).
struct SpinLockStats {
    uint64_t contended = 0;   // lock() calls that found another ticket being served
    uint64_t sleeps = 0;      // parks after the bounded spin (a holder that did not release within 256 spins); each
                              // park ends at a release or after a 1 ms bound, and the waiter re-checks its ticket
    uint64_t wait_ns = 0;     // total time in the slow path
    uint64_t max_wait_ns = 0; // longest single slow-path wait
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
        // seq_cst store then seq_cst load: pairs with the waiter's waiters_ increment and ticket re-check (either the
        // waiter sees the new ticket, or this thread sees the waiter and wakes it). Uncontended: one extra load.
        serving_.store(serving_.load(std::memory_order_relaxed) + 1, std::memory_order_seq_cst);
        if (waiters_.load(std::memory_order_seq_cst) != 0) addr::wake_all(serving_);
    }
    // For the holder: another thread has taken a ticket and waits (it will be served at the next unlock). Racy by
    // design (relaxed loads); the async pusher reads it between words to end its chunk early (ADR 0033 G3).
    bool has_waiter() const noexcept {
        return next_.load(std::memory_order_relaxed) - serving_.load(std::memory_order_relaxed) > 1;
    }
    SpinLockStats stats() const noexcept {
        SpinLockStats s;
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
    void lock_slow(uint32_t my) noexcept {
        const uint64_t t0 = now_ns();
        uint64_t slept = 0;
        bool mine = false;
        for (unsigned spins = 0; spins < 256 && !mine; ++spins) {
            mine = serving_.load(std::memory_order_acquire) == my;
            if (!mine) relax();
        }
        if (!mine) {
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
        if (slept) sleeps_.fetch_add(slept, std::memory_order_relaxed);
        wait_ns_.fetch_add(w, std::memory_order_relaxed);
        uint64_t m = max_wait_ns_.load(std::memory_order_relaxed);
        while (w > m &&
               !max_wait_ns_.compare_exchange_weak(m, w, std::memory_order_release, std::memory_order_relaxed)) {}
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
