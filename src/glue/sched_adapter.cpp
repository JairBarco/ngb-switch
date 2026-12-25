// SPDX-License-Identifier: GPL-3.0-or-later
// kshim ISched on the real scheduler. See sched_adapter.hpp and docs/architecture/KSHIM_SCHED_GLUE.md.
#include "sched_adapter.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

extern "C" {
// Plain global, deliberately not thread_local: under the threads backend the scheduler hands a baton so exactly one
// guest thread (or the dispatch context) runs at any time, and the baton hand-off is a synchronisation point, so every
// switch_hook write happens-before the next thread's reads. A thread_local would also be wrong under the fiber
// backend, where all guest threads share one OS thread.
ngb_guest_ctx* ngb_guest_cur = nullptr;
}

namespace ngb::glue {

namespace st = kshim::st;
using sched::Scheduler;

namespace {
constexpr uint32_t kPage = 0x1000;
// KPCR-like block at the very top of each guest stack: NT_TIB, SelfPcr @0x1C, Prcb @0x20, Irql @0x24, PrcbData
// (KPRCB) @0x28. 0x300 bytes: the title reads KPRCB fields up to +0x250 (host boot harness, ADR 0023;
// KPCR/KPRCB layout per Cxbx-Reloaded src/core/kernel/common/types.h @585c49a50af1: KPRCB 0x258 bytes, KPCR 0x280;
// nxdk's xboxkrnl.h has no KPCR. KPCR.Irql @0x24: the DPC/ISR context's at entry, a thread's on every IRQL change
// it makes (set_irql); the IRQL itself is the scheduler's, saved per thread.)
constexpr uint32_t kTibSize = 0x300;
constexpr NTSTATUS_ kInvalidDeviceState = 0xC0000184;  // a blocking wait with no guest thread (DPC context, set-up)
constexpr uint32_t kMaxWait = 64;

uint32_t round_page(uint32_t v) { return (v + kPage - 1) & ~(kPage - 1); }

void switch_hook(void* user) { ngb_guest_cur = static_cast<ngb_guest_ctx*>(user); }

// Sets ngb_guest_cur for a scope and restores the previous value (DPC and timer callbacks).
struct CtxScope {
    ngb_guest_ctx* prev;
    explicit CtxScope(ngb_guest_ctx* c) : prev(ngb_guest_cur) { ngb_guest_cur = c; }
    ~CtxScope() { ngb_guest_cur = prev; }
};
}  // namespace

struct SchedAdapter::ThreadRec {
    ngb_guest_ctx ctx{};             // first member: the scheduler's thread_user points here
    uint32_t tid = 0;                // scheduler handle
    uint32_t wake = 0;               // scheduler synchronization event the thread blocks on
    kshim::ThreadStart start;
    uint32_t stack_top = 0, stack_limit = 0;  // 0 once released
    int32_t base_increment = 0;
    bool exited = false;
    bool abandoned = false;          // never ran: PsCreateSystemThreadEx failed after create_thread
    Waiter* waiting = nullptr;
};

struct SchedAdapter::Waiter {
    Waiter(ThreadRec* r, kshim::IWaitTarget* t, const uint32_t* k, uint32_t n, bool all, uint64_t s)
        : rec(r), target(t), keys(k), count(n), wait_all(all), serial(s) {}
    ThreadRec* rec;
    kshim::IWaitTarget* target;
    const uint32_t* keys;
    uint32_t count;
    bool wait_all;
    uint64_t serial;
    bool satisfied = false;
    NTSTATUS_ status = st::TIMEOUT;
};

struct SchedAdapter::TimerRec {
    SchedAdapter* self;
    uint32_t va;       // KTIMER
    uint32_t handle;   // scheduler timer
    uint32_t dpc;      // KDPC to queue on expiry (0 = none)
    bool periodic;
    bool dead = false; // retired: a pending callback must do nothing
    int64_t due_ns = 0;   // absolute scheduler time of the next expiry (diagnostics)
    int32_t period_ms = 0;
};

SchedAdapter::SchedAdapter(Scheduler& s, IGuestCalls& calls, const GlueConfig& cfg) : s_(s), calls_(calls), cfg_(cfg) {}

SchedAdapter::~SchedAdapter() { detach(); }

sched::Config SchedAdapter::configure(sched::Config c) {
    c.on_switch_in = &switch_hook;
    return c;
}

void SchedAdapter::error(const std::string& m) const {
    if (k_) k_->diag.error("glue: " + m);
}

bool SchedAdapter::attach(kshim::Kernel& k) {
    k_ = &k;
    if (s_.config().on_switch_in != &switch_hook)
        error("scheduler was not configured with SchedAdapter::configure(): ngb_guest_cur will not follow switches");
    const uint32_t size = round_page(cfg_.dpc_stack);
    dpc_stack_top_ = k.mm.create_stack(size);
    if (!dpc_stack_top_) {
        error("no guest memory for the DPC stack");
        return false;
    }
    dpc_stack_limit_ = dpc_stack_top_ - size;
    dpc_ctx_ = std::make_unique<ngb_guest_ctx>();
    dpc_ctx_->kind = 1;
    dpc_ctx_->stack_base = dpc_stack_top_;
    dpc_ctx_->stack_limit = dpc_stack_limit_;
    // DPCs and ISRs get a KPCR block of their own at the top of their stack, as guest threads do: the audio
    // library's DPC reads KPCR.Irql through fs:[0x24] (host boot harness), so fs must point at guest memory.
    dpc_ctx_->fs_base = dpc_stack_top_ - kTibSize;
    dpc_ctx_->esp = dpc_ctx_->fs_base;
    k.mem.fill(dpc_ctx_->fs_base, 0, kTibSize);
    k.mem.wr32(dpc_ctx_->fs_base + 0x00, 0xFFFFFFFFu);  // NT_TIB.ExceptionList: end of the SEH chain
    k.mem.wr32(dpc_ctx_->fs_base + 0x04, dpc_ctx_->fs_base);
    k.mem.wr32(dpc_ctx_->fs_base + 0x08, dpc_stack_limit_);
    k.mem.wr32(dpc_ctx_->fs_base + 0x18, dpc_ctx_->fs_base);         // Self
    k.mem.wr32(dpc_ctx_->fs_base + 0x1C, dpc_ctx_->fs_base);         // KPCR.SelfPcr
    k.mem.wr32(dpc_ctx_->fs_base + 0x20, dpc_ctx_->fs_base + 0x28);  // KPCR.Prcb -> PrcbData
    // One scheduler vector per bus interrupt level; the ISR entry looks the KINTERRUPT up in the shim each time.
    // Each vector masks at its bus level's IRQL (HalGetInterruptVector's 27 - level) until a KINTERRUPT is connected.
    for (uint32_t level = 0; level <= kshim::Kernel::kMaxBusLevel; ++level) {
        s_.connect_interrupt(level, &isr_entry, this);
        s_.set_interrupt_irql(level, static_cast<uint8_t>(kshim::Kernel::kMaxBusLevel - level));
    }
    return true;
}

void SchedAdapter::detach() {
    if (!k_) return;  // idempotent; once detached the Scheduler is no longer touched (see the lifetime note in the header)
    // Unwind threads still alive first (host builds run their destructors, which unregister their waits).
    s_.shutdown();
    // Threads that never exited (run stopped early, deadlock): give their guest memory back. Their thread objects
    // keep our reference; the Kernel reports them as leaks, which is the honest answer.
    for (auto& kv : threads_) release_thread_memory(kv.second.get());
    for (auto& kv : timers_) s_.close(kv.second->handle);
    timers_.clear();
    for (DeferRec* d : defers_) {
        s_.close(d->handle);
        delete d;
    }
    defers_.clear();
    retired_.clear();
    dpcs_.clear();
    for (uint32_t level = 0; level <= kshim::Kernel::kMaxBusLevel; ++level) {
        s_.connect_interrupt(level, nullptr, nullptr);
        s_.set_interrupt_irql(level, 255);
    }
    lines_.store(0);
    redelivery_ = 0;
    if (dpc_stack_top_) k_->mm.delete_stack(dpc_stack_top_, dpc_stack_limit_);
    dpc_stack_top_ = dpc_stack_limit_ = 0;
    dpc_ctx_.reset();
    for (auto& kv : threads_) {
        if (kv.second->wake) s_.close(kv.second->wake);
        s_.close(kv.first);
        if (kshim::Object* o = k_->ob.get(kv.second->start.thread_object)) o->on_delete = nullptr;
    }
    threads_.clear();
    if (ngb_guest_cur) ngb_guest_cur = nullptr;
    k_ = nullptr;
}

// ---------------------------------------------------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------------------------------------------------
SchedAdapter::ThreadRec* SchedAdapter::rec_of(uint32_t tid) const {
    auto it = threads_.find(tid);
    return it == threads_.end() ? nullptr : it->second.get();
}

SchedAdapter::ThreadRec* SchedAdapter::current_rec() const { return rec_of(s_.current_thread()); }

const ngb_guest_ctx* SchedAdapter::context_of(uint32_t tid) const {
    const ThreadRec* r = rec_of(tid);
    return r ? &r->ctx : nullptr;
}

int SchedAdapter::level_for_increment(int32_t inc) const {
    // NT: base = process base + increment; |increment| == 16 saturates; non-real-time threads stay in 1..15.
    const int64_t v = int64_t(cfg_.process_base) + inc;
    return static_cast<int>(std::min<int64_t>(15, std::max<int64_t>(1, v)));
}

namespace {
// An NT timeout (100 ns units; negative = relative, positive = absolute interrupt time) as an absolute time in 100 ns,
// saturated like sched::Scheduler::deadline_from_100ns: a guest "practically forever" (INT64_MIN, or any value whose
// x100 or now+ overflows) stays far in the future instead of wrapping into the past (signed overflow is UB).
constexpr int64_t kMaxDue100ns = INT64_MAX / 200;
int64_t absolute_100ns(int64_t now_100ns, int64_t timeout) {
    if (timeout >= 0) return std::min(timeout, kMaxDue100ns);
    const int64_t rel = timeout == INT64_MIN ? kMaxDue100ns : std::min(-timeout, kMaxDue100ns);
    return now_100ns + rel;
}
}  // namespace

uint64_t SchedAdapter::interrupt_time() const {
    const int64_t ns = s_.now_ns();
    return ns > 0 ? static_cast<uint64_t>(ns / 100) : 0;
}

uint32_t SchedAdapter::current_thread() const { return s_.current_thread(); }

uint32_t SchedAdapter::current_thread_object() const {
    if (acting_for_) return acting_for_->ctx.thread_object;
    const ThreadRec* r = current_rec();
    return r ? r->ctx.thread_object : 0;
}

NTSTATUS_ SchedAdapter::create_thread(const kshim::ThreadStart& start, uint32_t& thread_id) {
    thread_id = 0;
    if (!k_) return st::INTERNAL_ERROR;
    if (!start.start_routine && !start.context1) return st::INVALID_PARAMETER;
    const uint32_t tls = (start.tls_size + 15) & ~15u;
    const uint32_t size = round_page((start.stack_size ? start.stack_size : cfg_.default_stack) + tls + kTibSize);
    const uint32_t top = k_->mm.create_stack(size);
    if (!top) return st::NO_MEMORY;

    auto r = std::make_unique<ThreadRec>();
    r->start = start;
    r->stack_top = top;
    r->stack_limit = top - size;
    r->base_increment = start.priority;
    ngb_guest_ctx& c = r->ctx;
    c.kind = 0;
    c.thread_object = start.thread_object;
    c.stack_base = top;
    c.stack_limit = r->stack_limit;
    c.fs_base = top - kTibSize;
    c.tls_base = c.fs_base - tls;
    c.esp = c.tls_base;  // 16-byte aligned: top, kTibSize and tls are
    k_->mem.fill(c.tls_base, 0, tls + kTibSize);
    k_->mem.wr32(c.fs_base + 0x00, 0xFFFFFFFFu);  // NT_TIB.ExceptionList: end of the SEH chain
    // StackBase = the end of the TLS data (TlsData + TlsDataSize): the title's TLS index is negative,
    // -(TlsDataSize / 4) (seen on the host boot harness, ADR 0023), so [StackBase + 4 * index] is the slot at TlsData.
    k_->mem.wr32(c.fs_base + 0x04, c.tls_base + start.tls_size);
    k_->mem.wr32(c.fs_base + 0x08, c.stack_limit);
    k_->mem.wr32(c.fs_base + 0x18, c.fs_base);    // Self
    k_->mem.wr32(c.fs_base + 0x1C, c.fs_base);         // KPCR.SelfPcr
    k_->mem.wr32(c.fs_base + 0x20, c.fs_base + 0x28);  // KPCR.Prcb -> PrcbData
    k_->mem.wr32(c.fs_base + 0x28, start.thread_object);  // KPCR.PrcbData.CurrentThread (unverified offset)
    // KTHREAD.TlsData (+0x28, nxdk xboxkrnl.h) = the start of the TLS block. XAPI's thread start writes the slot
    // [TlsData] = TlsData + 4 and copies the title's TLS template after it, so compiler TLS access
    // ([fs:4 + 4 * tls_index], index negative) reaches the data (lifted code on the host boot harness, ADR 0023).
    if (start.thread_object) k_->mem.wr32(start.thread_object + 0x28, tls ? c.tls_base : 0);

    ThreadRec* rp = r.get();
    char name[32];
    std::snprintf(name, sizeof name, "guest@%08x", start.start_routine ? start.start_routine : start.context1);
    uint32_t h = 0;
    // Always created suspended, so the record is complete before the thread can run; resumed below unless the
    // caller asked for a suspended thread (the shim itself creates suspended and resumes once its handle exists).
    ngb_status s = s_.create_thread([this, rp] { thread_body(rp); }, level_for_increment(start.priority), &h, name,
                                    NGB_THREAD_CREATE_SUSPENDED);
    if (s != NGB_STATUS_SUCCESS) {
        k_->mm.delete_stack(top, r->stack_limit);
        return static_cast<NTSTATUS_>(s);
    }
    r->tid = h;
    c.thread_id = h;
    s_.set_thread_user(h, &r->ctx);
    if (s_.create_event(false, false, &r->wake) != NGB_STATUS_SUCCESS) error("no scheduler event for a thread");
    // NT keeps a reference on the thread object while the thread lives; dropped at exit. When the object goes away
    // (thread exited and every handle closed) the record and the scheduler handles go too.
    if (kshim::Object* o = k_->ob.get(start.thread_object)) {
        k_->ob.reference(start.thread_object);
        o->on_delete = [this, h](kshim::Object&) { on_thread_object_deleted(h); };
    }
    threads_[h] = std::move(r);
    ++stats_.threads_created;
    thread_id = h;
    if (!start.suspended) s_.resume_thread(h, nullptr);  // may switch to it at once (higher priority)
    return st::SUCCESS;
}

void SchedAdapter::thread_body(ThreadRec* r) {
    ngb_guest_cur = &r->ctx;
    if (r->abandoned) {  // torn down before it ever ran: no guest code
        k_->PsTerminateSystemThread(st::SUCCESS);
        return;
    }
    // Start convention (nxdk xboxkrnl.h, CC0, layouts/prototypes only): PsCreateSystemThreadEx passes
    // SystemRoutine(StartRoutine, StartContext) when a system routine is given, else StartRoutine(StartContext).
    // ThreadStart: start_routine = SystemRoutine or 0, context1 = StartRoutine, context2 = StartContext; the shim's
    // PsCreateSystemThread passes start_routine = StartRoutine, context1 = StartContext.
    const kshim::ThreadStart& st0 = r->start;
    if (st0.start_routine) {
        const uint32_t a[2] = {st0.context1, st0.context2};
        call_guest(r->ctx, st0.start_routine, a, 2);
    } else {
        const uint32_t a[1] = {st0.context2};
        call_guest(r->ctx, st0.context1, a, 1);
    }
    // Returning from the start routine is PsTerminateSystemThread(STATUS_SUCCESS) (signals the thread object).
    k_->PsTerminateSystemThread(st::SUCCESS);
}

void SchedAdapter::release_thread_memory(ThreadRec* r) {
    if (r->stack_top && k_) k_->mm.delete_stack(r->stack_top, r->stack_limit);
    r->stack_top = r->stack_limit = 0;
}

void SchedAdapter::exit_thread(NTSTATUS_ status) {
    ThreadRec* r = current_rec();
    if (!r || s_.in_dispatch_context()) {
        error("PsTerminateSystemThread outside a guest thread");
        return;
    }
    r->exited = true;
    ++stats_.threads_exited;
    release_thread_memory(r);
    const uint32_t obj = r->start.thread_object;
    ngb_guest_cur = nullptr;
    // May delete the thread object (no handle left) and with it this record (on_thread_object_deleted).
    if (k_->ob.get(obj)) k_->ob.dereference(obj);
    s_.exit_thread(static_cast<int32_t>(status));
}

void SchedAdapter::on_thread_object_deleted(uint32_t tid) {
    auto it = threads_.find(tid);
    if (it == threads_.end()) return;
    ThreadRec* r = it->second.get();
    if (!r->exited) error("thread object deleted while its thread still runs");  // cannot happen: we hold a reference
    if (r->wake) s_.close(r->wake);
    s_.set_thread_user(tid, nullptr);
    s_.close(tid);
    threads_.erase(it);
}

NTSTATUS_ SchedAdapter::start_thread(uint32_t routine, uint32_t context, uint32_t& handle, bool suspended) {
    handle = 0;
    if (!k_) return st::INTERNAL_ERROR;
    const uint32_t buf = k_->pool.alloc(8, 0x65756C47 /* 'Glue' */);
    if (!buf) return st::NO_MEMORY;
    const NTSTATUS_ s = k_->PsCreateSystemThreadEx(buf, 0, 0, 0, buf + 4, routine, context, suspended ? 1 : 0, 0, 0);
    if (kshim::nt_success(s)) handle = k_->mem.rd32(buf);
    k_->pool.free(buf);
    return s;
}

void SchedAdapter::abandon_thread(uint32_t tid) {
    ThreadRec* r = rec_of(tid);
    if (!r || r->exited) return;
    // The scheduler has no "kill a suspended thread": mark the record and let it run once to exit at its first
    // instruction. That drops our reference on the thread object, which deletes it and the record.
    r->abandoned = true;
    s_.resume_thread(tid, nullptr);
}

NTSTATUS_ SchedAdapter::suspend_thread(uint32_t tid, uint32_t& previous_count) {
    uint32_t prev = 0;
    const ngb_status s = s_.suspend_thread(tid, &prev);
    previous_count = prev;
    return static_cast<NTSTATUS_>(s);
}

NTSTATUS_ SchedAdapter::resume_thread(uint32_t tid, uint32_t& previous_count) {
    uint32_t prev = 0;
    const ngb_status s = s_.resume_thread(tid, &prev);
    previous_count = prev;
    return static_cast<NTSTATUS_>(s);
}

int32_t SchedAdapter::set_priority(uint32_t tid, int32_t priority) {
    int old = 0;
    const ngb_status s = s_.set_priority(tid, priority, &old);
    if (s != NGB_STATUS_SUCCESS) {
        error("KeSetPriorityThread: priority " + std::to_string(priority) + " for thread " + std::to_string(tid) +
              " rejected (status " + kshim::hex32(static_cast<uint32_t>(s)) + ")");
        return 0;
    }
    return old;
}

int32_t SchedAdapter::priority(uint32_t tid) const {
    const int p = s_.get_priority(tid);
    return p < 0 ? 0 : p;
}

int32_t SchedAdapter::set_base_priority(uint32_t tid, int32_t increment) {
    ThreadRec* r = rec_of(tid);
    if (!r) {
        error("KeSetBasePriorityThread: unknown thread " + std::to_string(tid));
        return 0;
    }
    const int32_t old = r->base_increment;
    if (s_.set_base_priority(tid, level_for_increment(increment), nullptr) != NGB_STATUS_SUCCESS) return old;
    r->base_increment = increment;
    return old;
}

int32_t SchedAdapter::base_priority(uint32_t tid) const {
    const ThreadRec* r = rec_of(tid);
    return r ? r->base_increment : 0;
}

NTSTATUS_ SchedAdapter::yield_execution() {
    return static_cast<NTSTATUS_>(s_.yield());  // STATUS_SUCCESS or STATUS_NO_YIELD_PERFORMED (0x40000024)
}

NTSTATUS_ SchedAdapter::delay(int64_t interval, bool alertable) {
    if (interval != 0 && s_.irql() >= sched::Scheduler::kDispatchLevel && !s_.in_dispatch_context())
        note_raised_wait("KeDelayExecutionThread");
    return static_cast<NTSTATUS_>(s_.delay(alertable, interval));
}

void SchedAdapter::stall_us(uint32_t us) { s_.consume(static_cast<int64_t>(us) * 1000); }

// ---------------------------------------------------------------------------------------------------------------------
// Waits on guest dispatcher objects
// ---------------------------------------------------------------------------------------------------------------------
bool SchedAdapter::satisfy(Waiter& w, uint32_t key) {
    acting_for_ = w.rec;
    const uint32_t tid = w.rec->tid;
    bool ok = false;
    if (!w.wait_all) {
        uint32_t idx = 0;
        while (idx < w.count && w.keys[idx] != key) ++idx;
        if (idx < w.count && w.target->try_satisfy(key, tid)) {
            w.status = (w.target->take_abandoned(key) ? st::ABANDONED_WAIT_0 : st::WAIT_0) + idx;
            ok = true;
        }
    } else {
        ok = true;
        for (uint32_t i = 0; i < w.count && ok; ++i) ok = w.target->is_signalled(w.keys[i], tid);
        if (ok) {
            bool ab = false;
            for (uint32_t i = 0; i < w.count; ++i) {
                w.target->try_satisfy(w.keys[i], tid);
                ab |= w.target->take_abandoned(w.keys[i]);
            }
            w.status = ab ? st::ABANDONED_WAIT_0 : st::WAIT_0;
        }
    }
    acting_for_ = nullptr;
    if (ok) w.satisfied = true;
    return ok;
}

void SchedAdapter::unregister(Waiter& w) {
    for (uint32_t i = 0; i < w.count; ++i) {
        auto it = lists_.find(w.keys[i]);
        if (it == lists_.end()) continue;
        auto& v = it->second;
        v.erase(std::remove(v.begin(), v.end(), &w), v.end());
        if (v.empty()) lists_.erase(it);
    }
    if (w.rec->waiting == &w) w.rec->waiting = nullptr;
}

NTSTATUS_ SchedAdapter::wait(kshim::IWaitTarget& target, const uint32_t* keys, uint32_t count, bool wait_all,
                             bool alertable, const int64_t* timeout) {
    ++stats_.waits;
    purge_timers();
    if (count == 0 || count > kMaxWait || !keys) return st::INVALID_PARAMETER;
    if (wait_all)
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t j = 0; j < i; ++j)
                if (keys[i] == keys[j]) return st::INVALID_PARAMETER_MIX;
    ThreadRec* r = s_.in_dispatch_context() ? nullptr : current_rec();
    const uint32_t tid = r ? r->tid : s_.current_thread();

    // Already satisfiable: take it now (wait-any: lowest index; wait-all: all or nothing).
    if (!wait_all) {
        for (uint32_t i = 0; i < count; ++i)
            if (target.try_satisfy(keys[i], tid)) return (target.take_abandoned(keys[i]) ? st::ABANDONED_WAIT_0 : st::WAIT_0) + i;
    } else {
        bool all = true;
        for (uint32_t i = 0; i < count && all; ++i) all = target.is_signalled(keys[i], tid);
        if (all) {
            bool ab = false;
            for (uint32_t i = 0; i < count; ++i) {
                target.try_satisfy(keys[i], tid);
                ab |= target.take_abandoned(keys[i]);
            }
            return ab ? st::ABANDONED_WAIT_0 : st::WAIT_0;
        }
    }
    if (timeout && *timeout == 0) {
        ++stats_.waits_timed_out;
        return st::TIMEOUT;
    }
    if (!r) {
        error("a blocking wait outside a guest thread (DPC context or before the scheduler runs)");
        return kInvalidDeviceState;
    }
    if (s_.irql() >= sched::Scheduler::kDispatchLevel) note_raised_wait("KeWaitFor*Object(s)");

    Waiter w(r, &target, keys, count, wait_all, ++wait_serial_);
    for (uint32_t i = 0; i < count; ++i) {
        bool dup = false;
        for (uint32_t j = 0; j < i && !dup; ++j) dup = keys[j] == keys[i];
        if (!dup) lists_[keys[i]].push_back(&w);
    }
    r->waiting = &w;
    struct Unreg {  // also runs when the thread is unwound at scheduler shutdown
        SchedAdapter* a;
        Waiter* w;
        ~Unreg() { a->unregister(*w); }
    } unreg{this, &w};
    ++stats_.waits_blocked;

    s_.reset_event(r->wake, nullptr);  // a stale wake from an earlier wait must not end this one
    const int64_t* t = timeout;
    int64_t abs_deadline = 0;
    if (timeout && *timeout < 0) abs_deadline = absolute_100ns(static_cast<int64_t>(interrupt_time()), *timeout);
    for (;;) {
        const ngb_status s = s_.wait(r->wake, alertable, t);
        if (w.satisfied) {
            ++stats_.waits_satisfied_by_signal;
            return w.status;  // the object was consumed for us: success wins over a simultaneous timeout or alert
        }
        if (s == NGB_STATUS_WAIT_0) {  // a wake without satisfaction (not expected): keep waiting until the deadline
            ++stats_.waits_spurious_wakes;
            if (timeout && *timeout < 0) t = &abs_deadline;
            continue;
        }
        if (s == NGB_STATUS_TIMEOUT) ++stats_.waits_timed_out;
        return static_cast<NTSTATUS_>(s);
    }
}

// NT bug-checks a blocking wait at DISPATCH_LEVEL or above. The thread blocks anyway (it keeps its IRQL and resumes
// at it; other threads run at theirs): a frozen guest would hide the bug, a log line shows it.
void SchedAdapter::note_raised_wait(const char* what) {
    if (stats_.raised_waits++ == 0)
        error(std::string(what) + " blocks at IRQL " + std::to_string(s_.irql()) +
              " (a bug check on the console): blocked anyway; further ones are only counted");
}

void SchedAdapter::set_irql(uint8_t irql) {
    // Mirror into the running thread's KPCR.Irql (fs:[0x24]) before the scheduler may switch away inside the call.
    ngb_guest_ctx* c = ngb_guest_cur;
    if (k_ && c && c->kind == 0 && c->fs_base && k_->mem.valid(c->fs_base + 0x24, 1)) k_->mem.wr8(c->fs_base + 0x24, irql);
    s_.set_irql(irql);
}

void SchedAdapter::signalled(uint32_t key) {
    if (trace_signals_) {
        SignalRec& sr = signal_trace_[key];
        ++sr.count;
        sr.by = in_dpc_ ? kByDpc : s_.in_dispatch_context() ? kByDispatch : s_.current_thread();
        sr.at_ns = s_.now_ns();
    }
    auto it = lists_.find(key);
    if (it == lists_.end()) return;
    // NT KiWaitTest: walk the object's wait list in FIFO order and satisfy every waiter the object can satisfy
    // (consuming it on the waiter's behalf). Wakes are issued after the walk: a wake may switch to the woken thread
    // (higher priority, synchronous readiness) and that thread may change the lists.
    const std::vector<Waiter*> snapshot = it->second;
    std::vector<std::pair<uint32_t, uint64_t>> wake;
    for (Waiter* w : snapshot) {
        if (w->satisfied) continue;
        if (satisfy(*w, key)) wake.emplace_back(w->rec->tid, w->serial);
    }
    for (const auto& [tid, serial] : wake) {
        ThreadRec* r = rec_of(tid);
        if (!r || !r->waiting || r->waiting->serial != serial) continue;  // it already returned (timeout raced)
        s_.set_event(r->wake, 0, nullptr);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Timers and DPCs
// ---------------------------------------------------------------------------------------------------------------------
void SchedAdapter::purge_timers() {
    if (!retired_.empty() && !s_.in_dispatch_context()) retired_.clear();
}

void SchedAdapter::retire_timer(uint32_t va) {
    auto it = timers_.find(va);
    if (it == timers_.end()) return;
    it->second->dead = true;
    s_.close(it->second->handle);
    retired_.push_back(std::move(it->second));
    timers_.erase(it);
    purge_timers();
}

bool SchedAdapter::set_timer(uint32_t timer, int64_t due, int32_t period_ms, uint32_t dpc) {
    purge_timers();
    if (period_ms < 0) {
        error("KeSetTimerEx: negative period");
        return false;
    }
    TimerRec* t;
    auto it = timers_.find(timer);
    if (it != timers_.end()) {
        t = it->second.get();
    } else {
        uint32_t h = 0;
        if (s_.create_timer(true, &h) != NGB_STATUS_SUCCESS) {
            error("no scheduler timer for KTIMER " + kshim::hex32(timer));
            return false;
        }
        t = new TimerRec{this, timer, h, 0, false};
        timers_[timer].reset(t);
    }
    t->dpc = dpc;
    t->periodic = period_ms > 0;
    t->period_ms = period_ms;
    t->due_ns = absolute_100ns(s_.now_ns() / 100, due) * 100;
    int was = 0;
    s_.set_timer(t->handle, due, period_ms, &SchedAdapter::timer_fired, t, &was);
    return was != 0;
}

bool SchedAdapter::cancel_timer(uint32_t timer) {
    auto it = timers_.find(timer);
    if (it == timers_.end()) return false;
    int was = 0;
    s_.cancel_timer(it->second->handle, &was);
    retire_timer(timer);
    return was != 0;
}

void SchedAdapter::timer_fired(void* ctx) {
    TimerRec* t = static_cast<TimerRec*>(ctx);
    if (!t->dead) t->self->on_timer(t);
}

void SchedAdapter::on_timer(TimerRec* t) {
    // Dispatch context. The KTIMER becomes signalled in guest memory, its waiters are satisfied, its DPC is queued
    // (SystemArgument1/2 = the low/high halves of the interrupt time, unverified NT detail).
    ++stats_.timers_fired;
    const uint32_t va = t->va, dpc = t->dpc;
    const bool periodic = t->periodic;
    k_->mem.wr32(va + 4, 1);
    signalled(va);
    if (dpc) {
        const uint64_t now = interrupt_time();
        if (k_->KeInsertQueueDpc(dpc, static_cast<uint32_t>(now), static_cast<uint32_t>(now >> 32)) == 0) {
            // already queued: NT drops the second insertion too
        }
    }
    if (!periodic) {  // a one-shot timer is done: release its scheduler timer (freed after this service pass)
        auto it = timers_.find(va);
        if (it != timers_.end() && it->second.get() == t) retire_timer(va);
    }
}

bool SchedAdapter::queue_dpc(uint32_t dpc, uint32_t a1, uint32_t a2) {
    if (dpcs_.count(dpc)) return false;
    const uint64_t seq = ++dpc_seq_;
    dpcs_[dpc] = seq;
    s_.queue_dpc([this, dpc, seq, a1, a2] { run_dpc(dpc, seq, a1, a2); });
    return true;
}

bool SchedAdapter::defer(int64_t delay_100ns, void (*fn)(void* ctx), void* ctx) {
    if (!fn) return false;
    if (delay_100ns <= 0) return s_.queue_dpc([fn, ctx] { fn(ctx); }) == NGB_STATUS_SUCCESS;
    uint32_t h = 0;
    if (s_.create_timer(false, &h) != NGB_STATUS_SUCCESS) return false;
    DeferRec* d = new DeferRec{this, h, fn, ctx};
    const ngb_status st = s_.set_timer_ns(
        h, delay_100ns * 100, 0,
        [](void* p) {
            DeferRec* r = static_cast<DeferRec*>(p);
            if (!r->self->defers_.erase(r)) return;  // freed by detach
            void (*f)(void*) = r->fn;
            void* c = r->ctx;
            r->self->s_.close(r->handle);
            delete r;
            f(c);
        },
        d);
    if (st != NGB_STATUS_SUCCESS) {
        s_.close(h);
        delete d;
        return false;
    }
    defers_.insert(d);
    return true;
}

bool SchedAdapter::queue_user_apc(uint32_t tid, void (*fn)(void* ctx), void* ctx) {
    if (!fn || !rec_of(tid)) return false;
    struct Box {
        void (*fn)(void*);
        void* ctx;
    };
    Box* b = new Box{fn, ctx};
    const ngb_status st = s_.queue_apc(
        tid,
        [](void* p, void*, void*) {
            Box* x = static_cast<Box*>(p);
            void (*f)(void*) = x->fn;
            void* c = x->ctx;
            delete x;
            f(c);
        },
        b, nullptr, nullptr, true);
    if (st != NGB_STATUS_SUCCESS) {
        delete b;
        return false;
    }
    return true;
}

bool SchedAdapter::remove_dpc(uint32_t dpc) {
    if (!dpcs_.erase(dpc)) return false;
    ++stats_.dpcs_removed;
    return true;
}

// Prepares the DPC/ISR context for one call: fresh stack below its KPCR block, KPCR.Irql = the IRQL it runs at,
// PrcbData.CurrentThread = the interrupted guest thread (0 outside one).
void SchedAdapter::enter_service_ctx(const ngb_guest_ctx* interrupted) {
    dpc_ctx_->esp = dpc_ctx_->fs_base;
    k_->mem.wr8(dpc_ctx_->fs_base + 0x24, k_->KeGetCurrentIrql());
    k_->mem.wr32(dpc_ctx_->fs_base + 0x28, interrupted ? interrupted->thread_object : 0u);
}

void SchedAdapter::run_dpc(uint32_t dpc, uint64_t seq, uint32_t a1, uint32_t a2) {
    auto it = dpcs_.find(dpc);
    if (it == dpcs_.end() || it->second != seq || !k_) return;  // removed (KeRemoveQueueDpc) or re-queued since
    dpcs_.erase(it);
    ++stats_.dpcs_run;
    k_->mem.wr8(dpc + 2, 0);  // KDPC.Inserted
    const uint32_t routine = k_->mem.rd32(dpc + 0xC), context = k_->mem.rd32(dpc + 0x10);
    const uint8_t irql = k_->KeGetCurrentIrql();
    if (irql < 2) k_->KfRaiseIrql(2);
    static const bool dpc_trace = std::getenv("NGB_DPC_TRACE") != nullptr;  // local triage; read once
    if (dpc_trace) {
        char b[128];
        std::snprintf(b, sizeof b, "glue: dpc %08x routine %08x context %08x args %08x %08x", dpc, routine, context, a1, a2);
        k_->diag.warn(b);
    }
    {
        CtxScope scope(dpc_ctx_.get());
        enter_service_ctx(scope.prev);
        in_dpc_ = true;
        const uint32_t args[4] = {dpc, context, a1, a2};  // PKDEFERRED_ROUTINE(Dpc, DeferredContext, Arg1, Arg2)
        if (routine) call_guest(*dpc_ctx_, routine, args, 4);
        in_dpc_ = false;
    }
    if (irql < 2) k_->KfLowerIrql(irql);
}

// ---------------------------------------------------------------------------------------------------------------------
// Device interrupts (KSHIM_SCHED_GLUE.md section 5a)
// ---------------------------------------------------------------------------------------------------------------------
uint32_t SchedAdapter::bus_level(dev::IrqSource src) {
    switch (src) {
        case dev::IrqSource::Nv2a: return 3;  // "GPU", IRQ 3
        case dev::IrqSource::Apu: return 5;   // "APU", IRQ 5
        case dev::IrqSource::Ac97: return 6;  // "ACI", IRQ 6
        case dev::IrqSource::Usb0: return 1;  // "USB0", IRQ 1 (same table; HalGetInterruptVector(1) on the harness)
        case dev::IrqSource::Usb1: return 9;  // "USB1", IRQ 9 (same table, (1); unverified)
        default: return kshim::Kernel::kMaxBusLevel + 1;  // no line
    }
}

void SchedAdapter::set_line(uint32_t level, bool asserted) {
    if (level > kshim::Kernel::kMaxBusLevel) return;
    const uint32_t bit = 1u << level;
    if (!asserted) {
        lines_.fetch_and(~bit, std::memory_order_acq_rel);
        return;
    }
    if (!(lines_.fetch_or(bit, std::memory_order_acq_rel) & bit)) s_.post_interrupt(level);  // rising edge
}

void SchedAdapter::interrupt_changed(uint32_t level) {
    // Connected, disconnected, enabled or masked. A line that is already asserted is delivered once an ISR can take
    // it (a level-triggered line keeps interrupting until its device is acknowledged).
    if (!k_ || level > kshim::Kernel::kMaxBusLevel) return;
    // The vector masks at its connected KINTERRUPT's IRQL (the one KeSynchronizeExecution raises to), else at the
    // bus level's default.
    const uint32_t obj = k_->interrupt_object(level);
    s_.set_interrupt_irql(level, obj ? static_cast<uint8_t>(k_->mem.rd32(obj + 0x0C))
                                     : static_cast<uint8_t>(kshim::Kernel::kMaxBusLevel - level));
    if (!line(level) || !obj) return;
    redelivery_ &= ~(1u << level);
    s_.post_interrupt(level);
}

void SchedAdapter::isr_entry(void* ctx, uint32_t vector) { static_cast<SchedAdapter*>(ctx)->run_isr(vector); }

void SchedAdapter::run_isr(uint32_t level) {
    // Dispatch context, inside a scheduler service pass: never from the device's own call or a signal handler.
    if (!k_ || level > kshim::Kernel::kMaxBusLevel) return;
    const uint32_t bit = 1u << level;
    if (!(redelivery_ & bit)) storm_[level] = 0;  // a fresh delivery (edge or connect), not our own re-post
    redelivery_ &= ~bit;
    if (!line(level)) {
        ++stats_.irqs_spurious;
        return;
    }
    const uint32_t intr = k_->interrupt_object(level);
    if (!intr) {
        ++stats_.irqs_masked;
        return;
    }
    const uint32_t routine = k_->mem.rd32(intr + 0x00), context = k_->mem.rd32(intr + 0x04);
    const uint8_t irql = static_cast<uint8_t>(k_->mem.rd32(intr + 0x0C));
    const bool level_sensitive = k_->mem.rd8(intr + 0x12) == 0;
    const uint8_t old = k_->KeGetCurrentIrql();
    if (irql > old) k_->KfRaiseIrql(irql);
    uint32_t claimed = 0;
    {
        CtxScope scope(dpc_ctx_.get());  // ISRs and DPCs never nest (one service pass at a time): one stack
        enter_service_ctx(scope.prev);
        const uint32_t args[2] = {intr, context};  // PKSERVICE_ROUTINE(Interrupt, ServiceContext), stdcall
        if (routine) claimed = call_guest(*dpc_ctx_, routine, args, 2);
    }
    if (irql > old) k_->KfLowerIrql(old);
    ++stats_.isrs_run;
    if (!(claimed & 0xFF)) ++stats_.isrs_unclaimed;
    if (!level_sensitive || !line(level)) return;  // acknowledged (or latched: one call per edge)
    if (++storm_[level] < kStormLimit) {
        redelivery_ |= bit;
        s_.post_interrupt(level);  // still asserted: interrupts again, in this same service pass
        return;
    }
    ++stats_.irq_storms;
    error("interrupt storm on bus level " + std::to_string(level) + ": the ISR at " + kshim::hex32(routine) +
          " returned " + std::to_string(kStormLimit) + " times with its line still asserted; not re-delivered until "
          "the line rises again");
}

uint32_t SchedAdapter::call_guest(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t n) {
    return calls_.call(ctx, routine, args, n);
}

}  // namespace ngb::glue

namespace ngb::glue {

std::string SchedAdapter::wait_dump() const {
    std::string s;
    char b[256];
    auto who = [](uint32_t by, char* out, size_t n) {
        if (by == kByDpc) std::snprintf(out, n, "dpc");
        else if (by == kByDispatch) std::snprintf(out, n, "dispatch");
        else std::snprintf(out, n, "t%u", by);
    };
    auto describe_key = [&](uint32_t key) {
        // DISPATCHER_HEADER: Type (byte 0), SignalState (dword at 4) (NT layout, as the kernel shim keeps it).
        uint32_t type = 0, sig = 0;
        if (k_ && k_->mem.valid(key, 8)) {
            type = k_->mem.rd8(key);
            sig = k_->mem.rd32(key + 4);
        }
        const auto li = lists_.find(key);
        std::snprintf(b, sizeof b, "      object %08x type %u signal %d waiters %zu", key, type, int32_t(sig),
                      li == lists_.end() ? size_t(0) : li->second.size());
        s += b;
        const auto si = signal_trace_.find(key);
        if (si != signal_trace_.end()) {
            char w[16];
            who(si->second.by, w, sizeof w);
            std::snprintf(b, sizeof b, "; signalled %llu times, last by %s at %lld ms\n",
                          (unsigned long long)si->second.count, w, (long long)(si->second.at_ns / 1000000));
        } else {
            std::snprintf(b, sizeof b, "; never signalled%s\n", trace_signals_ ? "" : " (signal trace off)");
        }
        s += b;
    };
    std::snprintf(b, sizeof b, "threads (now %lld ms): %zu records, current t%u\n", (long long)(s_.now_ns() / 1000000),
                  threads_.size(), s_.current_thread());
    s += b;
    for (const auto& kv : threads_) {
        const ThreadRec& r = *kv.second;
        std::snprintf(b, sizeof b, "  t%u %s prio %d base %+d%s esp %08x start %08x ctx %08x\n", r.tid,
                      r.exited ? "exited" : sched::to_string(s_.thread_state(r.tid)), s_.get_priority(r.tid),
                      r.base_increment, r.abandoned ? " abandoned" : "", r.ctx.esp, r.start.start_routine, r.start.context1);
        s += b;
        if (r.waiting) {
            std::snprintf(b, sizeof b, "    waits %s on %u object(s), serial %llu\n", r.waiting->wait_all ? "all" : "any",
                          r.waiting->count, (unsigned long long)r.waiting->serial);
            s += b;
            for (uint32_t i = 0; i < r.waiting->count; ++i) describe_key(r.waiting->keys[i]);
        }
    }
    std::snprintf(b, sizeof b, "  timers armed %zu, dpcs queued %zu, wait lists %zu\n", timers_.size(), dpcs_.size(),
                  lists_.size());
    s += b;
    for (const auto& kv : timers_) {
        const TimerRec& t = *kv.second;
        std::snprintf(b, sizeof b, "    timer %08x due %lld ms (now %lld ms) period %d ms dpc %08x routine %08x\n", t.va,
                      (long long)(t.due_ns / 1000000), (long long)(s_.now_ns() / 1000000), t.period_ms, t.dpc,
                      t.dpc && k_ ? k_->mem.rd32(t.dpc + 0xC) : 0u);
        s += b;
    }
    const GlueStats& g = stats_;
    std::snprintf(b, sizeof b,
                  "  stats: waits %llu blocked %llu by-signal %llu timeouts %llu timers %llu dpcs %llu isrs %llu "
                  "unclaimed %llu masked %llu storms %llu\n",
                  (unsigned long long)g.waits, (unsigned long long)g.waits_blocked,
                  (unsigned long long)g.waits_satisfied_by_signal, (unsigned long long)g.waits_timed_out,
                  (unsigned long long)g.timers_fired, (unsigned long long)g.dpcs_run, (unsigned long long)g.isrs_run,
                  (unsigned long long)g.isrs_unclaimed, (unsigned long long)g.irqs_masked,
                  (unsigned long long)g.irq_storms);
    s += b;
    const sched::Stats& ss = s_.stats();  // IRQL model (KINT-3): what a raised IRQL held back
    std::snprintf(b, sizeof b,
                  "  irql: now %u deferred isrs %llu dpcs %llu switches %llu lowerings-serviced %llu raised spins %llu "
                  "raised blocks %llu\n",
                  unsigned(s_.irql()), (unsigned long long)ss.irql_deferred_isrs,
                  (unsigned long long)ss.irql_deferred_dpcs, (unsigned long long)ss.irql_deferred_switches,
                  (unsigned long long)ss.irql_lower_services, (unsigned long long)ss.spin_waits_raised,
                  (unsigned long long)ss.raised_blocks);
    s += b;
    if (trace_signals_) {
        // Objects signalled but nobody waits on now (most signalled first, up to 8): the "who signals what" side.
        std::vector<std::pair<uint64_t, uint32_t>> top;
        for (const auto& kv : signal_trace_) top.emplace_back(kv.second.count, kv.first);
        std::sort(top.rbegin(), top.rend());
        for (size_t i = 0; i < top.size() && i < 8; ++i) {
            const SignalRec& sr = signal_trace_.at(top[i].second);
            char w[16];
            who(sr.by, w, sizeof w);
            std::snprintf(b, sizeof b, "  signalled %08x: %llu times, last by %s\n", top[i].second,
                          (unsigned long long)sr.count, w);
            s += b;
        }
    }
    return s;
}

}  // namespace ngb::glue
