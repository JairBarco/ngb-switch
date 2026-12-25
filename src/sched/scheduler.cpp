// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic guest-thread scheduler. See scheduler.hpp for the rules and docs/architecture/SCHEDULER.md for the
// design and the reasoning behind each choice.
#include "scheduler.hpp"

#include "../platform/prof_hooks.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#define NGB_SCHED_EXC 1
#else
#define NGB_SCHED_EXC 0
#endif

extern "C" {
int32_t ngb_sched_poll_budget = 1 << 30;
}

namespace ngb::sched {

namespace {
Scheduler* g_active = nullptr;
constexpr int64_t kInf = INT64_MAX;
constexpr ngb_status kStatusNoYieldPerformed = 0x40000024;
constexpr ngb_status kStatusSuspendCountExceeded = static_cast<ngb_status>(0xC000004A);
constexpr ngb_status kStatusInvalidParameterMix = static_cast<ngb_status>(0xC0000030);
enum ObjType : int { OT_Free = 0, OT_Event, OT_Semaphore, OT_Mutant, OT_Timer, OT_Thread };

#if NGB_SCHED_EXC
struct ThreadExit { int32_t status; };
struct ThreadKill {};
#endif

int64_t host_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[noreturn]] void fatal(const char* what) {
    std::fprintf(stderr, "ngb-sched: fatal: %s\n", what);
    std::abort();
}
}  // namespace

const char* to_string(RunResult r) {
    switch (r) {
        case RunResult::AllExited: return "all-exited";
        case RunResult::Deadlock: return "deadlock";
        case RunResult::TimeLimit: return "time-limit";
        case RunResult::Stopped: return "stopped";
        case RunResult::Error: return "error";
    }
    return "?";
}

const char* to_string(ThreadState s) {
    static const char* const n[] = {"initialized", "ready", "running", "waiting", "suspended", "terminated"};
    return n[static_cast<int>(s)];
}

// ---------------------------------------------------------------------------------------------------------------------
// Internal structures
// ---------------------------------------------------------------------------------------------------------------------
struct Scheduler::WaitBlock {
    Thread* thread = nullptr;
    Object* obj = nullptr;
    WaitBlock* next = nullptr;
    WaitBlock* prev = nullptr;
    uint8_t index = 0;
};

struct Scheduler::Object {
    int type = OT_Free;
    uint16_t gen = 1;
    uint32_t slot = 0;
    int refs = 0;
    bool handle_open = false;
    int32_t signal = 0;        // event/timer/thread: 0/1; semaphore: count; mutant: unused (owner/recursion)
    bool notification = false; // event/timer: manual reset
    int32_t limit = 0;         // semaphore
    Thread* owner = nullptr;   // mutant
    int32_t recursion = 0;     // mutant
    bool abandoned = false;    // mutant
    Object* own_next = nullptr;
    Object* own_prev = nullptr;
    WaitBlock* wh = nullptr;   // waiters, FIFO
    WaitBlock* wt = nullptr;
    // timer
    bool timer_set = false;
    uint32_t timer_gen = 0;
    int64_t period_ns = 0;
    ngb_sched_dpc_fn dpc = nullptr;
    void* dpc_ctx = nullptr;
    bool timer_device = false;  // set_device_timer_ns: the callback runs at clock level, not as a DPC
    // thread object
    Thread* thread = nullptr;
};

struct Apc {
    ngb_sched_apc_fn fn;
    void* ctx;
    void* a1;
    void* a2;
};

struct Scheduler::Thread {
    Scheduler* sched = nullptr;
    uint32_t id = 0;     // trace id (creation order, from 1)
    uint32_t slot = 0;   // index in threads_
    Object* obj = nullptr;
    ngb_handle handle = 0;
    ThreadState state = ThreadState::Initialized;
    int base = 8;
    int prio = 8;
    bool ready_async = false;
    int64_t quantum_left = 0;
    int64_t ready_since = 0;
    Thread* rq_next = nullptr;
    Thread* rq_prev = nullptr;
    bool in_rq = false;
    WaitBlock wb[NGB_MAXIMUM_WAIT_OBJECTS];
    uint32_t wait_n = 0;
    bool wait_all = false;
    bool alertable = false;
    bool in_wait = false;
    bool is_delay = false;
    ngb_status wait_status = 0;
    uint32_t timeout_gen = 0;
    bool timeout_armed = false;
    uint32_t suspend_count = 0;
    bool alerted = false;
    std::vector<Apc> user_apcs;
    std::vector<Apc> kernel_apcs;
    Object* owned = nullptr;  // mutants owned (list via own_next/own_prev)
    Fiber* fiber = nullptr;
    ngb_sched_entry entry = nullptr;
    void* arg = nullptr;
    std::function<void()> fn;
    int32_t exit_status = 0;
    bool killed = false;
    bool started = false;
    int64_t runtime = 0;
    void* user = nullptr;  // set_thread_user (Config::on_switch_in)
    uint8_t irql = 0;      // the IRQL it runs at, saved while another thread has the CPU
};

struct Scheduler::IdleWait {
    std::mutex m;
    std::condition_variable cv;
};

// ---------------------------------------------------------------------------------------------------------------------
// Construction, run loop, shutdown
// ---------------------------------------------------------------------------------------------------------------------
Scheduler::Scheduler(const Config& cfg) : cfg_(cfg), idle_(new IdleWait) {
    if (cfg_.poll_interval < 1) cfg_.poll_interval = 1;
    if (cfg_.ns_per_checkpoint < 0) cfg_.ns_per_checkpoint = 0;
    if (cfg_.quantum_ns < 1) cfg_.quantum_ns = 1;
    if (cfg_.default_stack < 64 * 1024) cfg_.default_stack = 64 * 1024;
    if (cfg_.max_threads == 0) cfg_.max_threads = 1;
    for (uint8_t& v : vec_irql_) v = 255;
    backend_ = make_backend(cfg_.backend);
    trace_.enable(cfg_.trace);
    host_t0_ = host_now_ns();
    if (!g_active) g_active = this;
}

Scheduler::~Scheduler() {
    shutdown();
    if (g_active == this) g_active = nullptr;
}

Scheduler* Scheduler::active() { return g_active; }

void Scheduler::request_stop() {
    stop_requested_.store(true);
    if (current_) need_resched_ = true;
    { std::lock_guard<std::mutex> lk(idle_->m); }
    idle_->cv.notify_one();
}

RunResult Scheduler::run() {
    if (!backend_ || running_ || shutting_down_) return RunResult::Error;
    Scheduler* prev_active = g_active;
    g_active = this;
    running_ = true;
    stop_requested_.store(false);
    time_limit_hit_ = false;
    ngb_sched_poll_budget = cfg_.poll_interval;
    if (cfg_.clock == ClockMode::Host) host_t0_ = host_now_ns() - now_;
    RunResult res = RunResult::AllExited;
    for (;;) {
        reap_zombies();
        if (cfg_.clock == ClockMode::Host) now_ = std::max(now_, host_now_ns() - host_t0_);
        service();
        if (live_threads_ == 0) { res = RunResult::AllExited; break; }
        if (stop_requested_.load()) { res = RunResult::Stopped; break; }
        if (time_limit_hit_) { res = RunResult::TimeLimit; break; }
        Thread* n = pick_for_block();
        if (n) {
            switch_to(n, Reason::None);
            continue;
        }
        // Idle: nothing ready.
        int64_t d = next_deadline();
        const bool pending = work_deliverable();
        if (pending) continue;
        if (cfg_.clock == ClockMode::Simulated) {
            if (device_wait_step()) continue;  // a busy device on its own thread: wait in host time, guest time stays
            if (d == kInf) { res = RunResult::Deadlock; break; }
            if (cfg_.time_limit_ns >= 0) d = std::min(d, cfg_.time_limit_ns);
            if (d > now_) {
                stats_.idle_ns += d - now_;
                live_idle_ns_.fetch_add(d - now_, std::memory_order_relaxed);
                now_ = d;
            }
            continue;
        }
        // Host clock: sleep until the next deadline or an interrupt.
        if (cfg_.time_limit_ns >= 0) d = std::min(d, cfg_.time_limit_ns);
        const bool no_deadline = d == kInf;
        const int64_t wake = no_deadline ? now_ + cfg_.host_idle_deadlock_ns : d;
        const int64_t t_before = now_;
        {
            std::unique_lock<std::mutex> lk(idle_->m);
            const auto until = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(host_t0_ + wake));
            idle_->cv.wait_until(lk, until, [this] { return deliverable_irqs() != 0 || stop_requested_.load(); });
        }
        now_ = std::max(now_, host_now_ns() - host_t0_);
        stats_.idle_ns += now_ - t_before;
        live_idle_ns_.fetch_add(now_ - t_before, std::memory_order_relaxed);
        if (no_deadline && deliverable_irqs() == 0 && !stop_requested_.load() && now_ >= wake) {
            res = RunResult::Deadlock;
            break;
        }
    }
    reap_zombies();
    running_ = false;
    g_active = prev_active ? prev_active : this;
    return res;
}

void Scheduler::shutdown() {
    if (running_ || shutting_down_ || !backend_) return;
    shutting_down_ = true;
    for (auto& up : threads_) {
        Thread* t = up.get();
        if (t->state == ThreadState::Terminated || !t->fiber) continue;
        if (!t->started) {
            backend_->destroy(t->fiber);
            t->fiber = nullptr;
            t->state = ThreadState::Terminated;
            continue;
        }
#if NGB_SCHED_EXC
        // Resume it once so its stack unwinds (destructors run); it ends in terminate_current's kill path.
        t->killed = true;
        if (t->in_rq) rq_remove(t);
        current_ = t;
        backend_->switch_to(backend_->main_fiber(), t->fiber);
        current_ = nullptr;
#else
        // No exceptions (Switch build): the stack is dropped without unwinding.
        backend_->destroy(t->fiber);
        t->fiber = nullptr;
        t->state = ThreadState::Terminated;
#endif
    }
    reap_zombies();
}

void Scheduler::reap_zombies() {
    if (zombies_.empty()) return;
    std::vector<Thread*> z;
    z.swap(zombies_);
    for (Thread* t : z) {
        if (t == current_) { zombies_.push_back(t); continue; }
        if (t->fiber) backend_->destroy(t->fiber);
        t->fiber = nullptr;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Handles and objects
// ---------------------------------------------------------------------------------------------------------------------
ngb_status Scheduler::alloc_object(int type, Object** out, ngb_handle* h) {
    uint32_t slot;
    if (!free_objects_.empty()) {
        slot = free_objects_.back();
        free_objects_.pop_back();
    } else {
        if (objects_.size() >= 0xFFFE) return NGB_STATUS_NO_MEMORY;
        slot = static_cast<uint32_t>(objects_.size());
        objects_.emplace_back(new Object);
    }
    Object* o = objects_[slot].get();
    const uint16_t gen = o->gen;
    *o = Object();
    o->gen = gen;
    o->slot = slot;
    o->type = type;
    o->refs = 1;
    o->handle_open = true;
    *out = o;
    *h = (static_cast<uint32_t>(gen) << 16) | (slot + 1);
    return NGB_STATUS_SUCCESS;
}

Scheduler::Object* Scheduler::lookup(ngb_handle h) const {
    const uint32_t slot = (h & 0xFFFFu);
    if (slot == 0 || slot > objects_.size()) return nullptr;
    Object* o = objects_[slot - 1].get();
    if (o->type == OT_Free || !o->handle_open || o->gen != (h >> 16)) return nullptr;
    return o;
}

Scheduler::Object* Scheduler::lookup_type(ngb_handle h, int type, ngb_status* st) const {
    Object* o = lookup(h);
    if (!o) { *st = NGB_STATUS_INVALID_HANDLE; return nullptr; }
    if (o->type != type) { *st = NGB_STATUS_OBJECT_TYPE_MISMATCH; return nullptr; }
    *st = NGB_STATUS_SUCCESS;
    return o;
}

void Scheduler::release_ref(Object* o) {
    if (--o->refs > 0) return;
    if (o->type == OT_Thread && o->thread) o->thread->obj = nullptr;
    o->type = OT_Free;
    o->gen = static_cast<uint16_t>(o->gen + 1 == 0x10000 ? 1 : o->gen + 1);
    free_objects_.push_back(o->slot);
}

Scheduler::Thread* Scheduler::thread_of(ngb_handle h) const {
    Object* o = lookup(h);
    return (o && o->type == OT_Thread) ? o->thread : nullptr;
}

ngb_status Scheduler::close(ngb_handle h) {
    Object* o = lookup(h);
    if (!o) return NGB_STATUS_INVALID_HANDLE;
    if (o->type == OT_Timer) { o->timer_set = false; ++o->timer_gen; }
    o->handle_open = false;
    release_ref(o);
    return NGB_STATUS_SUCCESS;
}

int32_t Scheduler::signal_state(ngb_handle h) const {
    Object* o = lookup(h);
    if (!o) return 0;
    if (o->type == OT_Mutant) return o->owner ? 1 - o->recursion : 1;
    return o->signal;
}

// ---------------------------------------------------------------------------------------------------------------------
// Tracing helpers
// ---------------------------------------------------------------------------------------------------------------------
uint32_t Scheduler::tid(const Thread* t) const { return t ? t->id : 0; }

void Scheduler::trace_add(TraceKind k, const Thread* t, uint32_t other, int prio, int prio_other, Reason r,
                          int64_t value) {
    if (trace_.enabled()) trace_.add(now_, k, tid(t), other, prio, prio_other, r, value);
    // RC12 event trace (docs/perf/EVENT_TRACE.md): the same record on the host timebase, with the guest time beside it.
    // Off: one relaxed load. sub = kind, a = thread, b = value (wait status, readied-to-running latency, object count).
    if (ngb::etrace::on()) {
        ngb::etrace::event(ngb::etrace::kSched, static_cast<std::uint8_t>(k), tid(t), static_cast<std::uint64_t>(value),
                           static_cast<std::uint64_t>(now_), static_cast<std::uint16_t>(other));
        if (k == TraceKind::Switch) ngb::etrace::note_sched_latency(value);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Kernel entry/exit, time accounting, dispatch-level service
// ---------------------------------------------------------------------------------------------------------------------
void Scheduler::account() {
    if (!running_) {  // set-up calls before run(): no guest work to charge, and the budget may be another run's
        ngb_sched_poll_budget = cfg_.poll_interval;
        return;
    }
    int32_t used = cfg_.poll_interval - ngb_sched_poll_budget;
    if (used < 0) used = 0;
    ngb_sched_poll_budget = cfg_.poll_interval;
    int64_t delta;
    if (cfg_.clock == ClockMode::Simulated) {
        delta = static_cast<int64_t>(used) * cfg_.ns_per_checkpoint;
    } else {
        delta = host_now_ns() - host_t0_ - now_;
        if (delta < 0) delta = 0;
    }
    now_ += delta;
    if (current_) {
        current_->runtime += delta;
        current_->quantum_left -= delta;
    }
}

bool Scheduler::service_due() const {
    return (!timers_.empty() && timers_.front().deadline <= now_) || work_deliverable() || (cfg_.time_limit_ns >= 0 && now_ >= cfg_.time_limit_ns && !time_limit_hit_) ||
           stop_requested_.load(std::memory_order_relaxed);
}

void Scheduler::enter() {
    if (in_service_) return;
    account();
    if (service_due()) service();
}

void Scheduler::leave() {
    if (in_service_) return;
    if (current_ && !current_->kernel_apcs.empty()) deliver_kernel_apcs(current_);
    if (service_due()) service();
    preempt_check();
}

void Scheduler::service() {
    if (in_service_) return;
    ++in_service_;
    ++stats_.services;
    bool delivered = false;
    for (;;) {
        bool did = false;
        // Only vectors whose IRQL is above the current one; masked vectors stay pending until set_irql lowers it.
        const uint64_t mask = unmasked_;
        uint64_t irq = irq_pending_.fetch_and(~mask) & mask;
        while (irq) {
            const int v = __builtin_ctzll(irq);
            irq &= irq - 1;
            if (isrs_[v].fn) {
                ++stats_.isrs;
                trace_add(TraceKind::Isr, nullptr, 0, 0, 0, Reason::None, v);
                isrs_[v].fn(isrs_[v].ctx, static_cast<uint32_t>(v));
            }
            did = true;
        }
        if (!timers_.empty() && timers_.front().deadline <= now_) {
            expire_timers();
            did = true;
        }
        if (!hw_callbacks_.empty()) {  // device timers (vblank): hardware, not held back by the IRQL
            std::vector<Dpc> batch;
            batch.swap(hw_callbacks_);
            for (auto& d : batch) {
                ++stats_.dpcs;
                trace_add(TraceKind::Dpc, nullptr, 0, 0, 0, Reason::None, static_cast<int64_t>(dpc_seq_++));
                d.fn(d.ctx);
            }
            did = true;
        }
        if (!dpcs_.empty() && dpc_ok()) {  // DPCs only below DISPATCH_LEVEL
            std::vector<Dpc> batch;
            batch.swap(dpcs_);
            for (auto& d : batch) {
                ++stats_.dpcs;
                trace_add(TraceKind::Dpc, nullptr, 0, 0, 0, Reason::None, static_cast<int64_t>(dpc_seq_++));
                if (d.f) d.f(); else d.fn(d.ctx);
            }
            did = true;
        }
        if (!did) break;
        delivered = true;
    }
    // A busy-waiting thread polls memory an ISR, DPC or timer may just have changed: let it look again.
    if (delivered && spin_waiter_ && spin_waiter_->in_wait) {
        ++stats_.spin_wakes;
        complete_wait(spin_waiter_, NGB_STATUS_SUCCESS, 0);
    }
    if (cfg_.time_limit_ns >= 0 && now_ >= cfg_.time_limit_ns && !time_limit_hit_) {
        time_limit_hit_ = true;
        need_resched_ = true;
    }
    if (stop_requested_.load(std::memory_order_relaxed)) need_resched_ = true;
    --in_service_;
}

// ---------------------------------------------------------------------------------------------------------------------
// Ready queues and the dispatcher
// ---------------------------------------------------------------------------------------------------------------------
void Scheduler::rq_insert(Thread* t, bool front) {
    const int p = t->prio;
    t->in_rq = true;
    t->state = ThreadState::Ready;
    if (front) {
        t->rq_prev = nullptr;
        t->rq_next = rq_head_[p];
        if (rq_head_[p]) rq_head_[p]->rq_prev = t; else rq_tail_[p] = t;
        rq_head_[p] = t;
    } else {
        t->rq_next = nullptr;
        t->rq_prev = rq_tail_[p];
        if (rq_tail_[p]) rq_tail_[p]->rq_next = t; else rq_head_[p] = t;
        rq_tail_[p] = t;
    }
    rq_bitmap_ |= 1u << p;
    if (cfg_.starve_ns > 0) next_starve_check_ = std::min(next_starve_check_, t->ready_since + cfg_.starve_ns);
}

void Scheduler::rq_remove(Thread* t) {
    if (!t->in_rq) return;
    const int p = t->prio;
    if (t->rq_prev) t->rq_prev->rq_next = t->rq_next; else rq_head_[p] = t->rq_next;
    if (t->rq_next) t->rq_next->rq_prev = t->rq_prev; else rq_tail_[p] = t->rq_prev;
    t->rq_next = t->rq_prev = nullptr;
    t->in_rq = false;
    if (!rq_head_[p]) rq_bitmap_ &= ~(1u << p);
}

Scheduler::Thread* Scheduler::best_ready() const {
    if (!rq_bitmap_) return nullptr;
    return rq_head_[31 - __builtin_clz(rq_bitmap_)];
}

Scheduler::Thread* Scheduler::starved_ready() {
    if (cfg_.starve_ns <= 0 || now_ < next_starve_check_ || !rq_bitmap_) return nullptr;
    Thread* best = nullptr;
    int64_t next = kInf;
    for (int p = 0; p < NGB_PRIORITY_LEVELS; ++p) {
        for (Thread* t = rq_head_[p]; t; t = t->rq_next) {
            if (now_ - t->ready_since >= cfg_.starve_ns) {
                if (!best || t->ready_since < best->ready_since) best = t;
            } else {
                next = std::min(next, t->ready_since + cfg_.starve_ns);
            }
        }
    }
    if (!best) next_starve_check_ = next;
    return best;
}

Scheduler::Thread* Scheduler::pick_for_block() {
    Thread* st = starved_ready();
    return st ? st : best_ready();
}

void Scheduler::make_ready(Thread* t, int increment, bool async) {
    if (t->suspend_count > 0) {
        t->state = ThreadState::Suspended;
        return;
    }
    if (cfg_.wait_increments && increment > 0 && t->base < NGB_LOW_REALTIME_PRIORITY) {
        const int np = std::min(t->base + increment, NGB_LOW_REALTIME_PRIORITY - 1);
        if (np > t->prio) set_prio_internal(t, np, Reason::Boost);
    }
    t->ready_since = now_;
    t->ready_async = async;
    t->quantum_left = cfg_.quantum_ns;
    rq_insert(t, false);
    trace_add(TraceKind::Ready, t, tid(current_), t->prio, current_ ? current_->prio : 0,
              async ? Reason::PreemptAsync : Reason::PreemptSync, 0);
    if (current_ && t->prio > current_->prio) need_resched_ = true;
}

void Scheduler::preempt_check() {
    Thread* c = current_;
    if (!c || in_service_) return;
    if (stop_requested_.load(std::memory_order_relaxed) || time_limit_hit_) {
        need_resched_ = false;
        c->ready_since = now_;
        c->ready_async = false;
        rq_insert(c, true);
        switch_to(nullptr, Reason::Stop);
        return;
    }
    if (irql_ >= kDispatchLevel) {  // NT: the dispatch is held until the IRQL drops below DISPATCH_LEVEL
        if (need_resched_ || c->quantum_left <= 0) ++stats_.irql_deferred_switches;
        return;
    }
    if (c->quantum_left <= 0) {
        need_resched_ = false;
        quantum_end();
        return;
    }
    if (!need_resched_) return;
    need_resched_ = false;
    Thread* b = best_ready();
    if (b && b->prio > c->prio) {
        const Reason r = b->ready_async ? Reason::PreemptAsync : Reason::PreemptSync;
        c->ready_since = now_;
        c->ready_async = false;
        rq_insert(c, cfg_.preempted_to_front);
        switch_to(b, r);
    }
}

void Scheduler::quantum_end() {
    Thread* c = current_;
    c->quantum_left = cfg_.quantum_ns;
    if (c->prio > c->base && c->base < NGB_LOW_REALTIME_PRIORITY) set_prio_internal(c, c->prio - 1, Reason::Boost);
    Thread* st = starved_ready();
    Thread* b = st ? st : best_ready();
    if (b && (st || b->prio >= c->prio)) {
        c->ready_since = now_;
        c->ready_async = false;
        rq_insert(c, false);
        switch_to(b, st ? Reason::Starve : Reason::Quantum);
    }
}

void Scheduler::block_current(Reason r) { switch_to(pick_for_block(), r); }

void Scheduler::switch_to(Thread* next, Reason r) {
    Thread* prev = current_;
    int64_t lat = 0;
    if (next) {
        rq_remove(next);
        next->state = ThreadState::Running;
        lat = now_ - next->ready_since;
        stats_.max_ready_latency_ns = std::max(stats_.max_ready_latency_ns, lat);
        if (r == Reason::PreemptAsync) stats_.max_async_latency_ns = std::max(stats_.max_async_latency_ns, lat);
        if (r == Reason::Starve) next->quantum_left = cfg_.quantum_ns;
        next->ready_async = false;
    }
    ++stats_.switches;
    ++stats_.switches_by_reason[static_cast<int>(r)];
    trace_add(TraceKind::Switch, next, tid(prev), next ? next->prio : 0, prev ? prev->prio : 0, r, lat);
    if (prev) prev->irql = irql_;  // the IRQL belongs to the thread: it resumes at it
    current_ = next;
    if (irql_ != (next ? next->irql : 0)) {
        // A switch to a thread at a lower IRQL lowers the CPU's: what the old one held back is delivered as the
        // incoming thread resumes (after_switch_in). The dispatcher's idle context runs at PASSIVE_LEVEL.
        irql_dropped_ = next && next->irql < irql_;
        irql_ = next ? next->irql : 0;
        update_mask();
    }
    Fiber* from = prev ? prev->fiber : backend_->main_fiber();
    Fiber* to = next ? next->fiber : backend_->main_fiber();
    if (prev && prev->state == ThreadState::Terminated) {
        backend_->exit_to(from, to);  // Asm: never returns. Threads: returns; the caller unwinds to the trampoline.
        return;
    }
    // Self-profiler zone (docs/perf/PROFILER.md): it belongs to the thread, like the IRQL. A thread that blocks inside
    // a kernel wait leaves its zone at "object"; the thread switched to resumes where it set its own (a new one starts
    // in lifted code; the dispatcher's own context counts as the scheduler), and this one gets its zone back when it
    // resumes.
    const std::uint8_t zone = ngb::prof::g_guest.load(std::memory_order_relaxed);
    ngb::prof::g_guest.store(next ? ngb::prof::kLifted : ngb::prof::kSched, std::memory_order_relaxed);
    backend_->switch_to(from, to);
    ngb::prof::g_guest.store(zone, std::memory_order_relaxed);
    if (prev) after_switch_in();
}

void Scheduler::after_switch_in() {
    reap_zombies();
    Thread* t = current_;
    if (!t) return;
    if (cfg_.on_switch_in) cfg_.on_switch_in(t->user);
#if NGB_SCHED_EXC
    if (t->killed) throw ThreadKill{};
#endif
    if (irql_dropped_) {
        irql_dropped_ = false;
        if (!in_service_ && work_deliverable()) {
            ++stats_.irql_lower_services;
            service();
        }
    }
    if (!t->kernel_apcs.empty()) deliver_kernel_apcs(t);
}

void Scheduler::trampoline(void* p) {
    Thread* t = static_cast<Thread*>(p);
    Scheduler* s = t->sched;
    t->started = true;
    int32_t status = 0;
#if NGB_SCHED_EXC
    try {
        s->after_switch_in();
        if (t->fn) t->fn(); else t->entry(t->arg);
    } catch (const ThreadExit& e) {
        status = e.status;
    } catch (const ThreadKill&) {
    }
#else
    s->after_switch_in();
    if (t->fn) t->fn(); else t->entry(t->arg);
#endif
    s->terminate_current(status);
    // Threads backend only: the host thread ends here. Nothing may touch scheduler state after terminate_current.
}

void Scheduler::terminate_current(int32_t status) {
    Thread* t = current_;
    if (!t) fatal("terminate_current without a current thread");
    if (t->killed || shutting_down_) {
        t->state = ThreadState::Terminated;
        zombies_.push_back(t);
        current_ = nullptr;
        backend_->exit_to(t->fiber, backend_->main_fiber());
        return;
    }
    account();
    if (t->in_wait) unlink_wait(t);
    t->state = ThreadState::Terminated;
    t->exit_status = status;
    --live_threads_;
    trace_add(TraceKind::Exit, t, 0, t->prio, 0, Reason::Exit, status);
    while (Object* m = t->owned) {
        t->owned = m->own_next;
        if (t->owned) t->owned->own_prev = nullptr;
        m->own_next = m->own_prev = nullptr;
        m->owner = nullptr;
        m->recursion = 0;
        m->abandoned = true;
        signal_waiters(m, 0);
        release_ref(m);
    }
    t->user_apcs.clear();
    t->kernel_apcs.clear();
    if (Object* o = t->obj) {
        o->signal = 1;
        signal_waiters(o, 0);
        release_ref(o);  // the "alive" reference
    }
    zombies_.push_back(t);
    if (service_due()) service();
    switch_to(pick_for_block(), Reason::Exit);
}

// ---------------------------------------------------------------------------------------------------------------------
// Timers
// ---------------------------------------------------------------------------------------------------------------------
namespace {
struct TimerLater {
    template <class E>
    bool operator()(const E& a, const E& b) const {
        return a.deadline != b.deadline ? a.deadline > b.deadline : a.seq > b.seq;
    }
};
}  // namespace

void Scheduler::timer_push(int64_t deadline, uint32_t index, uint32_t gen, bool is_wait_timeout) {
    timers_.push_back(TimerEntry{deadline, timer_seq_++, index, gen, is_wait_timeout});
    std::push_heap(timers_.begin(), timers_.end(), TimerLater());
}

int64_t Scheduler::next_deadline() {
    while (!timers_.empty()) {
        const TimerEntry& e = timers_.front();
        bool live;
        if (e.is_wait_timeout) {
            const Thread* t = threads_[e.index].get();
            live = t->timeout_armed && t->timeout_gen == e.gen;
        } else {
            const Object* o = objects_[e.index].get();
            live = o->type == OT_Timer && o->timer_set && o->timer_gen == e.gen;
        }
        if (live) return e.deadline;
        std::pop_heap(timers_.begin(), timers_.end(), TimerLater());
        timers_.pop_back();
    }
    return kInf;
}

void Scheduler::expire_timers() {
    while (!timers_.empty() && timers_.front().deadline <= now_) {
        std::pop_heap(timers_.begin(), timers_.end(), TimerLater());
        const TimerEntry e = timers_.back();
        timers_.pop_back();
        if (e.is_wait_timeout) {
            Thread* t = threads_[e.index].get();
            if (!t->timeout_armed || t->timeout_gen != e.gen || !t->in_wait) continue;
            t->timeout_armed = false;
            complete_wait(t, t->is_delay ? NGB_STATUS_SUCCESS : NGB_STATUS_TIMEOUT, 0);
            continue;
        }
        Object* o = objects_[e.index].get();
        if (o->type != OT_Timer || !o->timer_set || o->timer_gen != e.gen) continue;
        const int64_t late = now_ - e.deadline;
        ++stats_.timers_fired;
        stats_.max_timer_lateness_ns = std::max(stats_.max_timer_lateness_ns, late);
        trace_add(TraceKind::Timer, nullptr, (static_cast<uint32_t>(o->gen) << 16) | (o->slot + 1), 0, 0,
                  Reason::None, late);
        o->signal = 1;
        if (o->period_ns > 0) {
            // NT re-inserts a periodic timer relative to the current interrupt time (no catch-up bursts).
            timer_push(now_ + o->period_ns, o->slot, o->timer_gen, false);
        } else {
            o->timer_set = false;
        }
        if (o->dpc) (o->timer_device ? hw_callbacks_ : dpcs_).push_back(Dpc{o->dpc, o->dpc_ctx, nullptr});
        signal_waiters(o, 0);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Wait machinery
// ---------------------------------------------------------------------------------------------------------------------
bool Scheduler::is_signaled_for(const Object* o, const Thread* t) const {
    switch (o->type) {
        case OT_Mutant: return o->owner == nullptr || o->owner == t;
        case OT_Event:
        case OT_Timer:
        case OT_Thread:
        case OT_Semaphore: return o->signal > 0;
        default: return false;
    }
}

bool Scheduler::acquire(Object* o, Thread* t) {
    switch (o->type) {
        case OT_Event:
        case OT_Timer:
            if (!o->notification) o->signal = 0;
            return false;
        case OT_Semaphore: --o->signal; return false;
        case OT_Mutant: {
            if (!o->owner) {
                o->owner = t;
                o->own_prev = nullptr;
                o->own_next = t->owned;
                if (t->owned) t->owned->own_prev = o;
                t->owned = o;
                ++o->refs;
            }
            ++o->recursion;
            const bool ab = o->abandoned;
            o->abandoned = false;
            return ab;
        }
        default: return false;
    }
}

void Scheduler::signal_waiters(Object* o, int increment) {
    WaitBlock* wb = o->wh;
    while (wb) {
        Thread* t = wb->thread;
        if (!is_signaled_for(o, t)) { wb = wb->next; continue; }
        bool done = false;
        if (!t->wait_all) {
            const bool ab = acquire(o, t);
            complete_wait(t, (ab ? NGB_STATUS_ABANDONED_WAIT_0 : NGB_STATUS_WAIT_0) + wb->index, increment);
            done = true;
        } else {
            bool all = true;
            for (uint32_t i = 0; i < t->wait_n && all; ++i) all = is_signaled_for(t->wb[i].obj, t);
            if (all) {
                bool ab = false;
                for (uint32_t i = 0; i < t->wait_n; ++i) ab |= acquire(t->wb[i].obj, t);
                complete_wait(t, ab ? NGB_STATUS_ABANDONED_WAIT_0 : NGB_STATUS_WAIT_0, increment);
                done = true;
            }
        }
        // complete_wait unlinked the thread's blocks (possibly several on this object): restart from the head.
        wb = done ? o->wh : wb->next;
    }
}

void Scheduler::unlink_wait(Thread* t) {
    if (t == spin_waiter_) spin_waiter_ = nullptr;
    for (uint32_t i = 0; i < t->wait_n; ++i) {
        WaitBlock& w = t->wb[i];
        Object* o = w.obj;
        if (w.prev) w.prev->next = w.next; else o->wh = w.next;
        if (w.next) w.next->prev = w.prev; else o->wt = w.prev;
        w.next = w.prev = nullptr;
        w.obj = nullptr;
        release_ref(o);
    }
    t->wait_n = 0;
    t->in_wait = false;
    t->timeout_armed = false;
    ++t->timeout_gen;
}

void Scheduler::complete_wait(Thread* t, ngb_status status, int increment) {
    unlink_wait(t);
    t->wait_status = status;
    trace_add(TraceKind::Wake, t, tid(current_), t->prio, 0, Reason::None, status);
    make_ready(t, increment, in_service_ > 0);
}

int64_t Scheduler::deadline_from_100ns(const int64_t* timeout) const {
    if (!timeout) return -1;
    const int64_t v = *timeout;
    if (v < 0) {
        const int64_t rel = (v == INT64_MIN) ? INT64_MAX / 200 : -v;
        return now_ + std::min<int64_t>(rel, INT64_MAX / 200) * 100;
    }
    return std::min<int64_t>(v, INT64_MAX / 200) * 100;
}

ngb_status Scheduler::do_wait(Object** objs, uint32_t n, bool wait_all, bool alertable, int64_t deadline,
                              bool is_delay) {
    Thread* t = current_;
    if (alertable) {
        if (!t->user_apcs.empty()) {
            deliver_user_apcs(t);
            leave();
            return NGB_STATUS_USER_APC;
        }
        if (t->alerted) {
            t->alerted = false;
            leave();
            return NGB_STATUS_ALERTED;
        }
    }
    if (!is_delay) {
        if (!wait_all) {
            for (uint32_t i = 0; i < n; ++i) {
                if (is_signaled_for(objs[i], t)) {
                    const bool ab = acquire(objs[i], t);
                    leave();
                    return (ab ? NGB_STATUS_ABANDONED_WAIT_0 : NGB_STATUS_WAIT_0) + static_cast<ngb_status>(i);
                }
            }
        } else {
            bool all = true;
            for (uint32_t i = 0; i < n && all; ++i) all = is_signaled_for(objs[i], t);
            if (all) {
                bool ab = false;
                for (uint32_t i = 0; i < n; ++i) ab |= acquire(objs[i], t);
                leave();
                return ab ? NGB_STATUS_ABANDONED_WAIT_0 : NGB_STATUS_WAIT_0;
            }
        }
    }
    if (deadline >= 0 && deadline <= now_) {
        leave();
        return is_delay ? NGB_STATUS_SUCCESS : NGB_STATUS_TIMEOUT;
    }
    for (uint32_t i = 0; i < n; ++i) {
        WaitBlock& w = t->wb[i];
        Object* o = objs[i];
        w.thread = t;
        w.obj = o;
        w.index = static_cast<uint8_t>(i);
        w.next = nullptr;
        w.prev = o->wt;
        if (o->wt) o->wt->next = &w; else o->wh = &w;
        o->wt = &w;
        ++o->refs;
    }
    t->wait_n = n;
    t->wait_all = wait_all;
    t->alertable = alertable;
    t->is_delay = is_delay;
    t->in_wait = true;
    t->wait_status = NGB_STATUS_TIMEOUT;
    if (deadline >= 0) {
        ++t->timeout_gen;
        t->timeout_armed = true;
        timer_push(deadline, t->slot, t->timeout_gen, true);
    }
    t->state = ThreadState::Waiting;
    if (irql_ >= kDispatchLevel) ++stats_.raised_blocks;  // NT bug-checks; blocking beats a frozen guest
    if (ngb::etrace::on()) {
        // RC12 event trace: what this wait is on. sub = object type of the first object (0xff = a delay), a = thread,
        // x = the mutant's owner, b = computed deadline (guest ns, -1 = none), aux = requested timeout (guest ns, -1)
        // | first object slot << 48.
        const Object* o0 = (!is_delay && n) ? objs[0] : nullptr;
        const int64_t req = deadline >= 0 ? deadline - now_ : -1;
        ngb::etrace::event(ngb::etrace::kWaitArm, o0 ? static_cast<std::uint8_t>(o0->type) : 0xff, tid(t),
                           static_cast<std::uint64_t>(deadline),
                           (static_cast<std::uint64_t>(req) & 0xffffffffffffull) | (static_cast<std::uint64_t>(o0 ? o0->slot : 0) << 48),
                           static_cast<std::uint16_t>(o0 && o0->owner ? tid(o0->owner) : 0));
    }
    trace_add(TraceKind::Block, t, 0, t->prio, 0, Reason::Block, n);
    block_current(Reason::Block);
    const ngb_status st = t->wait_status;
    if (st == NGB_STATUS_USER_APC) deliver_user_apcs(t);
    leave();
    return st;
}

void Scheduler::deliver_user_apcs(Thread* t) {
    while (!t->user_apcs.empty()) {
        std::vector<Apc> batch;
        batch.swap(t->user_apcs);
        for (auto& a : batch) {
            ++stats_.apcs;
            trace_add(TraceKind::Apc, t, 0, t->prio, 0, Reason::None, 1);
            a.fn(a.ctx, a.a1, a.a2);
        }
    }
}

void Scheduler::deliver_kernel_apcs(Thread* t) {
    while (!t->kernel_apcs.empty()) {
        std::vector<Apc> batch;
        batch.swap(t->kernel_apcs);
        for (auto& a : batch) {
            ++stats_.apcs;
            trace_add(TraceKind::Apc, t, 0, t->prio, 0, Reason::None, 0);
            a.fn(a.ctx, a.a1, a.a2);
        }
    }
}

ngb_status Scheduler::wait(ngb_handle h, bool alertable, const int64_t* timeout) {
    return wait_multiple(&h, 1, false, alertable, timeout);
}

ngb_status Scheduler::wait_multiple(const ngb_handle* hs, uint32_t n, bool wait_all, bool alertable,
                                    const int64_t* timeout) {
    if (!current_ || in_service_) return NGB_STATUS_INVALID_STATE;
    if (n == 0 || n > NGB_MAXIMUM_WAIT_OBJECTS || !hs) return NGB_STATUS_INVALID_PARAMETER;
    Object* objs[NGB_MAXIMUM_WAIT_OBJECTS];
    for (uint32_t i = 0; i < n; ++i) {
        objs[i] = lookup(hs[i]);
        if (!objs[i]) return NGB_STATUS_INVALID_HANDLE;
        if (wait_all)
            for (uint32_t j = 0; j < i; ++j)
                if (objs[j] == objs[i]) return kStatusInvalidParameterMix;
    }
    enter();
    return do_wait(objs, n, wait_all, alertable, deadline_from_100ns(timeout), false);
}

ngb_status Scheduler::wait_ns(ngb_handle h, int64_t timeout_ns) {
    if (timeout_ns < 0) return wait(h, false, nullptr);
    const int64_t t = -((timeout_ns + 99) / 100);
    return wait(h, false, &t);
}

ngb_status Scheduler::signal_and_wait(ngb_handle sig, ngb_handle w, bool alertable, const int64_t* timeout) {
    if (!current_ || in_service_) return NGB_STATUS_INVALID_STATE;
    Object* so = lookup(sig);
    Object* wo = lookup(w);
    if (!so || !wo) return NGB_STATUS_INVALID_HANDLE;
    if (so->type == OT_Semaphore && so->signal >= so->limit) return NGB_STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    if (so->type == OT_Mutant && so->owner != current_) return NGB_STATUS_MUTANT_NOT_OWNED;
    if (so->type != OT_Event && so->type != OT_Semaphore && so->type != OT_Mutant) return NGB_STATUS_OBJECT_TYPE_MISMATCH;
    enter();
    // Signal without a preemption point, then wait: the pair is atomic as in NtSignalAndWaitForSingleObject.
    switch (so->type) {
        case OT_Event: so->signal = 1; signal_waiters(so, 1); break;
        case OT_Semaphore:
            ++so->signal;
            signal_waiters(so, 1);
            break;
        case OT_Mutant:
            if (--so->recursion == 0) {
                Thread* t = current_;
                if (so->own_prev) so->own_prev->own_next = so->own_next; else t->owned = so->own_next;
                if (so->own_next) so->own_next->own_prev = so->own_prev;
                so->own_next = so->own_prev = nullptr;
                so->owner = nullptr;
                signal_waiters(so, 1);
                release_ref(so);
            }
            break;
        default: break;
    }
    Object* objs[1] = {wo};
    return do_wait(objs, 1, false, alertable, deadline_from_100ns(timeout), false);
}

ngb_status Scheduler::delay(bool alertable, int64_t interval) {
    if (!current_ || in_service_) return NGB_STATUS_INVALID_STATE;
    if (interval == 0) {
        yield();
        return NGB_STATUS_SUCCESS;
    }
    enter();
    return do_wait(nullptr, 0, false, alertable, deadline_from_100ns(&interval), true);
}

ngb_status Scheduler::spin_wait(int64_t max_ns) {
    if (!current_ || in_service_) return NGB_STATUS_INVALID_STATE;
    if (irql_ >= kDispatchLevel) return spin_raised(max_ns);
    const uint64_t seen = stats_.isrs + stats_.dpcs + stats_.timers_fired;
    enter();
    ++stats_.spin_waits;
    if (stats_.isrs + stats_.dpcs + stats_.timers_fired != seen) {  // enter() just delivered something: look again
        ++stats_.spin_wakes;
        leave();
        return NGB_STATUS_SUCCESS;
    }
    int64_t deadline = now_ + std::max<int64_t>(max_ns, 1);
    if (!best_ready() && !work_deliverable()) {
        const int64_t d = next_deadline();
        if (d != kInf && d > deadline) deadline = d;
    }
    spin_waiter_ = current_;
    const ngb_status st = do_wait(nullptr, 0, false, false, deadline, true);
    if (spin_waiter_ == current_) spin_waiter_ = nullptr;  // returned without blocking (deadline already passed)
    return st;
}

// spin_wait at DISPATCH_LEVEL or above: no other thread may run, so the caller spins in place. The guest clock moves
// on to the next timer deadline (the clock interrupt is never masked) or by max_ns, whichever is first, and the
// service pass delivers what the IRQL lets through (interrupts above it, device timers). Always returns: a guest
// that spins at raised IRQL for a DPC or a lower thread spins on (as on the console), but never blocks the host.
ngb_status Scheduler::spin_raised(int64_t max_ns) {
    ++stats_.spin_waits;
    ++stats_.spin_waits_raised;
    const uint64_t seen = stats_.isrs + stats_.dpcs + stats_.timers_fired;
    enter();
    if (stats_.isrs + stats_.dpcs + stats_.timers_fired == seen) {
        const int64_t span = std::max<int64_t>(max_ns, 1);
        if (cfg_.clock == ClockMode::Simulated && device_wait_step()) {
            // waited for the device in host time; the guest clock did not move
        } else if (cfg_.clock == ClockMode::Simulated) {
            int64_t until = now_ + span;
            if (!timers_.empty()) until = std::min(until, std::max(now_, timers_.front().deadline));
            if (cfg_.time_limit_ns >= 0) until = std::min(until, std::max(now_, cfg_.time_limit_ns));
            current_->runtime += until - now_;
            current_->quantum_left -= until - now_;
            now_ = until;
        } else {
            std::unique_lock<std::mutex> lk(idle_->m);
            const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(span);
            idle_->cv.wait_until(lk, until, [this] { return deliverable_irqs() != 0 || stop_requested_.load(); });
        }
        account();
        if (service_due()) service();
    }
    if (stats_.isrs + stats_.dpcs + stats_.timers_fired != seen) ++stats_.spin_wakes;
    preempt_check();  // only a host stop or time limit switches here
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::sleep_ns(int64_t ns) {
    if (ns <= 0) return delay(false, 0);
    return delay(false, -((ns + 99) / 100));
}

ngb_status Scheduler::yield() {
    if (!current_ || in_service_) return NGB_STATUS_INVALID_STATE;
    enter();
    if (irql_ >= kDispatchLevel) {  // no switch at DISPATCH_LEVEL or above
        ++stats_.irql_deferred_switches;
        leave();
        return kStatusNoYieldPerformed;
    }
    Thread* c = current_;
    Thread* st = starved_ready();
    Thread* b = st ? st : best_ready();
    if (b && (st || b->prio >= c->prio)) {
        c->ready_since = now_;
        c->ready_async = false;
        c->quantum_left = cfg_.quantum_ns;
        rq_insert(c, false);
        switch_to(b, st ? Reason::Starve : Reason::Yield);
        leave();
        return NGB_STATUS_SUCCESS;
    }
    leave();
    return kStatusNoYieldPerformed;
}

// ---------------------------------------------------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------------------------------------------------
ngb_status Scheduler::create_thread_impl(std::function<void()> fn, ngb_sched_entry entry, void* arg, int priority,
                                         std::size_t stack_size, uint32_t flags, ngb_handle* out, const char* name) {
    if (!backend_ || shutting_down_) return NGB_STATUS_INVALID_STATE;
    if (!out || (!fn && !entry)) return NGB_STATUS_INVALID_PARAMETER;
    if (priority < 0 || priority >= NGB_PRIORITY_LEVELS) return NGB_STATUS_INVALID_PARAMETER;
    if (live_threads_ >= cfg_.max_threads) return NGB_STATUS_NO_MEMORY;
    enter();
    Object* o = nullptr;
    ngb_handle h = 0;
    ngb_status st = alloc_object(OT_Thread, &o, &h);
    if (st != NGB_STATUS_SUCCESS) return st;
    std::unique_ptr<Thread> up(new Thread);
    Thread* t = up.get();
    t->sched = this;
    t->slot = static_cast<uint32_t>(threads_.size());
    t->id = t->slot + 1;
    t->obj = o;
    t->handle = h;
    t->base = t->prio = priority;
    t->fn = std::move(fn);
    t->entry = entry;
    t->arg = arg;
    t->quantum_left = cfg_.quantum_ns;
    t->fiber = backend_->create(&Scheduler::trampoline, t, stack_size ? stack_size : cfg_.default_stack);
    if (!t->fiber) {
        release_ref(o);
        return NGB_STATUS_NO_MEMORY;
    }
    o->thread = t;
    ++o->refs;  // the "alive" reference, dropped at termination
    threads_.push_back(std::move(up));
    ++live_threads_;
    trace_.name_thread(t->id, name ? name : ("t" + std::to_string(t->id)));
    trace_add(TraceKind::Create, t, tid(current_), priority, 0, Reason::None, 0);
    *out = h;
    if (flags & NGB_THREAD_CREATE_SUSPENDED) {
        t->suspend_count = 1;
        t->state = ThreadState::Suspended;
    } else {
        make_ready(t, 0, in_service_ > 0);
    }
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::create_thread(ngb_sched_entry entry, void* arg, int priority, std::size_t stack_size,
                                    uint32_t flags, ngb_handle* out, const char* name) {
    return create_thread_impl(nullptr, entry, arg, priority, stack_size, flags, out, name);
}

ngb_status Scheduler::create_thread(std::function<void()> fn, int priority, ngb_handle* out, const char* name,
                                    uint32_t flags) {
    if (!fn) return NGB_STATUS_INVALID_PARAMETER;
    return create_thread_impl(std::move(fn), nullptr, nullptr, priority, 0, flags, out, name);
}

void Scheduler::exit_thread(int32_t status) {
    if (!current_ || in_service_) fatal("exit_thread outside a guest thread");
#if NGB_SCHED_EXC
    throw ThreadExit{status};
#else
    terminate_current(status);
    fatal("terminated thread resumed");
#endif
}

ngb_handle Scheduler::current_thread() const { return current_ ? current_->handle : 0; }

int Scheduler::get_priority(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->prio : -1;
}

int Scheduler::get_base_priority(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->base : -1;
}

void Scheduler::set_prio_internal(Thread* t, int prio, Reason r) {
    const int old = t->prio;
    if (prio == old) return;
    if (t->in_rq) {
        rq_remove(t);
        t->prio = prio;
        rq_insert(t, false);
    } else {
        t->prio = prio;
    }
    trace_add(TraceKind::Prio, t, 0, prio, old, r, 0);
    if (t == current_) {
        const Thread* b = best_ready();
        if (b && b->prio > prio) need_resched_ = true;
    } else if (t->state == ThreadState::Ready && current_ && prio > current_->prio) {
        need_resched_ = true;
    }
}

ngb_status Scheduler::set_priority(ngb_handle h, int priority, int* old) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    if (priority < 0 || priority >= NGB_PRIORITY_LEVELS) return NGB_STATUS_INVALID_PARAMETER;
    enter();
    if (old) *old = t->prio;
    if (t->state != ThreadState::Terminated) set_prio_internal(t, priority, Reason::Set);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::set_base_priority(ngb_handle h, int priority, int* old) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    if (priority < 0 || priority >= NGB_PRIORITY_LEVELS) return NGB_STATUS_INVALID_PARAMETER;
    enter();
    if (old) *old = t->base;
    t->base = priority;
    if (t->state != ThreadState::Terminated) set_prio_internal(t, priority, Reason::Set);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::suspend_thread(ngb_handle h, uint32_t* previous) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    if (t->state == ThreadState::Terminated) return NGB_STATUS_THREAD_IS_TERMINATING;
    if (t->suspend_count >= 127) return kStatusSuspendCountExceeded;
    if (t == current_ && in_service_) return NGB_STATUS_INVALID_STATE;
    enter();
    if (previous) *previous = t->suspend_count;
    ++t->suspend_count;
    trace_add(TraceKind::Suspend, t, tid(current_), t->prio, 0, Reason::Suspend, t->suspend_count);
    if (t->suspend_count == 1) {
        if (t == current_) {
            t->state = ThreadState::Suspended;
            block_current(Reason::Suspend);
        } else if (t->state == ThreadState::Ready) {
            rq_remove(t);
            t->state = ThreadState::Suspended;
        }
    }
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::resume_thread(ngb_handle h, uint32_t* previous) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    enter();
    if (previous) *previous = t->suspend_count;
    if (t->suspend_count > 0) {
        --t->suspend_count;
        trace_add(TraceKind::Resume, t, tid(current_), t->prio, 0, Reason::None, t->suspend_count);
        if (t->suspend_count == 0 && t->state == ThreadState::Suspended) make_ready(t, 0, in_service_ > 0);
    }
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::alert_thread(ngb_handle h) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    enter();
    if (t->in_wait && t->alertable) complete_wait(t, NGB_STATUS_ALERTED, 0);
    else if (t->state != ThreadState::Terminated) t->alerted = true;
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::set_thread_user(ngb_handle h, void* user) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    t->user = user;
    return NGB_STATUS_SUCCESS;
}

void* Scheduler::thread_user(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->user : nullptr;
}

ThreadState Scheduler::thread_state(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->state : ThreadState::Terminated;
}

int32_t Scheduler::exit_status(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->exit_status : 0;
}

uint32_t Scheduler::trace_id(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->id : 0;
}

int64_t Scheduler::thread_runtime_ns(ngb_handle h) const {
    const Thread* t = thread_of(h);
    return t ? t->runtime : 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// Dispatcher objects
// ---------------------------------------------------------------------------------------------------------------------
ngb_status Scheduler::create_event(bool notification, bool initial, ngb_handle* out) {
    Object* o;
    const ngb_status st = alloc_object(OT_Event, &o, out);
    if (st) return st;
    o->notification = notification;
    o->signal = initial ? 1 : 0;
    return st;
}

ngb_status Scheduler::set_event(ngb_handle h, int increment, int32_t* previous) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Event, &st);
    if (!o) return st;
    enter();
    if (previous) *previous = o->signal;
    o->signal = 1;
    signal_waiters(o, increment);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::reset_event(ngb_handle h, int32_t* previous) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Event, &st);
    if (!o) return st;
    if (previous) *previous = o->signal;
    o->signal = 0;
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::pulse_event(ngb_handle h, int increment, int32_t* previous) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Event, &st);
    if (!o) return st;
    enter();
    if (previous) *previous = o->signal;
    o->signal = 1;
    signal_waiters(o, increment);
    o->signal = 0;
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::create_semaphore(int32_t initial, int32_t limit, ngb_handle* out) {
    if (limit <= 0 || initial < 0 || initial > limit) return NGB_STATUS_INVALID_PARAMETER;
    Object* o;
    const ngb_status st = alloc_object(OT_Semaphore, &o, out);
    if (st) return st;
    o->signal = initial;
    o->limit = limit;
    return st;
}

ngb_status Scheduler::release_semaphore(ngb_handle h, int32_t count, int increment, int32_t* previous) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Semaphore, &st);
    if (!o) return st;
    if (count <= 0) return NGB_STATUS_INVALID_PARAMETER;
    if (count > o->limit - o->signal) return NGB_STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    enter();
    if (previous) *previous = o->signal;
    o->signal += count;
    signal_waiters(o, increment);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::create_mutant(bool initial_owner, ngb_handle* out) {
    Object* o;
    const ngb_status st = alloc_object(OT_Mutant, &o, out);
    if (st) return st;
    if (initial_owner && current_) acquire(o, current_);
    return st;
}

ngb_status Scheduler::release_mutant(ngb_handle h, int32_t* previous) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Mutant, &st);
    if (!o) return st;
    if (!current_ || o->owner != current_) return NGB_STATUS_MUTANT_NOT_OWNED;
    enter();
    if (previous) *previous = 1 - o->recursion;
    if (--o->recursion == 0) {
        Thread* t = current_;
        if (o->own_prev) o->own_prev->own_next = o->own_next; else t->owned = o->own_next;
        if (o->own_next) o->own_next->own_prev = o->own_prev;
        o->own_next = o->own_prev = nullptr;
        o->owner = nullptr;
        signal_waiters(o, 1);
        release_ref(o);
    }
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::create_timer(bool notification, ngb_handle* out) {
    Object* o;
    const ngb_status st = alloc_object(OT_Timer, &o, out);
    if (st) return st;
    o->notification = notification;
    return st;
}

ngb_status Scheduler::set_timer(ngb_handle h, int64_t due_100ns, int32_t period_ms, ngb_sched_dpc_fn dpc, void* ctx,
                                int* was_set) {
    if (period_ms < 0) return NGB_STATUS_INVALID_PARAMETER;
    ngb_status st;
    Object* o = lookup_type(h, OT_Timer, &st);
    if (!o) return st;
    enter();
    if (was_set) *was_set = o->timer_set ? 1 : 0;
    ++o->timer_gen;
    o->timer_set = true;
    o->signal = 0;
    o->period_ns = static_cast<int64_t>(period_ms) * 1000000;
    o->dpc = dpc;
    o->dpc_ctx = ctx;
    o->timer_device = false;
    timer_push(deadline_from_100ns(&due_100ns), o->slot, o->timer_gen, false);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::set_timer_ns(ngb_handle h, int64_t due_ns_from_now, int64_t period_ns, ngb_sched_dpc_fn dpc,
                                   void* ctx) {
    return arm_timer_ns(h, due_ns_from_now, period_ns, dpc, ctx, false);
}

ngb_status Scheduler::set_device_timer_ns(ngb_handle h, int64_t due_ns_from_now, int64_t period_ns,
                                          ngb_sched_dpc_fn fn, void* ctx) {
    return arm_timer_ns(h, due_ns_from_now, period_ns, fn, ctx, true);
}

ngb_status Scheduler::arm_timer_ns(ngb_handle h, int64_t due_ns_from_now, int64_t period_ns, ngb_sched_dpc_fn dpc,
                                   void* ctx, bool device) {
    if (period_ns < 0 || due_ns_from_now < 0) return NGB_STATUS_INVALID_PARAMETER;
    ngb_status st;
    Object* o = lookup_type(h, OT_Timer, &st);
    if (!o) return st;
    enter();
    ++o->timer_gen;
    o->timer_set = true;
    o->signal = 0;
    o->period_ns = period_ns;
    o->dpc = dpc;
    o->dpc_ctx = ctx;
    o->timer_device = device;
    timer_push(now_ + due_ns_from_now, o->slot, o->timer_gen, false);
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::cancel_timer(ngb_handle h, int* was_set) {
    ngb_status st;
    Object* o = lookup_type(h, OT_Timer, &st);
    if (!o) return st;
    if (was_set) *was_set = o->timer_set ? 1 : 0;
    o->timer_set = false;
    ++o->timer_gen;
    return NGB_STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------------------------------------------------
// Critical sections (the XAPI algorithm: lock count from -1, recursion count, owner, synchronization event)
// ---------------------------------------------------------------------------------------------------------------------
void Scheduler::cs_init(ngb_sched_critical_section* cs) {
    cs->lock_count = -1;
    cs->recursion_count = 0;
    cs->owner = 0;
    cs->event = 0;
}

void Scheduler::cs_enter(ngb_sched_critical_section* cs) {
    const ngb_handle me = current_thread();
    if (++cs->lock_count == 0) {
        cs->owner = me;
        cs->recursion_count = 1;
        return;
    }
    if (cs->owner == me) {
        ++cs->recursion_count;
        return;
    }
    if (!cs->event) create_event(false, false, &cs->event);
    wait(cs->event, false, nullptr);
    cs->owner = me;
    cs->recursion_count = 1;
}

bool Scheduler::cs_try_enter(ngb_sched_critical_section* cs) {
    const ngb_handle me = current_thread();
    if (cs->lock_count == -1) {
        cs->lock_count = 0;
        cs->owner = me;
        cs->recursion_count = 1;
        return true;
    }
    if (cs->owner == me) {
        ++cs->lock_count;
        ++cs->recursion_count;
        return true;
    }
    return false;
}

void Scheduler::cs_leave(ngb_sched_critical_section* cs) {
    if (--cs->recursion_count != 0) {
        --cs->lock_count;
        return;
    }
    cs->owner = 0;
    if (--cs->lock_count >= 0) {
        if (!cs->event) create_event(false, false, &cs->event);
        set_event(cs->event, 1, nullptr);  // EVENT_INCREMENT
    }
}

void Scheduler::cs_delete(ngb_sched_critical_section* cs) {
    if (cs->event) close(cs->event);
    cs_init(cs);
}

// ---------------------------------------------------------------------------------------------------------------------
// Deferred work
// ---------------------------------------------------------------------------------------------------------------------
ngb_status Scheduler::queue_dpc(ngb_sched_dpc_fn fn, void* ctx) {
    if (!fn) return NGB_STATUS_INVALID_PARAMETER;
    dpcs_.push_back(Dpc{fn, ctx, nullptr});
    if (!in_service_ && current_) { enter(); leave(); }
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::queue_dpc(std::function<void()> fn) {
    if (!fn) return NGB_STATUS_INVALID_PARAMETER;
    dpcs_.push_back(Dpc{nullptr, nullptr, std::move(fn)});
    if (!in_service_ && current_) { enter(); leave(); }
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::queue_apc(ngb_handle h, ngb_sched_apc_fn fn, void* ctx, void* a1, void* a2, bool user_mode) {
    Thread* t = thread_of(h);
    if (!t) return NGB_STATUS_INVALID_HANDLE;
    if (!fn) return NGB_STATUS_INVALID_PARAMETER;
    if (t->state == ThreadState::Terminated) return NGB_STATUS_THREAD_IS_TERMINATING;
    enter();
    if (user_mode) {
        t->user_apcs.push_back(Apc{fn, ctx, a1, a2});
        if (t->in_wait && t->alertable) complete_wait(t, NGB_STATUS_USER_APC, 0);
    } else {
        t->kernel_apcs.push_back(Apc{fn, ctx, a1, a2});
    }
    leave();
    return NGB_STATUS_SUCCESS;
}

ngb_status Scheduler::connect_interrupt(uint32_t vector, ngb_sched_isr_fn isr, void* ctx) {
    if (vector >= 64) return NGB_STATUS_INVALID_PARAMETER;
    isrs_[vector] = Isr{isr, ctx};
    return NGB_STATUS_SUCCESS;
}

void Scheduler::set_interrupt_irql(uint32_t vector, uint8_t irql) {
    if (vector >= 64) return;
    vec_irql_[vector] = irql;
    update_mask();
}

void Scheduler::update_mask() {
    uint64_t m = 0;
    for (int v = 0; v < 64; ++v)
        if (vec_irql_[v] > irql_) m |= uint64_t(1) << v;
    unmasked_ = m;
}

void Scheduler::set_irql(uint8_t irql) {
    const uint8_t old = irql_;
    if (irql == old) return;
    irql_ = irql;
    const uint64_t was_unmasked = unmasked_;
    update_mask();
    // A lowering inside a service pass (an ISR or DPC returning) is the pass's own business; the rest are a guest
    // thread's, where held-back work is delivered now.
    if (irql > old || in_service_ || !current_ || !running_ || g_active != this) return;
    // Work the old IRQL held back and the new one lets through.
    stats_.irql_deferred_isrs += static_cast<uint64_t>(
        __builtin_popcountll(irq_pending_.load(std::memory_order_relaxed) & unmasked_ & ~was_unmasked));
    if (old >= kDispatchLevel && irql < kDispatchLevel && !dpcs_.empty()) ++stats_.irql_deferred_dpcs;
    // Lowering is a service point (NT KfLowerIrql): interrupts it unmasked, then (below DISPATCH_LEVEL) DPCs and the
    // dispatch that was held back.
    const bool work = work_deliverable();
    const bool resched = irql < kDispatchLevel && (need_resched_ || current_->quantum_left <= 0);
    if (!work && !resched) return;
    ++stats_.irql_lower_services;
    enter();
    if (irql_ < kDispatchLevel) preempt_check();
}

void Scheduler::wake_idle() {
    { std::lock_guard<std::mutex> lk(idle_->m); }
    idle_->cv.notify_one();
}

// ADR 0033. Called where the clock would jump. Returns true when it waited (<= 1 ms of wall time) for a busy device,
// in which case the caller re-services instead of advancing guest time.
bool Scheduler::device_wait_step() {
    if (!cfg_.device_busy || !cfg_.device_wait) return false;
    if (!cfg_.device_busy(cfg_.device_user)) {
        dev_tracking_ = dev_gave_up_ = false;
        return false;
    }
    const int64_t now = host_now_ns();
    const uint64_t prog = cfg_.device_progress ? cfg_.device_progress(cfg_.device_user)
                                               : stats_.isrs + stats_.dpcs + stats_.timers_fired;
    if (!dev_tracking_ || prog != dev_last_progress_) {
        dev_tracking_ = true;
        dev_gave_up_ = false;
        dev_last_progress_ = prog;
        dev_stall_since_ = now;
    }
    if (dev_gave_up_) return false;
    if (cfg_.device_hold_ns >= 0) {   // hold cap: guest time stands still for at most device_hold_ns of wall time
        if (dev_hold_at_ != now_) {
            dev_hold_at_ = now_;
            dev_hold_since_ = now;
        }
        // Only with somewhere to move on to: with no timer pending the guest waits for the device itself, so keep
        // waiting (moving on would read as a deadlock).
        if (now - dev_hold_since_ >= cfg_.device_hold_ns && next_deadline() != kInf) {
            ++stats_.device_hold_releases;
            live_device_holds_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    if (cfg_.device_wait_budget_ns >= 0 && now - dev_stall_since_ >= cfg_.device_wait_budget_ns) {  // hung: the guest must not hang with it
        ++stats_.device_wait_timeouts;
        live_device_timeouts_.fetch_add(1, std::memory_order_relaxed);
        dev_gave_up_ = true;
        return false;
    }
    ++stats_.device_waits;
    live_device_waits_.fetch_add(1, std::memory_order_relaxed);
    const int kind = cfg_.device_wait_kind ? cfg_.device_wait_kind(cfg_.device_user) : -1;
    {
        ngb::etrace::HoldScope hold;   // RC12 event trace: guest time held for the device (flag + span; nothing while off)
        cfg_.device_wait(cfg_.device_user, 1'000'000);
    }
    const int64_t waited = host_now_ns() - now;
    live_device_wait_ns_.fetch_add(waited, std::memory_order_relaxed);
    if (kind >= 0) {
        const int k = kind < Config::kDeviceWaitKinds ? kind : 0;
        stats_.device_wait_kind_ns[k] += waited;
        live_device_wait_kind_ns_[k].fetch_add(waited, std::memory_order_relaxed);
    }
    const bool still_busy = cfg_.device_busy(cfg_.device_user);
    const uint64_t after = cfg_.device_progress ? cfg_.device_progress(cfg_.device_user)
                                                : stats_.isrs + stats_.dpcs + stats_.timers_fired;
    // Device progress completes a pending spin waiter like a delivery: it polls what the device changed.
    if ((!still_busy || after != prog) && spin_waiter_ && spin_waiter_->in_wait) {
        ++stats_.spin_wakes;
        complete_wait(spin_waiter_, NGB_STATUS_SUCCESS, 0);
    }
    return true;
}

Scheduler::LiveClock Scheduler::live_clock() const {
    LiveClock c;
    c.idle_ns = live_idle_ns_.load(std::memory_order_relaxed);
    c.device_wait_ns = live_device_wait_ns_.load(std::memory_order_relaxed);
    c.device_waits = live_device_waits_.load(std::memory_order_relaxed);
    c.device_wait_timeouts = live_device_timeouts_.load(std::memory_order_relaxed);
    c.device_hold_releases = live_device_holds_.load(std::memory_order_relaxed);
    for (int k = 0; k < Config::kDeviceWaitKinds; ++k)
        c.device_wait_kind_ns[k] = live_device_wait_kind_ns_[k].load(std::memory_order_relaxed);
    return c;
}

void Scheduler::raise_interrupt(uint32_t vector) {
    if (vector >= 64) return;
    irq_pending_.fetch_or(uint64_t(1) << vector);
    { std::lock_guard<std::mutex> lk(idle_->m); }
    idle_->cv.notify_one();
}

// ---------------------------------------------------------------------------------------------------------------------
// Guest work and preemption points
// ---------------------------------------------------------------------------------------------------------------------
void Scheduler::checkpoint_slow() {
    ++stats_.slow_polls;
    if (!current_ || in_service_ || g_active != this) {
        ngb_sched_poll_budget = cfg_.poll_interval;
        return;
    }
    enter();
    leave();
}

void Scheduler::consume(int64_t ns) {
    if (!current_ || in_service_ || ns <= 0) return;
    if (cfg_.clock == ClockMode::Host) {
        const int64_t end = host_now_ns() + ns;
        while (host_now_ns() < end) ngb_sched_checkpoint();
        return;
    }
    enter();
    while (ns > 0) {
        int64_t step = ns;
        if (!timers_.empty()) step = std::min(step, std::max<int64_t>(0, timers_.front().deadline - now_));
        if (dpc_ok()) step = std::min(step, std::max<int64_t>(0, current_->quantum_left));  // no quantum end when raised
        if (cfg_.time_limit_ns >= 0) step = std::min(step, std::max<int64_t>(0, cfg_.time_limit_ns - now_));
        now_ += step;
        current_->runtime += step;
        current_->quantum_left -= step;
        ns -= step;
        if (service_due()) service();
        preempt_check();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------------------------------------------------
std::string Scheduler::deadlock_report() const {
    std::string out;
    for (const auto& up : threads_) {
        const Thread* t = up.get();
        if (t->state == ThreadState::Terminated) continue;
        out += "thread " + std::to_string(t->id) + " prio " + std::to_string(t->prio) + " " + to_string(t->state);
        if (t->in_wait) {
            out += t->wait_all ? " wait-all [" : " wait-any [";
            for (uint32_t i = 0; i < t->wait_n; ++i) {
                const Object* o = t->wb[i].obj;
                static const char* const tn[] = {"free", "event", "semaphore", "mutant", "timer", "thread"};
                out += (i ? ", " : "") + std::string(tn[o->type]);
                if (o->type == OT_Mutant && o->owner) out += " owned by " + std::to_string(o->owner->id);
                if (o->type == OT_Thread && o->thread) out += " " + std::to_string(o->thread->id);
            }
            out += "]";
        }
        out += "\n";
    }
    return out;
}

}  // namespace ngb::sched
