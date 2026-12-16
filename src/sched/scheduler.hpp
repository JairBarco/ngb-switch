// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic guest-thread scheduler: one virtual CPU, Xbox/NT semantics, cooperative switching with preemption
// points. Design: docs/architecture/SCHEDULER.md, decision: docs/adr/0014-guest-thread-scheduler.md.
//
// Rules it implements (all on one host thread of control, whatever the fiber backend):
//   - strict priority 0..31; a thread readied above the running one runs at once if the readying was a guest kernel
//     call (inside that call), or at the next preemption point if it came from a timer, DPC or interrupt;
//   - FIFO among equals; a preempted thread goes back to the head of its level, a thread whose quantum ended to the
//     tail; equal-priority round robin by quantum, measured on the guest clock;
//   - starvation rule of the PC port (NG vcpu.c): a thread ready for starve_ns gets the CPU for one quantum;
//   - events (notification/synchronization), semaphores, mutants (recursive, abandoned on owner exit), timers
//     (one-shot/periodic, optional DPC), thread objects, critical sections, wait-any/wait-all with timeouts,
//     alertable waits with user APCs, kernel APCs, DPCs, interrupts with ISRs, suspend/resume.
//   - Simulated clock: time advances only with guest work (checkpoints x ns_per_checkpoint, consume()) and idle jumps
//     to the next deadline, so a run is a pure function of the program and the config: traces replay bit for bit.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "fiber.hpp"
#include "ngb_sched.h"
#include "trace.hpp"

namespace ngb::sched {

enum class ClockMode { Simulated, Host };

struct Config {
    BackendKind backend = backend_available(BackendKind::Asm) ? BackendKind::Asm : BackendKind::Threads;
    ClockMode clock = ClockMode::Simulated;
    int32_t poll_interval = 64;             // checkpoints between two slow paths (timers, interrupts, quantum)
    int64_t ns_per_checkpoint = 100;        // simulated guest time charged per checkpoint
    int64_t quantum_ns = 10'000'000;        // NG vcpu.c VCPU_QUANTUM_MS
    int64_t starve_ns = 50'000'000;         // NG vcpu.c default RECOMP_VCPU_STARVE_MS; 0 disables the rule
    bool preempted_to_front = true;         // NT: a preempted thread keeps its place at the head of its level
    bool wait_increments = false;           // honour KeSetEvent/KeReleaseSemaphore priority increments (NT boost)
    std::size_t default_stack = 256 * 1024;
    int64_t time_limit_ns = -1;             // run() returns TimeLimit once the guest clock reaches it (-1 = none)
    int64_t host_idle_deadlock_ns = 2'000'000'000;  // host clock: idle with nothing pending this long = deadlock
    uint32_t max_threads = 256;
    bool trace = false;
    // Called on the incoming guest thread every time it gets the CPU (first run, and after every switch back to it),
    // with the pointer set by set_thread_user(). The kernel-shim glue uses it to swap the guest register-state pointer
    // (ADR 0017, SCHEDULER.md section 9 S1). Must not call back into the scheduler. nullptr = no hook.
    void (*on_switch_in)(void* thread_user) = nullptr;
};

enum class RunResult { AllExited, Deadlock, TimeLimit, Stopped, Error };
const char* to_string(RunResult r);

enum class ThreadState : uint8_t { Initialized, Ready, Running, Waiting, Suspended, Terminated };
const char* to_string(ThreadState s);

struct Stats {
    uint64_t switches = 0;
    uint64_t switches_by_reason[static_cast<int>(Reason::Count)] = {};
    uint64_t slow_polls = 0;          // checkpoint slow paths taken
    uint64_t services = 0;            // interrupt/timer/DPC service passes
    uint64_t dpcs = 0, isrs = 0, timers_fired = 0, apcs = 0;
    uint64_t spin_waits = 0, spin_wakes = 0;  // spin_wait() calls; of those, woken early by a delivery
    int64_t idle_ns = 0;
    int64_t max_ready_latency_ns = 0;     // readied -> running, any reason
    int64_t max_async_latency_ns = 0;     // readied by timer/DPC/ISR above the running thread -> running
    int64_t max_timer_lateness_ns = 0;    // timer due -> processed
};

class Scheduler {
public:
    explicit Scheduler(const Config& cfg = Config());
    ~Scheduler();
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    static Scheduler* active();  // the scheduler whose run() is executing (the C API acts on it)
    const Config& config() const { return cfg_; }
    bool ok() const { return backend_ != nullptr; }

    // Runs the dispatcher on the calling host thread until every guest thread exited, a deadlock, the time limit or
    // a stop request. Threads still alive afterwards stay inspectable until shutdown() (or the destructor).
    RunResult run();
    void request_stop();
    void shutdown();

    // ---- threads ----
    ngb_status create_thread(ngb_sched_entry entry, void* arg, int priority, std::size_t stack_size, uint32_t flags,
                             ngb_handle* out, const char* name = nullptr);
    ngb_status create_thread(std::function<void()> fn, int priority, ngb_handle* out, const char* name = nullptr,
                             uint32_t flags = 0);
    [[noreturn]] void exit_thread(int32_t status);
    ngb_handle current_thread() const;
    int get_priority(ngb_handle t) const;
    int get_base_priority(ngb_handle t) const;
    ngb_status set_priority(ngb_handle t, int priority, int* old_priority);
    ngb_status set_base_priority(ngb_handle t, int priority, int* old_base);
    ngb_status suspend_thread(ngb_handle t, uint32_t* previous);
    ngb_status resume_thread(ngb_handle t, uint32_t* previous);
    ngb_status alert_thread(ngb_handle t);
    ThreadState thread_state(ngb_handle t) const;
    int32_t exit_status(ngb_handle t) const;
    uint32_t trace_id(ngb_handle t) const;  // the id used in traces (creation order, from 1)
    int64_t thread_runtime_ns(ngb_handle t) const;
    // Opaque per-thread pointer owned by the caller (the glue's guest context); passed to Config::on_switch_in.
    ngb_status set_thread_user(ngb_handle t, void* user);
    void* thread_user(ngb_handle t) const;

    // ---- objects ----
    ngb_status create_event(bool notification, bool initial, ngb_handle* out);
    ngb_status set_event(ngb_handle e, int increment, int32_t* previous);
    ngb_status reset_event(ngb_handle e, int32_t* previous);
    ngb_status pulse_event(ngb_handle e, int increment, int32_t* previous);
    ngb_status create_semaphore(int32_t initial, int32_t limit, ngb_handle* out);
    ngb_status release_semaphore(ngb_handle s, int32_t count, int increment, int32_t* previous);
    ngb_status create_mutant(bool initial_owner, ngb_handle* out);
    ngb_status release_mutant(ngb_handle m, int32_t* previous);
    ngb_status create_timer(bool notification, ngb_handle* out);
    // due: < 0 relative, >= 0 absolute (100 ns units); period in ms (0 = one-shot).
    ngb_status set_timer(ngb_handle t, int64_t due_100ns, int32_t period_ms, ngb_sched_dpc_fn dpc, void* ctx,
                         int* was_set);
    ngb_status set_timer_ns(ngb_handle t, int64_t due_ns_from_now, int64_t period_ns, ngb_sched_dpc_fn dpc, void* ctx);
    ngb_status cancel_timer(ngb_handle t, int* was_set);
    ngb_status close(ngb_handle h);
    int32_t signal_state(ngb_handle h) const;  // event/timer 0/1, semaphore count, mutant 1 = free, thread 1 = exited

    // ---- waits ----
    ngb_status wait(ngb_handle h, bool alertable, const int64_t* timeout_100ns);
    ngb_status wait_multiple(const ngb_handle* hs, uint32_t n, bool wait_all, bool alertable,
                             const int64_t* timeout_100ns);
    ngb_status wait_ns(ngb_handle h, int64_t timeout_ns);  // convenience: relative timeout in ns, < 0 = infinite
    ngb_status signal_and_wait(ngb_handle signal, ngb_handle wait, bool alertable, const int64_t* timeout_100ns);
    ngb_status delay(bool alertable, int64_t interval_100ns);
    ngb_status sleep_ns(int64_t ns);
    ngb_status yield();
    // Busy-wait pause (a lifted RECOMP_SPIN back edge, ADR 0023): block the caller until something can change what it
    // polls. It wakes at the next service pass that delivers an interrupt, a timer or a DPC, or after max_ns. When no
    // other thread is ready, nothing in the guest can run before the next timer deadline or interrupt, so max_ns
    // extends to that deadline (one hop instead of a chain of max_ns delays). Not alertable.
    ngb_status spin_wait(int64_t max_ns);

    // ---- critical sections ----
    void cs_init(ngb_sched_critical_section* cs);
    void cs_enter(ngb_sched_critical_section* cs);
    bool cs_try_enter(ngb_sched_critical_section* cs);
    void cs_leave(ngb_sched_critical_section* cs);
    void cs_delete(ngb_sched_critical_section* cs);

    // ---- deferred work ----
    ngb_status queue_dpc(ngb_sched_dpc_fn fn, void* ctx);
    ngb_status queue_dpc(std::function<void()> fn);
    ngb_status queue_apc(ngb_handle t, ngb_sched_apc_fn fn, void* ctx, void* a1, void* a2, bool user_mode);
    ngb_status connect_interrupt(uint32_t vector, ngb_sched_isr_fn isr, void* ctx);
    void raise_interrupt(uint32_t vector);  // any host thread
    // Marks `vector` pending with one atomic OR and nothing else: no lock, no allocation, no wake of an idle
    // host-clock dispatcher. Async-signal-safe, so a device model may call it from the MMIO fault handler or from a
    // scheduler callback on the thread running guest code. The ISR runs at the next service point (kernel entry or
    // exit, checkpoint slow path, the dispatcher loop), never inside this call. Re-posting a vector from its own ISR
    // runs it again in the same service pass (a level-triggered line still asserted).
    void post_interrupt(uint32_t vector) {
        if (vector < 64) irq_pending_.fetch_or(uint64_t(1) << vector, std::memory_order_release);
    }

    // ---- clock and preemption points ----
    int64_t now_ns() const { return now_; }
    void consume(int64_t ns);
    void checkpoint_slow();

    // ---- introspection ----
    TraceRecorder& trace() { return trace_; }
    const TraceRecorder& trace() const { return trace_; }
    const Stats& stats() const { return stats_; }
    std::string deadlock_report() const;
    bool in_dispatch_context() const { return in_service_ > 0; }

    struct Thread;
    struct Object;
    struct WaitBlock;

private:
    struct TimerEntry {
        int64_t deadline;
        uint64_t seq;
        uint32_t index;   // object slot or thread slot
        uint32_t gen;
        bool is_wait_timeout;
    };
    struct Dpc {
        ngb_sched_dpc_fn fn;
        void* ctx;
        std::function<void()> f;
    };

    ngb_status create_thread_impl(std::function<void()> fn, ngb_sched_entry entry, void* arg, int priority,
                                  std::size_t stack_size, uint32_t flags, ngb_handle* out, const char* name);
    // object table
    Object* lookup(ngb_handle h) const;
    Object* lookup_type(ngb_handle h, int type, ngb_status* st) const;
    ngb_status alloc_object(int type, Object** out, ngb_handle* h);
    void release_ref(Object* o);
    Thread* thread_of(ngb_handle h) const;

    // kernel entry/exit
    void enter();
    void leave();
    void account();
    void service();
    bool service_due() const;

    // scheduling core
    void make_ready(Thread* t, int increment, bool async);
    void rq_insert(Thread* t, bool front);
    void rq_remove(Thread* t);
    Thread* best_ready() const;
    Thread* starved_ready();
    Thread* pick_for_block();
    void preempt_check();
    void quantum_end();
    void block_current(Reason r);
    void switch_to(Thread* next, Reason r);
    void after_switch_in();
    void terminate_current(int32_t status);
    void reap_zombies();
    static void trampoline(void* p);

    // waits
    bool is_signaled_for(const Object* o, const Thread* t) const;
    bool acquire(Object* o, Thread* t);  // returns true if a mutant was abandoned
    void signal_waiters(Object* o, int increment);
    void complete_wait(Thread* t, ngb_status status, int increment);
    void unlink_wait(Thread* t);
    ngb_status do_wait(Object** objs, uint32_t n, bool wait_all, bool alertable, int64_t deadline, bool is_delay);
    void deliver_user_apcs(Thread* t);
    void deliver_kernel_apcs(Thread* t);
    int64_t deadline_from_100ns(const int64_t* timeout_100ns) const;  // -1 = infinite

    // timers
    void timer_push(int64_t deadline, uint32_t index, uint32_t gen, bool is_wait_timeout);
    void expire_timers();
    int64_t next_deadline();

    // priorities
    void set_prio_internal(Thread* t, int prio, Reason r);
    void trace_add(TraceKind k, const Thread* t, uint32_t other, int prio, int prio_other, Reason r, int64_t value);
    uint32_t tid(const Thread* t) const;

    Config cfg_;
    std::unique_ptr<FiberBackend> backend_;
    std::vector<std::unique_ptr<Object>> objects_;
    std::vector<uint32_t> free_objects_;
    std::vector<std::unique_ptr<Thread>> threads_;
    std::vector<Thread*> zombies_;
    Thread* current_ = nullptr;
    Thread* rq_head_[NGB_PRIORITY_LEVELS] = {};
    Thread* rq_tail_[NGB_PRIORITY_LEVELS] = {};
    uint32_t rq_bitmap_ = 0;
    std::vector<TimerEntry> timers_;
    uint64_t timer_seq_ = 0;
    std::vector<Dpc> dpcs_;
    uint64_t dpc_seq_ = 0;
    struct Isr { ngb_sched_isr_fn fn = nullptr; void* ctx = nullptr; };
    Isr isrs_[64];
    std::atomic<uint64_t> irq_pending_{0};
    Thread* spin_waiter_ = nullptr;  // the thread blocked in spin_wait(), woken by the next delivery in service()
    std::atomic<bool> stop_requested_{false};
    int64_t now_ = 0;
    int64_t host_t0_ = 0;
    int64_t next_starve_check_ = 0;
    uint32_t live_threads_ = 0;
    int in_service_ = 0;
    bool need_resched_ = false;
    bool running_ = false;
    bool shutting_down_ = false;
    bool time_limit_hit_ = false;
    TraceRecorder trace_;
    Stats stats_;
    struct IdleWait;
    std::unique_ptr<IdleWait> idle_;
};

}  // namespace ngb::sched
