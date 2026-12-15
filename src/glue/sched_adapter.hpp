// SPDX-License-Identifier: GPL-3.0-or-later
// The glue between the kernel shim (src/kshim, ADR 0015) and the guest-thread scheduler (src/sched, ADR 0014):
// SchedAdapter implements kshim's ISched (sched_iface.h) on top of ngb::sched::Scheduler. Design and the mapping of
// every forwarded export: docs/architecture/KSHIM_SCHED_GLUE.md; decision: docs/adr/0017-kshim-sched-glue.md.
//
// What it adds on top of the two halves:
//   - waits on guest dispatcher objects (state in guest memory, IWaitTarget) with NT semantics: per-object FIFO wait
//     lists kept here; the signaller satisfies waiters in FIFO order (consuming the object on their behalf, as NT's
//     KiWaitTest does) and wakes each through its private scheduler event. Pulses, wait-all atomicity, timeouts and
//     alertable waits fall out of that;
//   - guest threads: a guest stack (MmCreateKernelStack) with the TLS block and a TIB block at its top, a per-thread
//     ngb_guest_ctx (guest_context.h, ADR 0017 S1), the start-routine convention, exit with the thread object
//     signalled, a reference on the thread object for the thread's life;
//   - KTIMERs as scheduler timers that signal guest memory and queue the timer's KDPC; KDPCs run guest routines in
//     DPC context (own guest stack, IRQL DISPATCH_LEVEL);
//   - base-priority increments (KeSetBasePriorityThread) mapped to scheduler levels.
// One guest CPU: every call happens on the scheduler's single thread of control; nothing here is thread safe.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "guest_context.h"
#include "kernel.hpp"
#include "scheduler.hpp"

namespace ngb::glue {

using kshim::NTSTATUS_;

// How the runtime enters guest code. The recompiler implements it (guest VA -> recompiled function, arguments pushed
// on the guest stack at ctx.esp, stdcall); tests implement it with a table of C++ functions. `ctx` is also
// ngb_guest_cur for the duration of the call. Returns eax.
class IGuestCalls {
public:
    virtual ~IGuestCalls() = default;
    virtual uint32_t call(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t nargs) = 0;
};

struct GlueConfig {
    uint32_t default_stack = 0x10000;  // guest stack when ThreadStart::stack_size is 0 (unverified Xbox default)
    uint32_t dpc_stack = 0x4000;       // guest stack of the DPC context
    int32_t process_base = 8;          // NT base priority the increments are relative to (unverified for the Xbox)
};

struct GlueStats {
    uint64_t threads_created = 0, threads_exited = 0;
    uint64_t waits = 0, waits_blocked = 0, waits_satisfied_by_signal = 0, waits_timed_out = 0;
    uint64_t waits_spurious_wakes = 0;  // woken without the object satisfied (not expected): retried, counted here
    uint64_t timers_fired = 0, dpcs_run = 0, dpcs_removed = 0;
};

class SchedAdapter final : public kshim::ISched {
public:
    // The scheduler must have been constructed with a config passed through configure() (switch hook installed).
    SchedAdapter(sched::Scheduler& s, IGuestCalls& calls, const GlueConfig& cfg = GlueConfig());
    ~SchedAdapter() override;
    SchedAdapter(const SchedAdapter&) = delete;
    SchedAdapter& operator=(const SchedAdapter&) = delete;

    static sched::Config configure(sched::Config c);  // installs the ngb_guest_cur switch hook

    // The Kernel is constructed with *this as its ISched; attach it before any guest code runs, detach before the
    // Kernel is destroyed (frees what threads that never exited still hold). attach() allocates the DPC context.
    // LIFETIME: the Scheduler passed to the constructor must outlive this adapter, or detach() must have run before
    // the Scheduler is destroyed: detach() (and so the destructor of an attached adapter) calls Scheduler::shutdown()
    // and closes scheduler handles. After detach() the destructor no longer touches the Scheduler.
    bool attach(kshim::Kernel& k);
    void detach();

    // Creates a guest thread through PsCreateSystemThreadEx (so it has a thread object and a handle), the way the
    // loader starts the title's entry point. The handle is the caller's to close.
    NTSTATUS_ start_thread(uint32_t routine, uint32_t context, uint32_t& handle, bool suspended = false);

    // ---- ISched ----
    uint64_t interrupt_time() const override;
    uint32_t current_thread() const override;
    uint32_t current_thread_object() const override;
    NTSTATUS_ create_thread(const kshim::ThreadStart& start, uint32_t& thread_id) override;
    void exit_thread(NTSTATUS_ status) override;
    NTSTATUS_ suspend_thread(uint32_t tid, uint32_t& previous_count) override;
    NTSTATUS_ resume_thread(uint32_t tid, uint32_t& previous_count) override;
    void abandon_thread(uint32_t tid) override;
    int32_t set_priority(uint32_t tid, int32_t priority) override;
    int32_t priority(uint32_t tid) const override;
    int32_t set_base_priority(uint32_t tid, int32_t increment) override;
    int32_t base_priority(uint32_t tid) const override;
    void yield() override { (void)yield_execution(); }
    NTSTATUS_ yield_execution() override;
    NTSTATUS_ delay(int64_t interval, bool alertable) override;
    void stall_us(uint32_t microseconds) override;
    NTSTATUS_ wait(kshim::IWaitTarget& target, const uint32_t* keys, uint32_t count, bool wait_all, bool alertable,
                   const int64_t* timeout) override;
    void signalled(uint32_t key) override;
    bool set_timer(uint32_t timer, int64_t due, int32_t period_ms, uint32_t dpc) override;
    bool cancel_timer(uint32_t timer) override;
    bool queue_dpc(uint32_t dpc, uint32_t arg1, uint32_t arg2) override;
    bool remove_dpc(uint32_t dpc) override;

    // ---- introspection (tests, diagnostics) ----
    const GlueStats& stats() const { return stats_; }
    size_t live_threads() const { return threads_.size(); }  // thread records (until the thread object is deleted)
    size_t live_timers() const { return timers_.size(); }    // armed KTIMERs
    size_t queued_dpcs() const { return dpcs_.size(); }
    size_t wait_lists() const { return lists_.size(); }      // keys with blocked waiters
    const ngb_guest_ctx* dpc_context() const { return dpc_ctx_.get(); }
    const ngb_guest_ctx* context_of(uint32_t tid) const;
    sched::Scheduler& scheduler() { return s_; }
    // Maps a base-priority increment to a scheduler level (process base + increment, saturating to 1..15).
    int level_for_increment(int32_t increment) const;

private:
    struct ThreadRec;
    struct Waiter;
    struct TimerRec;

    ThreadRec* rec_of(uint32_t tid) const;
    ThreadRec* current_rec() const;
    void thread_body(ThreadRec* r);
    void release_thread_memory(ThreadRec* r);
    void on_thread_object_deleted(uint32_t tid);
    bool satisfy(Waiter& w, uint32_t key);
    void unregister(Waiter& w);
    static void timer_fired(void* ctx);
    void on_timer(TimerRec* t);
    void retire_timer(uint32_t va);  // close + forget an armed KTIMER (deferred free in dispatch context)
    void purge_timers();
    void run_dpc(uint32_t dpc, uint64_t seq, uint32_t a1, uint32_t a2);
    uint32_t call_guest(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t n);
    void error(const std::string& m) const;

    sched::Scheduler& s_;
    IGuestCalls& calls_;
    GlueConfig cfg_;
    kshim::Kernel* k_ = nullptr;
    GlueStats stats_;
    std::map<uint32_t, std::unique_ptr<ThreadRec>> threads_;        // by scheduler handle (= sched_iface tid)
    std::map<uint32_t, std::vector<Waiter*>> lists_;                // dispatcher key -> blocked waiters, FIFO
    std::map<uint32_t, std::unique_ptr<TimerRec>> timers_;          // KTIMER VA -> armed scheduler timer
    // Records retired while a service pass may still hold their callback (a timer DPC queued behind a guest DPC that
    // cancels it). Freed at the next call outside dispatch context, when no timer callback can be pending.
    std::vector<std::unique_ptr<TimerRec>> retired_;
    std::map<uint32_t, uint64_t> dpcs_;                             // KDPC VA -> sequence of the live queueing
    uint64_t dpc_seq_ = 0, wait_serial_ = 0;
    std::unique_ptr<ngb_guest_ctx> dpc_ctx_;
    uint32_t dpc_stack_top_ = 0, dpc_stack_limit_ = 0;
    const ThreadRec* acting_for_ = nullptr;  // satisfy() runs try_satisfy in the waiter's identity
};

}  // namespace ngb::glue
