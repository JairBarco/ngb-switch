// SPDX-License-Identifier: GPL-3.0-or-later
// Crash path for the opt-in overclock: libnx calls __libnx_exception_handler on a CPU exception in the process; the handler
// writes the stock clocks back (platform::overclock_emergency_restore) and returns, after which libnx ends the process as it
// would for any unhandled crash. Use the macro exactly once per NRO that has the overclock and no handler of its own (the
// diag NRO has its own). Not exercised on a console yet (unverified); the restore logic itself is host-tested.
#pragma once
#include <switch.h>

#include "overclock.hpp"

#define NGB_CLOCK_CRASH_GUARD()                                                          \
    alignas(16) u8 __nx_exception_stack[0x4000];                                         \
    u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);                        \
    extern "C" void __libnx_exception_handler(ThreadExceptionDump*) {                    \
        ngb::platform::overclock_emergency_restore();                                    \
    }
