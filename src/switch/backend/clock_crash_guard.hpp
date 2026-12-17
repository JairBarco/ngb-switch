// SPDX-License-Identifier: GPL-3.0-or-later
// Crash path for the opt-in overclock: libnx calls __libnx_exception_handler on a CPU exception in the process; the handler
// logs the crash line, writes the stock clocks back (platform::overclock_emergency_restore) and returns, after which libnx ends the process as it
// would for any unhandled crash. Use the macro exactly once per NRO that has the overclock and no handler of its own (the
// diag NRO has its own). Not exercised on a console yet (unverified); the restore logic itself is host-tested.
#pragma once
#include <switch.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <new>

#include "diag_log.hpp"
#include "overclock.hpp"

// The same handler also appends "CRASH <exception> addr .. lr .. at host pc 0x.. after <s>s" to the session's diag log
// (platform::diag_crash; nothing is written when no log is registered). Guest code is lifted C, so the pc is a host pc.
namespace ngb::platform {
inline const char* exception_name(u32 d) {
    // Numeric on purpose (libnx's ThreadExceptionDesc values; the raw value is logged too, so a wrong name is harmless).
    switch (d) {
    case 0x100: return "instruction abort";
    case 0x101: return "data abort";
    case 0x102: return "misaligned pc";
    case 0x103: return "misaligned sp";
    case 0x104: return "trap";
    case 0x106: return "serror";
    case 0x301: return "bad svc";
    default: return "cpu exception";
    }
}
inline void note_exception(const ThreadExceptionDump* d) {
    char b[96];
    std::snprintf(b, sizeof b, "%s (desc 0x%x) addr 0x%llx lr 0x%llx", exception_name(d->error_desc), (unsigned)d->error_desc,
                  (unsigned long long)d->far.x, (unsigned long long)d->lr.x);
    diag_crash(b, "host pc", d->pc.x);
}
// abort() (kshim fatal without a handler, std::abort in the scheduler and runtime) and out-of-memory in operator new.
// Call once at start, after diag_crash_register().
inline void install_crash_hooks() {
    std::signal(SIGABRT, [](int) { diag_crash("abort (SIGABRT)"); std::_Exit(134); });
    std::set_new_handler([] { diag_crash("out of memory (operator new)"); std::abort(); });
}
}  // namespace ngb::platform

#define NGB_CLOCK_CRASH_GUARD()                                                          \
    alignas(16) u8 __nx_exception_stack[0x4000];                                         \
    u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);                        \
    extern "C" void __libnx_exception_handler(ThreadExceptionDump* d) {                  \
        ngb::platform::note_exception(d);                                                \
        ngb::platform::overclock_emergency_restore();                                    \
    }
