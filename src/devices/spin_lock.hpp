// SPDX-License-Identifier: GPL-3.0-or-later
// The NV2A device lock (ADR 0033 section 2): a spin lock, acquire on lock and release on unlock; a bounded spin with the
// CPU's yield hint, then nanosleep of a few microseconds (async-signal-safe, so the MMIO fault handler may take it).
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

namespace ngb::dev {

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
        serving_.store(serving_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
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
    void lock_slow(uint32_t my) noexcept {
        for (unsigned spins = 0; serving_.load(std::memory_order_acquire) != my; ++spins) {
            if (spins < 256) {
                relax();
            } else {
                timespec ts{0, 3000};  // 3 us
                nanosleep(&ts, nullptr);
            }
        }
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
