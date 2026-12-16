// SPDX-License-Identifier: GPL-3.0-or-later
// XAPI fibers (CreateFiber / ConvertThreadToFiber / SwitchToFiber) for lifted code.
//
// SwitchToFiber is a stack switch: it pushes the callee-saved registers and the SEH head (fs:[0]) on the current
// stack, stores esp in the current fiber record (+0xC), makes the target current (the thread's fiber data +8) and
// pops the target's frame, so its `ret` continues where the target last called SwitchToFiber, or at the start
// thunk CreateFiber placed on a new fiber's stack. Lifted code cannot do that on its own: the lifted `ret` returns
// to the host caller in the current host frame. (Layout as the title's XAPI code does it on the host boot harness;
// the fiber record is stored in TLS, TIMING_AND_THREADS.md section 1 row "Fibers", ngbrecomp-nx workers.inc.)
//
// ngb_xapi_SwitchToFiber (hooks.json, fallback: true) does the same guest bookkeeping and gives every guest fiber its
// own host stack: the current host context is saved into the current record's slot and the target's host fiber is
// resumed (or started at its start thunk the first time). The fiber TLS index variable is read from the hooked
// function's first instruction (mov edx, [disp32]); the hook table entry must be named "SwitchToFiber". With no
// such entry, or another first instruction, the hook declines and the lifted body runs (logged once).
// Asm fiber backend only (src/sched/fiber.hpp); one guest CPU at a time, so no locking.
#pragma once
#include <cstdint>

namespace ngb::rt {

struct FiberStats {
    uint64_t switches = 0;  // SwitchToFiber calls handled
    uint64_t started = 0;   // fibers started at their start thunk
    uint64_t adopted = 0;   // running contexts that became a fiber record's (threads converted to fibers)
    uint64_t recycled = 0;  // stale host fibers dropped because their record address was reused for a new fiber
    uint64_t freed = 0;     // host fibers released because the guest freed their stack (fibers_stack_freed)
    uint64_t live = 0;      // host fibers with a stack of their own now
};
FiberStats fiber_stats();

// The guest freed the stack [lo, hi) (the boot calls this after MmDeleteKernelStack(base = hi, limit = lo), which is
// how the title's XAPI DeleteFiber releases a fiber's stack on the host harness; unverified on other titles). Every
// host fiber that is not running and last parked a frame inside that range is destroyed with its host stack and
// record. Returns how many were released. A thread that exits while inside a guest fiber leaves that fiber marked
// running; it is released only when its guest stack is freed after that, never while the dead context is current.
int fibers_stack_freed(uint32_t lo, uint32_t hi);

}  // namespace ngb::rt

extern "C" int ngb_xapi_SwitchToFiber(void);
