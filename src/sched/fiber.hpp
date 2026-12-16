// SPDX-License-Identifier: GPL-3.0-or-later
// Fiber backends: how a guest thread gets its own stack and how control moves between guest threads.
// The scheduler never depends on which backend runs; a trace must be identical on all of them (tests check it).
//
//   Asm      own context switch (aarch64 AAPCS64 incl. Horizon, x86_64 SysV): saves callee-saved registers, swaps sp.
//            Used on the Switch and for host speed measurements. No libc context calls (ucontext is deprecated on
//            macOS and absent from libnx).
//   Threads  one host thread per guest thread, a baton (mutex + condition variable) so exactly one runs. Portable
//            fallback, slow (a kernel round trip per switch), and the one ThreadSanitizer can check. Host only.
#pragma once
#include <cstddef>
#include <memory>

namespace ngb::sched {

enum class BackendKind { Asm, Threads };

const char* to_string(BackendKind k);
bool backend_available(BackendKind k);

struct Fiber;  // backend-specific

class FiberBackend {
public:
    virtual ~FiberBackend() = default;
    virtual BackendKind kind() const = 0;
    // The context that called the scheduler's run() (the dispatcher). Valid for the backend's lifetime.
    virtual Fiber* main_fiber() = 0;
    // A new fiber that will call fn(arg) the first time it is switched to. fn must never return normally on the
    // Asm backend: it ends with exit_to(). Returns nullptr when out of memory.
    virtual Fiber* create(void (*fn)(void*), void* arg, std::size_t stack_size) = 0;
    // Suspend `from` (the caller's own context) and run `to`. Returns when something switches back to `from`.
    virtual void switch_to(Fiber* from, Fiber* to) = 0;
    // `from` (the caller's context) is finished for good; run `to`. Asm: never returns. Threads: returns, and the
    // caller must then return out of fn so the host thread ends.
    virtual void exit_to(Fiber* from, Fiber* to) = 0;
    // Release a fiber that finished (exit_to), never started, or (Asm only) was abandoned while suspended. For an
    // adopted record only the record is freed.
    virtual void destroy(Fiber* f) = 0;
    // A record for the calling context, which this backend did not create (a thread's own stack, or a fiber of
    // another backend instance), so that it can be switch_to()'s `from` and later be switched back to. No stack is
    // allocated. Sanitizer builds learn its real stack bounds (ASan) and fiber (TSan) when it first switches away.
    // Asm only; nullptr on the Threads backend or when out of memory.
    virtual Fiber* adopt() { return nullptr; }
};

std::unique_ptr<FiberBackend> make_backend(BackendKind k);

}  // namespace ngb::sched
