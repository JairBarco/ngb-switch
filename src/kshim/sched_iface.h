// SPDX-License-Identifier: GPL-3.0-or-later
// The only interface between the kernel shim and the guest thread scheduler. The scheduler itself (src/sched/, task
// feat/xbox-scheduler) owns threads, the simulated clock, waits, timers and DPCs; the shim declares here exactly what
// it needs and never includes src/sched/ directly. The adapter in src/glue/ (ADR 0017) implements it on the real
// scheduler; the shim's unit tests use SchedStub (sched_stub.hpp). Contract notes: docs/architecture/KERNEL_SHIM.md section 9.
//
// Conventions shared with the shim:
// - A "dispatcher key" is the guest VA of a DISPATCHER_HEADER (KEVENT, KSEMAPHORE, KMUTANT, KTIMER, thread object,
//   or the event embedded at offset 0 of an RTL_CRITICAL_SECTION). The shim keeps the signal state in guest memory;
//   the scheduler asks the shim whether a wait is satisfied through IWaitTarget (implemented by the shim).
// - Times are NT 100 ns units. A negative interval is relative, a positive one absolute (interrupt-time base: the
//   shim converts guest absolute system times with Kernel::to_interrupt_time before calling).
// - All calls happen on the thread running guest code with the kernel lock held (one guest CPU, like the Xbox).
#pragma once
#include <cstdint>

namespace ngb::kshim {

using NTSTATUS_ = uint32_t;

// Implemented by the shim; called by the scheduler while it evaluates waiters.
class IWaitTarget {
public:
    virtual ~IWaitTarget() = default;
    // Test whether `key` is signalled for thread `tid` and, if so, consume it (auto-reset event -> reset,
    // semaphore -> count-1, mutant -> owned by tid). Returns true when the wait on this object is satisfied.
    virtual bool try_satisfy(uint32_t key, uint32_t tid) = 0;
    // Non-consuming test (used for WaitAll before consuming any object).
    virtual bool is_signalled(uint32_t key, uint32_t tid) = 0;
    // After a successful try_satisfy: true once if the object was an abandoned mutant (its owner exited holding it),
    // clearing the mark, so the wait returns STATUS_ABANDONED_WAIT_0 + index as on NT.
    virtual bool take_abandoned(uint32_t key) { (void)key; return false; }
};

struct ThreadStart {
    uint32_t start_routine = 0;  // guest VA (PKSTART_ROUTINE / XAPI thread start)
    uint32_t context1 = 0, context2 = 0;
    uint32_t stack_size = 0, tls_size = 0;
    uint32_t thread_object = 0;  // guest VA of the thread's dispatcher object (signalled at exit)
    bool suspended = false;
    int32_t priority = 0;
};

class ISched {
public:
    virtual ~ISched() = default;

    // Simulated clock: monotonic interrupt time since boot, 100 ns units. Drives KeTickCount, KeQueryInterruptTime,
    // KeQueryPerformanceCounter and KeQuerySystemTime.
    virtual uint64_t interrupt_time() const = 0;

    // Threads. Ids are nonzero; 0 means "no thread".
    virtual uint32_t current_thread() const = 0;
    virtual uint32_t current_thread_object() const = 0;  // guest VA for KeGetCurrentThread (0 if none)
    virtual NTSTATUS_ create_thread(const ThreadStart& start, uint32_t& thread_id) = 0;
    virtual void exit_thread(NTSTATUS_ status) = 0;  // does not return to guest code on the real scheduler
    virtual NTSTATUS_ suspend_thread(uint32_t tid, uint32_t& previous_count) = 0;
    virtual NTSTATUS_ resume_thread(uint32_t tid, uint32_t& previous_count) = 0;
    // Tears down a thread created suspended that never ran, when PsCreateSystemThreadEx fails after create_thread
    // (no handle could be made). It must never run guest code.
    virtual void abandon_thread(uint32_t tid) = 0;
    virtual int32_t set_priority(uint32_t tid, int32_t priority) = 0;  // returns the previous priority
    virtual int32_t priority(uint32_t tid) const = 0;
    // KeSetBasePriorityThread / KeQueryBasePriorityThread take and return a base-priority *increment* relative to the
    // (single) process base, as in NT; ThreadStart::priority is such an increment too. The defaults keep the older
    // absolute behaviour for the stub; the real adapter (src/glue) maps increments to levels (ADR 0017).
    virtual int32_t set_base_priority(uint32_t tid, int32_t increment) { return set_priority(tid, increment); }
    virtual int32_t base_priority(uint32_t tid) const { return priority(tid); }

    // Yielding and sleeping.
    virtual void yield() = 0;
    // NtYieldExecution: STATUS_SUCCESS, or STATUS_NO_YIELD_PERFORMED (0x40000024) when nothing else could run.
    virtual NTSTATUS_ yield_execution() { yield(); return 0; }
    virtual NTSTATUS_ delay(int64_t interval, bool alertable) = 0;     // STATUS_SUCCESS / STATUS_ALERTED
    virtual void stall_us(uint32_t microseconds) = 0;                  // busy-wait equivalent (advances the clock)

    // Waiting on dispatcher keys. timeout == nullptr waits forever. Returns STATUS_WAIT_0 + index, STATUS_TIMEOUT,
    // STATUS_ALERTED/USER_APC, or an error. The scheduler calls target.try_satisfy/is_signalled.
    virtual NTSTATUS_ wait(IWaitTarget& target, const uint32_t* keys, uint32_t count, bool wait_all, bool alertable,
                           const int64_t* timeout) = 0;
    // A key's signal state may have changed (event set, semaphore released, critical section left): re-evaluate.
    virtual void signalled(uint32_t key) = 0;

    // Timers and DPCs (KTIMER / KDPC structures live in guest memory; the shim initialises them).
    virtual bool set_timer(uint32_t timer, int64_t due, int32_t period_ms, uint32_t dpc) = 0;  // true if was set
    virtual bool cancel_timer(uint32_t timer) = 0;
    virtual bool queue_dpc(uint32_t dpc, uint32_t arg1, uint32_t arg2) = 0;  // false if already queued
    virtual bool remove_dpc(uint32_t dpc) = 0;
    // KeIsExecutingDpc: true while a guest DPC routine runs (the real adapter; the stub has no DPC context).
    virtual bool in_dpc() const { return false; }

    // IRQL of the one guest CPU (KERNEL_SHIM.md section 9a, KINT-3). The scheduler side owns it: it is saved per
    // thread across switches and gates delivery (an interrupt only above it, DPCs and thread switches only below
    // DISPATCH_LEVEL). set_irql to a lower value is a service point: what the old IRQL held back is delivered inside
    // the call (and, below DISPATCH_LEVEL, a held-back switch may happen there), as NT's KfLowerIrql.
    virtual uint8_t irql() const = 0;
    virtual void set_irql(uint8_t irql) = 0;

    // Interrupts (KERNEL_SHIM.md section 9a). The shim keeps the KINTERRUPT objects in guest memory and the
    // connected/enabled table per bus interrupt level (Kernel::interrupt_object); the scheduler side owns the device
    // line levels and calls the guest ISR at a scheduler service point. The shim calls this after any change to
    // the table for `level` (KeConnectInterrupt, KeDisconnectInterrupt, HalEnable/DisableSystemInterrupt), so a line
    // that is already asserted is delivered once it becomes connected and enabled.
    virtual void interrupt_changed(uint32_t level) { (void)level; }

    // Deferred host work (overlapped file I/O, ADR 0030 (m), docs/architecture/IO_PREFETCH.md). defer() runs fn(ctx)
    // once on the scheduler's thread of control, in dispatch context (no guest thread runs meanwhile), when the guest
    // clock has advanced by delay_100ns (0 = at the next service point). The moment is a function of guest time only,
    // so a run that completes reads this way still replays bit for bit on the simulated clock; fn may block on host
    // work (the I/O worker), which the simulated clock does not see. False when unsupported (the caller completes the
    // work synchronously instead).
    virtual bool supports_defer() const { return false; }
    virtual bool defer(int64_t delay_100ns, void (*fn)(void* ctx), void* ctx) {
        (void)delay_100ns, (void)fn, (void)ctx;
        return false;
    }
    // Queues a user-mode APC to guest thread `tid`: fn(ctx) runs on that thread the next time it waits alertably
    // (the wait then returns STATUS_USER_APC), and may call guest code there. False when unsupported.
    virtual bool queue_user_apc(uint32_t tid, void (*fn)(void* ctx), void* ctx) {
        (void)tid, (void)fn, (void)ctx;
        return false;
    }
};

}  // namespace ngb::kshim
