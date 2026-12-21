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

#include "crash_context.hpp"
#include "diag_log.hpp"
#include "overclock.hpp"

extern "C" void _start();   // libnx crt0, offset 0 of the NRO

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
// The NRO's load address: _start is at offset 0 of the module (libnx crt0), so pc - base is the offset in the ELF.
inline uint64_t module_base() { return reinterpret_cast<uint64_t>(&_start); }
// "CRASH data abort (desc 0x101) translation fault (unmapped) read addr 0x.. [guest va 0x..|host] pc+0x.. lr 0x.. (lr+0x..)
// module 0x.. thread guest build <version> at host pc 0x.. after <s>s": symbolize with addr2line on the build's ELF at the
// pc+/lr+ offsets.
inline void note_exception(const ThreadExceptionDump* d) {
    const uint64_t base = module_base();
    const uint64_t pc = d->pc.x, lr = d->lr.x, far = d->far.x;
    const bool abort = d->error_desc == 0x100 || d->error_desc == 0x101;
    char where[40];
    classify_address(far, where, sizeof where);
    u64 tid = 0;
    if (R_FAILED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) tid = 0;
    char b[384];
    std::snprintf(b, sizeof b,
                  "%s (desc 0x%x) %s%s esr 0x%x addr 0x%llx [%s] pc+0x%llx lr 0x%llx (lr+0x%llx) module 0x%llx thread %s "
                  "build %s",
                  exception_name(d->error_desc), (unsigned)d->error_desc, abort ? fault_status_name(d->esr) : "",
                  abort ? ((d->esr >> 6) & 1 ? " write" : " read") : "", (unsigned)d->esr, (unsigned long long)far, where,
                  (unsigned long long)(pc - base), (unsigned long long)lr, (unsigned long long)(lr - base),
                  (unsigned long long)base, thread_role(tid), crash_context().build[0] ? crash_context().build : "unknown");
    diag_crash(b, "host pc", pc);
}
// abort() (kshim fatal without a handler, std::abort in the scheduler and runtime) and out-of-memory in operator new.
// Call once at start, after diag_crash_register().
inline void install_crash_hooks() {
    // rc10.1: the clocks go back to the official stock on abort too (a clkrst rate outlives the process otherwise).
    std::signal(SIGABRT, [](int) { diag_crash("abort (SIGABRT)"); overclock_emergency_restore("abort"); std::_Exit(134); });
    std::set_new_handler([] { diag_crash("out of memory (operator new)"); std::abort(); });
}
}  // namespace ngb::platform

#define NGB_CLOCK_CRASH_GUARD()                                                          \
    alignas(16) u8 __nx_exception_stack[0x4000];                                         \
    u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);                        \
    extern "C" void __libnx_exception_handler(ThreadExceptionDump* d) {                  \
        ngb::platform::note_exception(d);                                                \
        ngb::platform::overclock_emergency_restore("crash");                             \
    }
