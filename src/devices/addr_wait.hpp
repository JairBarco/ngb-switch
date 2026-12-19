// SPDX-License-Identifier: GPL-3.0-or-later
// Park a thread on a 32-bit atomic until another thread changes it and wakes the address: the kernel's address wait
// (Horizon svcWaitForAddress / svcSignalToAddress, Linux futex, macOS __ulock_wait / __ulock_wake), a bounded nanosleep
// where none exists. Used by the NV2A device lock and the flip wait (ADR 0033) instead of sleep polling: a parked
// waiter costs no CPU and wakes when the value changes rather than at the next sleep tick.
//
// Contract: wait(a, old, ns) returns at once if *a != old, otherwise blocks until a wake on `a`, a timeout of `ns`, or
// a spurious wake-up; callers re-check their condition in a loop. wake_all(a) wakes every thread waiting on `a`. Both
// are plain system calls (no lock, no allocation), so they are async-signal-safe: the host's MMIO fault handler may take
// the device lock and run the flip wait (ADR 0025).
#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>

#if defined(__SWITCH__)
// The two Horizon calls, declared here instead of including libnx's svc.h: this header reaches runtime files that
// include the lifted code's x86 type and register macros, which collide with libnx's types.h (the rc7 game build broke
// on types.h). Same signatures as libnx (Result = u32, s64, s32), so a file that also includes <switch.h> agrees.
extern "C" uint32_t svcWaitForAddress(void* address, uint32_t arb_type, int64_t value, int64_t timeout);
extern "C" uint32_t svcSignalToAddress(void* address, uint32_t signal_type, int32_t value, int32_t count);
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
extern "C" int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern "C" int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#endif

namespace ngb::dev::addr {

static_assert(sizeof(std::atomic<uint32_t>) == 4, "address waits need a plain 32-bit word");

inline void wait(const std::atomic<uint32_t>& a, uint32_t old, int64_t timeout_ns) noexcept {
    if (timeout_ns <= 0) timeout_ns = 1;
    void* p = const_cast<std::atomic<uint32_t>*>(&a);
#if defined(__SWITCH__)
    (void)svcWaitForAddress(p, 2 /* ArbitrationType_WaitIfEqual */, int64_t(int32_t(old)), timeout_ns);
#elif defined(__linux__)
    timespec ts{time_t(timeout_ns / 1000000000), long(timeout_ns % 1000000000)};
    (void)syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, old, &ts, nullptr, 0);
#elif defined(__APPLE__)
    constexpr uint32_t kCompareAndWait = 1, kNoErrno = 0x01000000;  // UL_COMPARE_AND_WAIT | ULF_NO_ERRNO
    const uint32_t us = timeout_ns >= int64_t(UINT32_MAX) * 1000 ? UINT32_MAX : uint32_t((timeout_ns + 999) / 1000);
    (void)__ulock_wait(kCompareAndWait | kNoErrno, p, old, us);
#else
    if (a.load(std::memory_order_relaxed) != old) return;
    timespec ts{0, long(timeout_ns < 3000 ? timeout_ns : 3000)};
    nanosleep(&ts, nullptr);
#endif
}

inline void wake_all(const std::atomic<uint32_t>& a) noexcept {
    void* p = const_cast<std::atomic<uint32_t>*>(&a);
#if defined(__SWITCH__)
    (void)svcSignalToAddress(p, 0 /* SignalType_Signal */, 0, -1);
#elif defined(__linux__)
    (void)syscall(SYS_futex, p, FUTEX_WAKE_PRIVATE, 0x7fffffff, nullptr, nullptr, 0);
#elif defined(__APPLE__)
    constexpr uint32_t kCompareAndWait = 1, kWakeAll = 0x00000100, kNoErrno = 0x01000000;  // ULF_WAKE_ALL
    (void)__ulock_wake(kCompareAndWait | kWakeAll | kNoErrno, p, 0);
#else
    (void)p;
#endif
}

}  // namespace ngb::dev::addr
