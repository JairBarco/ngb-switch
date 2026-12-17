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
//   - base-priority increments (KeSetBasePriorityThread) mapped to scheduler levels;
//   - device interrupt lines (src/devices IrqSink) delivered to the guest ISR connected with KeConnectInterrupt, at a
//     scheduler service point, then the DPCs the ISR queued (KSHIM_SCHED_GLUE.md section 5a).
// One guest CPU: every call happens on the scheduler's single thread of control; nothing here is thread safe, except
// set_line()/irq_sink(), which are lock-free and async-signal-safe (the MMIO fault handler may call them).
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "guest_context.h"
#include "irq.hpp"  // src/devices: the device side of the interrupt lines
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
    uint64_t isrs_run = 0;        // guest ISR calls
    uint64_t isrs_unclaimed = 0;  // the ISR returned FALSE (not its device)
    uint64_t irqs_spurious = 0;   // the line dropped again before the service point (level semantics: nothing to do)
    uint64_t irqs_masked = 0;     // asserted while no ISR was connected and enabled (delivered once one is)
    uint64_t irq_storms = 0;      // a level-sensitive ISR left its line asserted kStormLimit times in a row
    uint64_t raised_waits = 0;    // blocking waits/delays at IRQL >= DISPATCH_LEVEL (NT bug-checks; blocked anyway)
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
    bool in_dpc() const override { return in_dpc_; }
    void interrupt_changed(uint32_t level) override;
    uint8_t irql() const override { return s_.irql(); }
    void set_irql(uint8_t irql) override;
    // Overlapped file I/O completion (ADR 0030 (m)): a scheduler DPC (delay 0) or one-shot timer runs fn in dispatch
    // context; user APCs go through the scheduler's alertable-wait delivery on the target thread.
    bool supports_defer() const override { return true; }
    bool defer(int64_t delay_100ns, void (*fn)(void* ctx), void* ctx) override;
    bool queue_user_apc(uint32_t tid, void (*fn)(void* ctx), void* ctx) override;

    // ---- device interrupt lines (RENDERER.md section 18.4, KSHIM_SCHED_GLUE.md section 5a) ----
    // The sink the device models drive (XboxDevices::set_irq_sink). Maps each IrqSource to its Xbox bus interrupt
    // level: NV2A 3, APU 5, ACI (AC97) 6 (Cxbx-Reloaded EmuKrnlHal.cpp IRQNames, taken from Xbox Linux, (1)).
    dev::IrqSink& irq_sink() { return sink_; }
    static uint32_t bus_level(dev::IrqSource src);
    // Level of bus line `level` (0..Kernel::kMaxBusLevel). A rising edge posts the scheduler interrupt; the guest ISR
    // runs at the next service point, never inside this call. Lock-free, allocation-free, async-signal-safe, and callable
    // from any host thread (ADR 0033: the NV2A pusher thread raises its interrupts through it; the device lock
    // serialises the calls, so levels are never reordered). After the pusher unlocks, the boot calls
    // Scheduler::wake_idle() (PusherOptions::on_irq_changed) so a host-clock dispatcher notices.
    void set_line(uint32_t level, bool asserted);
    bool line(uint32_t level) const { return level < 32 && (lines_.load(std::memory_order_acquire) >> level) & 1; }
    // A level-sensitive ISR that returns with its line still asserted is called again in the same service pass, as
    // the hardware would re-interrupt; after this many calls in a row the adapter reports a storm and stops
    // re-delivering until the line rises again (the console would hang instead).
    static constexpr uint32_t kStormLimit = 16;

    // ---- introspection (tests, diagnostics) ----
    const GlueStats& stats() const { return stats_; }
    size_t live_threads() const { return threads_.size(); }  // thread records (until the thread object is deleted)
    size_t live_timers() const { return timers_.size(); }    // armed KTIMERs
    size_t queued_dpcs() const { return dpcs_.size(); }
    size_t wait_lists() const { return lists_.size(); }      // keys with blocked waiters
    const ngb_guest_ctx* dpc_context() const { return dpc_ctx_.get(); }
    const ngb_guest_ctx* context_of(uint32_t tid) const;
    sched::Scheduler& scheduler() { return s_; }
    // Diagnostics (local logs only: holds guest addresses). wait_dump(): every guest thread with its scheduler state,
    // priority, and the dispatcher objects it waits on (type and SignalState read from guest memory, current waiter
    // count, and, with the signal trace on, how often and by whom each was last signalled), then timer/DPC/wait
    // counts and the most signalled objects. The signal trace costs a map update per signal: off by default.
    std::string wait_dump() const;
    void set_signal_trace(bool on) { trace_signals_ = on; }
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
    void enter_service_ctx(const ngb_guest_ctx* interrupted);
    static void isr_entry(void* ctx, uint32_t vector);
    void run_isr(uint32_t level);
    struct LineSink final : dev::IrqSink {
        explicit LineSink(SchedAdapter* a) : adapter(a) {}
        void set_level(dev::IrqSource src, bool asserted) override { adapter->set_line(bus_level(src), asserted); }
        SchedAdapter* adapter;
    };
    uint32_t call_guest(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t n);
    void error(const std::string& m) const;

    sched::Scheduler& s_;
    IGuestCalls& calls_;
    GlueConfig cfg_;
    kshim::Kernel* k_ = nullptr;
    GlueStats stats_;
    std::map<uint32_t, std::unique_ptr<ThreadRec>> threads_;        // by scheduler handle (= sched_iface tid)
    struct SignalRec {
        uint64_t count = 0;
        uint32_t by = 0;  // scheduler thread handle, or kByDpc / kByDispatch
        int64_t at_ns = 0;
    };
    static constexpr uint32_t kByDpc = 0xFFFFFFFFu, kByDispatch = 0xFFFFFFFEu;
    bool trace_signals_ = false;
    std::map<uint32_t, SignalRec> signal_trace_;
    std::map<uint32_t, std::vector<Waiter*>> lists_;                // dispatcher key -> blocked waiters, FIFO
    std::map<uint32_t, std::unique_ptr<TimerRec>> timers_;          // KTIMER VA -> armed scheduler timer
    // Records retired while a service pass may still hold their callback (a timer DPC queued behind a guest DPC that
    // cancels it). Freed at the next call outside dispatch context, when no timer callback can be pending.
    std::vector<std::unique_ptr<TimerRec>> retired_;
    struct DeferRec {
        SchedAdapter* self;
        uint32_t handle;
        void (*fn)(void*);
        void* ctx;
    };
    std::set<DeferRec*> defers_;  // armed defer() timers (each frees itself when it fires; detach frees the rest)
    std::map<uint32_t, uint64_t> dpcs_;                             // KDPC VA -> sequence of the live queueing
    uint64_t dpc_seq_ = 0, wait_serial_ = 0;
    std::unique_ptr<ngb_guest_ctx> dpc_ctx_;
    uint32_t dpc_stack_top_ = 0, dpc_stack_limit_ = 0;
    const ThreadRec* acting_for_ = nullptr;  // satisfy() runs try_satisfy in the waiter's identity
    bool in_dpc_ = false;                    // a guest DPC routine is running (KeIsExecutingDpc)
    void note_raised_wait(const char* what);
    LineSink sink_{this};
    std::atomic<uint32_t> lines_{0};         // asserted bus lines, bit per level (written from any context)
    uint32_t redelivery_ = 0;                // levels re-posted by run_isr (dispatch context only)
    uint32_t storm_[kshim::Kernel::kMaxBusLevel + 1] = {};
};

}  // namespace ngb::glue
