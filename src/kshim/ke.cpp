// SPDX-License-Identifier: GPL-3.0-or-later
// Dispatcher objects (events, semaphores, mutants, timers, DPC structures) kept in guest memory, the Nt handle
// wrappers around them, waits/threads/timers forwarded to the scheduler (sched_iface.h), time services and IRQL.
// DISPATCHER_HEADER: Type u8 @0, Absolute u8 @1, Size u8 @2 (in ULONGs), Inserted u8 @3, SignalState i32 @4,
// WaitListHead LIST_ENTRY @8. KSEMAPHORE.Limit @0x10. KMUTANT: MutantListEntry @0x10, OwnerThread @0x18,
// Abandoned @0x1C. KTIMER: DueTime @0x10, TimerListEntry @0x18, Dpc @0x20, Period @0x24. KDPC: Type i16 @0,
// Inserted @2, DpcListEntry @4, DeferredRoutine @0xC, DeferredContext @0x10, SystemArgument1/2 @0x14/0x18.
// (nxdk lib/xboxkrnl/xboxkrnl.h, CC0-1.0, layouts only.)
#include <cstdio>
#include <cstring>

#include "kernel.hpp"
#include "wait_watch.hpp"

namespace ngb::kshim {

namespace {
constexpr uint32_t kMaxWaitObjects = 64;
constexpr int16_t kDpcObject = 19;
}  // namespace

static void init_header(GuestMemory& m, uint32_t va, uint8_t type, uint8_t size_ulongs, int32_t signal) {
    m.wr8(va, type);
    m.wr8(va + 1, 0);
    m.wr8(va + 2, size_ulongs);
    m.wr8(va + 3, 0);
    m.wr32(va + 4, static_cast<uint32_t>(signal));
    m.wr32(va + 8, va + 8);  // empty WaitListHead
    m.wr32(va + 12, va + 8);
}

// ---- IWaitTarget ----

bool Kernel::is_signalled(uint32_t key, uint32_t tid) {
    const uint8_t type = mem.rd8(key);
    const int32_t sig = static_cast<int32_t>(mem.rd32(key + 4));
    switch (type) {
        case dobj::Mutant: {
            auto it = mutant_owner_.find(key);
            return sig > 0 || (it != mutant_owner_.end() && it->second == tid);
        }
        case dobj::EventNotification: case dobj::EventSynchronization: case dobj::Semaphore: case dobj::Thread:
        case dobj::TimerNotification: case dobj::TimerSynchronization:
            return sig > 0;
        default:
            diag.error("wait on " + hex32(key) + ": not a dispatcher object (type " + std::to_string(type) + ")");
            return false;
    }
}

bool Kernel::try_satisfy(uint32_t key, uint32_t tid) {
    if (!is_signalled(key, tid)) return false;
    const uint8_t type = mem.rd8(key);
    const int32_t sig = static_cast<int32_t>(mem.rd32(key + 4));
    switch (type) {
        case dobj::EventSynchronization: case dobj::TimerSynchronization: mem.wr32(key + 4, 0); break;
        case dobj::Semaphore: mem.wr32(key + 4, static_cast<uint32_t>(sig - 1)); break;
        case dobj::Mutant:
            mem.wr32(key + 4, static_cast<uint32_t>(sig - 1));  // 1 = free; <= 0 owned (recursion depth = 1 - sig)
            mutant_owner_[key] = tid;
            mem.wr32(key + 0x18, sched.current_thread_object());
            break;
        default: break;  // notification events/timers and threads stay signalled
    }
    return true;
}

bool Kernel::take_abandoned(uint32_t key) {
    if (mem.rd8(key) != dobj::Mutant || !mem.rd8(key + 0x1C)) return false;
    mem.wr8(key + 0x1C, 0);  // NT clears Abandoned when the mutant is acquired (STATUS_ABANDONED once)
    return true;
}

// ---- events, semaphores, mutants ----

void Kernel::KeInitializeEvent(uint32_t ev, uint32_t type, uint32_t state) {
    init_header(mem, ev, type ? dobj::EventSynchronization : dobj::EventNotification, 4, (state & 0xFF) ? 1 : 0);
}

int32_t Kernel::KeSetEvent(uint32_t ev, int32_t, uint32_t) {
    const int32_t prev = static_cast<int32_t>(mem.rd32(ev + 4));
    mem.wr32(ev + 4, 1);
    signal(ev);
    return prev;
}

int32_t Kernel::KeResetEvent(uint32_t ev) {
    const int32_t prev = static_cast<int32_t>(mem.rd32(ev + 4));
    mem.wr32(ev + 4, 0);
    return prev;
}

int32_t Kernel::KePulseEvent(uint32_t ev, int32_t inc, uint32_t wait) {
    const int32_t prev = KeSetEvent(ev, inc, wait);  // waiters are released by the scheduler on signalled()
    mem.wr32(ev + 4, 0);
    return prev;
}

void Kernel::KeInitializeSemaphore(uint32_t sem, int32_t count, int32_t limit) {
    init_header(mem, sem, dobj::Semaphore, 5, count);
    mem.wr32(sem + 0x10, static_cast<uint32_t>(limit));
}

int32_t Kernel::KeReleaseSemaphore(uint32_t sem, int32_t, int32_t adjustment, uint32_t) {
    const int32_t prev = static_cast<int32_t>(mem.rd32(sem + 4));
    const int32_t limit = static_cast<int32_t>(mem.rd32(sem + 0x10));
    const int64_t next = int64_t(prev) + adjustment;
    if (adjustment <= 0 || next > limit) {
        diag.error("KeReleaseSemaphore: " + hex32(sem) + " count " + std::to_string(prev) + " + " +
                   std::to_string(adjustment) + " exceeds limit " + std::to_string(limit) +
                   " (STATUS_SEMAPHORE_LIMIT_EXCEEDED)");
        return prev;
    }
    mem.wr32(sem + 4, static_cast<uint32_t>(next));
    signal(sem);
    return prev;
}

void Kernel::KeInitializeMutant(uint32_t m, uint32_t initial_owner) {
    const bool owned = (initial_owner & 0xFF) != 0;
    init_header(mem, m, dobj::Mutant, 8, owned ? 0 : 1);
    mem.wr32(m + 0x10, m + 0x10);
    mem.wr32(m + 0x14, m + 0x10);
    mem.wr32(m + 0x18, owned ? sched.current_thread_object() : 0);
    mem.wr8(m + 0x1C, 0);
    if (owned) mutant_owner_[m] = sched.current_thread();
    else mutant_owner_.erase(m);
}

int32_t Kernel::KeReleaseMutant(uint32_t m, int32_t, uint32_t abandoned, uint32_t) {
    const int32_t prev = static_cast<int32_t>(mem.rd32(m + 4));
    auto it = mutant_owner_.find(m);
    if (!(abandoned & 0xFF) && (it == mutant_owner_.end() || it->second != sched.current_thread())) {
        diag.error("KeReleaseMutant: " + hex32(m) + " is not owned by the current thread (STATUS_MUTANT_NOT_OWNED)");
        return prev;
    }
    const int32_t next = (abandoned & 0xFF) ? 1 : prev + 1;
    mem.wr32(m + 4, static_cast<uint32_t>(next));
    if (abandoned & 0xFF) mem.wr8(m + 0x1C, 1);
    if (next > 0) {
        mutant_owner_.erase(m);
        mem.wr32(m + 0x18, 0);
        signal(m);
    }
    return prev;
}

NTSTATUS Kernel::create_sync(ObType type, uint32_t handle_va, uint32_t oa_va, uint32_t& body) {
    if (!mem.valid(handle_va, 4)) return st::ACCESS_VIOLATION;
    std::string name;
    if (oa_va && mem.rd32(oa_va + 4)) {
        NTSTATUS err;
        if (!object_name(oa_va, name, err)) return err;
    }
    NTSTATUS s = ob.create(type, name, body);
    if (s == st::OBJECT_NAME_COLLISION) {
        // NT: creating a named object that exists opens it and returns STATUS_OBJECT_NAME_EXISTS.
        Object* o = ob.get(body);
        if (!o || o->type != type) return st::OBJECT_TYPE_MISMATCH;
        uint32_t h = 0;
        s = ob.insert_handle(body, h);
        if (!nt_success(s)) return s;
        mem.wr32(handle_va, h);
        body = 0;  // tells the caller not to initialise it again
        return st::OBJECT_NAME_EXISTS;
    }
    return s;
}

namespace {
NTSTATUS finish_create(ObjectManager& ob, GuestMemory& mem, uint32_t body, uint32_t handle_va) {
    uint32_t h = 0;
    const NTSTATUS s = ob.insert_handle(body, h);
    ob.dereference(body);
    if (nt_success(s)) mem.wr32(handle_va, h);
    return s;
}
}  // namespace

NTSTATUS Kernel::NtCreateEvent(uint32_t handle_va, uint32_t oa_va, uint32_t type, uint32_t initial) {
    if (type > 1) return st::INVALID_PARAMETER;
    uint32_t body = 0;
    const NTSTATUS s = create_sync(ObType::Event, handle_va, oa_va, body);
    if (s == st::OBJECT_NAME_EXISTS || !nt_success(s)) return s;
    KeInitializeEvent(body, type, initial);
    return finish_create(ob, mem, body, handle_va);
}

NTSTATUS Kernel::NtCreateSemaphore(uint32_t handle_va, uint32_t oa_va, int32_t initial, int32_t maximum) {
    if (maximum <= 0 || initial < 0 || initial > maximum) return st::INVALID_PARAMETER;
    uint32_t body = 0;
    const NTSTATUS s = create_sync(ObType::Semaphore, handle_va, oa_va, body);
    if (s == st::OBJECT_NAME_EXISTS || !nt_success(s)) return s;
    KeInitializeSemaphore(body, initial, maximum);
    return finish_create(ob, mem, body, handle_va);
}

NTSTATUS Kernel::NtCreateMutant(uint32_t handle_va, uint32_t oa_va, uint32_t initial_owner) {
    uint32_t body = 0;
    const NTSTATUS s = create_sync(ObType::Mutant, handle_va, oa_va, body);
    if (s == st::OBJECT_NAME_EXISTS || !nt_success(s)) return s;
    KeInitializeMutant(body, initial_owner);
    Object* o = ob.get(body);
    const uint32_t m = body;
    o->on_delete = [this, m](Object&) { mutant_owner_.erase(m); };
    return finish_create(ob, mem, body, handle_va);
}

namespace {
template <typename F>
NTSTATUS with_object(ObjectManager& ob, uint32_t h, ObType t, F f) {
    uint32_t body = 0;
    const NTSTATUS s = ob.by_handle(h, static_cast<uint32_t>(t), body, false);
    if (!nt_success(s)) return s;
    return f(body);
}
}  // namespace

NTSTATUS Kernel::NtSetEvent(uint32_t h, uint32_t prev_va) {
    return with_object(ob, h, ObType::Event, [&](uint32_t b) {
        const int32_t p = KeSetEvent(b, 0, 0);
        if (prev_va) mem.wr32(prev_va, static_cast<uint32_t>(p));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtClearEvent(uint32_t h) {
    return with_object(ob, h, ObType::Event, [&](uint32_t b) { KeResetEvent(b); return st::SUCCESS; });
}

NTSTATUS Kernel::NtPulseEvent(uint32_t h, uint32_t prev_va) {
    return with_object(ob, h, ObType::Event, [&](uint32_t b) {
        const int32_t p = KePulseEvent(b, 0, 0);
        if (prev_va) mem.wr32(prev_va, static_cast<uint32_t>(p));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtQueryEvent(uint32_t h, uint32_t info_va) {
    return with_object(ob, h, ObType::Event, [&](uint32_t b) {
        mem.wr32(info_va, mem.rd8(b) == dobj::EventSynchronization ? 1 : 0);  // EVENT_TYPE
        mem.wr32(info_va + 4, mem.rd32(b + 4));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtReleaseSemaphore(uint32_t h, int32_t count, uint32_t prev_va) {
    return with_object(ob, h, ObType::Semaphore, [&](uint32_t b) -> NTSTATUS {
        const int32_t prev = static_cast<int32_t>(mem.rd32(b + 4));
        const int32_t limit = static_cast<int32_t>(mem.rd32(b + 0x10));
        if (count <= 0) return st::INVALID_PARAMETER;
        if (int64_t(prev) + count > limit) return st::SEMAPHORE_LIMIT_EXCEEDED;
        KeReleaseSemaphore(b, 0, count, 0);
        if (prev_va) mem.wr32(prev_va, static_cast<uint32_t>(prev));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtQuerySemaphore(uint32_t h, uint32_t info_va) {
    return with_object(ob, h, ObType::Semaphore, [&](uint32_t b) {
        mem.wr32(info_va, mem.rd32(b + 4));
        mem.wr32(info_va + 4, mem.rd32(b + 0x10));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtReleaseMutant(uint32_t h, uint32_t prev_va) {
    return with_object(ob, h, ObType::Mutant, [&](uint32_t b) -> NTSTATUS {
        auto it = mutant_owner_.find(b);
        if (it == mutant_owner_.end() || it->second != sched.current_thread()) return st::MUTANT_NOT_OWNED;
        const int32_t p = KeReleaseMutant(b, 0, 0, 0);
        if (prev_va) mem.wr32(prev_va, static_cast<uint32_t>(p));
        return st::SUCCESS;
    });
}

NTSTATUS Kernel::NtQueryMutant(uint32_t h, uint32_t info_va) {
    return with_object(ob, h, ObType::Mutant, [&](uint32_t b) {
        auto it = mutant_owner_.find(b);
        mem.wr32(info_va, mem.rd32(b + 4));
        mem.wr8(info_va + 4, it != mutant_owner_.end() && it->second == sched.current_thread() ? 1 : 0);
        mem.wr8(info_va + 5, mem.rd8(b + 0x1C));
        mem.wr16(info_va + 6, 0);
        return st::SUCCESS;
    });
}

// ---- waits (forwarded) ----

NTSTATUS Kernel::do_wait(const uint32_t* keys, uint32_t count, bool wait_all, bool alertable, uint32_t timeout_va,
                         const char* who) {
    int64_t t = 0;
    const int64_t* tp = nullptr;
    if (timeout_va) {
        t = to_interrupt_time(static_cast<int64_t>(mem.rd64(timeout_va)));
        tp = &t;
    }
    // Wait watch (wait_watch.hpp): a blocking wait is recorded with its first object, so a stall report can name it.
    // A zero timeout (a poll) never blocks and is not recorded.
    uint64_t watch = 0;
    if (!tp || t != static_cast<int64_t>(sched.interrupt_time())) {
        const int type = mem.valid(keys[0], 1) ? mem.rd8(keys[0]) : -1;
        const bool cs = !std::strcmp(who, "RtlEnterCriticalSection");
        char what[64];
        std::snprintf(what, sizeof what, "obj=%s@0x%08x%s", cs ? "CriticalSection" : ngb::kshim::waitwatch::type_name(type), keys[0],
                      count > 1 ? (wait_all ? " +all" : " +any") : "");
        const int64_t now = static_cast<int64_t>(sched.interrupt_time());
        watch = ngb::kshim::waitwatch::begin(who, cs ? "the owning thread leaving the critical section" : ngb::kshim::waitwatch::expected_source(type),
                                 what, sched.current_thread(), now * 100, tp ? (t > now ? (t - now) / 10000 : 0) : -1);
    }
    const NTSTATUS s = sched.wait(*this, keys, count, wait_all, alertable, tp);
    ngb::kshim::waitwatch::end(watch);
    if (s == st::INTERNAL_ERROR)
        diag.error(std::string(who) + ": the wait can never be satisfied (no runnable thread would signal it)");
    tick();
    return s;
}

NTSTATUS Kernel::handle_key(uint32_t h, uint32_t& key, const char* who) {
    if (h == 0xFFFFFFFE) {  // NtCurrentThread(): waiting on yourself never ends
        diag.error(std::string(who) + ": wait on the current thread's pseudo-handle");
        return st::INVALID_HANDLE;
    }
    Object* o = ob.from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    switch (o->type) {
        case ObType::Event: case ObType::Semaphore: case ObType::Mutant: case ObType::Timer: case ObType::Thread:
            key = o->body;
            return st::SUCCESS;
        case ObType::File:
            key = 0;  // synchronous I/O: a file object is always signalled
            return st::SUCCESS;
        default:
            return st::OBJECT_TYPE_MISMATCH;
    }
}

NTSTATUS Kernel::NtWaitForSingleObject(uint32_t h, uint32_t alertable, uint32_t timeout_va) {
    return NtWaitForSingleObjectEx(h, 0, alertable, timeout_va);
}

NTSTATUS Kernel::NtWaitForSingleObjectEx(uint32_t h, uint32_t, uint32_t alertable, uint32_t timeout_va) {
    uint32_t key = 0;
    const NTSTATUS s = handle_key(h, key, "NtWaitForSingleObjectEx");
    if (!nt_success(s)) return s;
    if (!key) return st::WAIT_0;
    return do_wait(&key, 1, false, (alertable & 0xFF) != 0, timeout_va, "NtWaitForSingleObjectEx");
}

NTSTATUS Kernel::NtWaitForMultipleObjectsEx(uint32_t count, uint32_t handles_va, uint32_t wait_type, uint32_t,
                                            uint32_t alertable, uint32_t timeout_va) {
    if (count == 0 || count > kMaxWaitObjects || wait_type > 1) return st::INVALID_PARAMETER;
    uint32_t keys[kMaxWaitObjects];
    for (uint32_t i = 0; i < count; ++i) {
        const NTSTATUS s = handle_key(mem.rd32(handles_va + 4 * i), keys[i], "NtWaitForMultipleObjectsEx");
        if (!nt_success(s)) return s;
        if (!keys[i]) {
            if (wait_type == 1) return st::WAIT_0 + i;  // WaitAny: a file handle is already signalled
            diag.error("NtWaitForMultipleObjectsEx: file handles in a WaitAll are not supported");
            return st::INVALID_PARAMETER;
        }
    }
    return do_wait(keys, count, wait_type == 0, (alertable & 0xFF) != 0, timeout_va, "NtWaitForMultipleObjectsEx");
}

NTSTATUS Kernel::KeWaitForSingleObject(uint32_t object, uint32_t, uint32_t, uint32_t alertable, uint32_t timeout_va) {
    return do_wait(&object, 1, false, (alertable & 0xFF) != 0, timeout_va, "KeWaitForSingleObject");
}

NTSTATUS Kernel::KeWaitForMultipleObjects(uint32_t count, uint32_t objects_va, uint32_t wait_type, uint32_t, uint32_t,
                                          uint32_t alertable, uint32_t timeout_va, uint32_t) {
    if (count == 0 || count > kMaxWaitObjects || wait_type > 1) return st::INVALID_PARAMETER;
    uint32_t keys[kMaxWaitObjects];
    for (uint32_t i = 0; i < count; ++i) keys[i] = mem.rd32(objects_va + 4 * i);
    return do_wait(keys, count, wait_type == 0, (alertable & 0xFF) != 0, timeout_va, "KeWaitForMultipleObjects");
}

NTSTATUS Kernel::KeDelayExecutionThread(uint32_t, uint32_t alertable, uint32_t interval_va) {
    const NTSTATUS s = sched.delay(to_interrupt_time(static_cast<int64_t>(mem.rd64(interval_va))), (alertable & 0xFF) != 0);
    tick();
    return s;
}

void Kernel::KeStallExecutionProcessor(uint32_t us) {
    sched.stall_us(us);
    tick();
}

NTSTATUS Kernel::NtYieldExecution() {
    const NTSTATUS s = sched.yield_execution();
    tick();
    return s;
}

// ---- timers and DPCs ----

void Kernel::KeInitializeTimerEx(uint32_t timer, uint32_t type) {
    init_header(mem, timer, type ? dobj::TimerSynchronization : dobj::TimerNotification, 10, 0);
    mem.wr64(timer + 0x10, 0);
    mem.wr32(timer + 0x18, 0);
    mem.wr32(timer + 0x1C, 0);
    mem.wr32(timer + 0x20, 0);
    mem.wr32(timer + 0x24, 0);
}

uint32_t Kernel::KeSetTimer(uint32_t timer, int64_t due, uint32_t dpc) { return KeSetTimerEx(timer, due, 0, dpc); }

uint32_t Kernel::KeSetTimerEx(uint32_t timer, int64_t due, int32_t period, uint32_t dpc) {
    mem.wr32(timer + 4, 0);
    mem.wr64(timer + 0x10, static_cast<uint64_t>(due));
    mem.wr32(timer + 0x20, dpc);
    mem.wr32(timer + 0x24, static_cast<uint32_t>(period));
    return sched.set_timer(timer, to_interrupt_time(due), period, dpc) ? 1 : 0;
}

uint32_t Kernel::KeCancelTimer(uint32_t timer) { return sched.cancel_timer(timer) ? 1 : 0; }

void Kernel::KeInitializeDpc(uint32_t dpc, uint32_t routine, uint32_t context) {
    mem.wr16(dpc, static_cast<uint16_t>(kDpcObject));
    mem.wr8(dpc + 2, 0);
    mem.wr8(dpc + 3, 0);
    mem.wr32(dpc + 4, 0);
    mem.wr32(dpc + 8, 0);
    mem.wr32(dpc + 0xC, routine);
    mem.wr32(dpc + 0x10, context);
    mem.wr32(dpc + 0x14, 0);
    mem.wr32(dpc + 0x18, 0);
}

uint32_t Kernel::KeInsertQueueDpc(uint32_t dpc, uint32_t a1, uint32_t a2) {
    // Fill the KDPC before queueing: a real scheduler may run the DPC inside queue_dpc (no thread to preempt).
    const uint8_t was = mem.rd8(dpc + 2);
    const uint32_t o1 = mem.rd32(dpc + 0x14), o2 = mem.rd32(dpc + 0x18);
    mem.wr8(dpc + 2, 1);
    mem.wr32(dpc + 0x14, a1);
    mem.wr32(dpc + 0x18, a2);
    if (!sched.queue_dpc(dpc, a1, a2)) {  // already queued: NT leaves the KDPC untouched
        mem.wr8(dpc + 2, was);
        mem.wr32(dpc + 0x14, o1);
        mem.wr32(dpc + 0x18, o2);
        return 0;
    }
    return 1;
}

uint32_t Kernel::KeRemoveQueueDpc(uint32_t dpc) {
    if (!sched.remove_dpc(dpc)) return 0;
    mem.wr8(dpc + 2, 0);
    return 1;
}

// ---- threads (forwarded) ----

uint32_t Kernel::thread_tid(uint32_t thread_va, const char* who) {
    if (Object* o = ob.get(thread_va); o && o->type == ObType::Thread) return o->thread_id;
    if (thread_va && thread_va == sched.current_thread_object()) return sched.current_thread();
    diag.error(std::string(who) + ": " + hex32(thread_va) + " is not a thread object");
    return 0;
}

NTSTATUS Kernel::PsCreateSystemThreadEx(uint32_t handle_va, uint32_t, uint32_t kstack, uint32_t tls, uint32_t tid_va,
                                        uint32_t ctx1, uint32_t ctx2, uint32_t suspended, uint32_t, uint32_t start) {
    if (!mem.valid(handle_va, 4)) return st::ACCESS_VIOLATION;
    uint32_t body = 0;
    NTSTATUS s = ob.create(ObType::Thread, "", body);
    if (!nt_success(s)) return s;
    init_header(mem, body, dobj::Thread, static_cast<uint8_t>(body_size(ObType::Thread) / 4), 0);
    ThreadStart ts;
    ts.start_routine = start;
    ts.context1 = ctx1;
    ts.context2 = ctx2;
    ts.stack_size = kstack;
    ts.tls_size = tls;
    ts.thread_object = body;
    // Created suspended so the thread cannot run before its handle and id exist (it may outrank the creator); then
    // resumed unless the caller asked for CreateSuspended.
    const bool want_suspended = (suspended & 0xFF) != 0;
    ts.suspended = true;
    uint32_t tid = 0;
    s = sched.create_thread(ts, tid);
    if (!nt_success(s)) {
        ob.dereference(body);
        return s;
    }
    ob.get(body)->thread_id = tid;
    s = finish_create(ob, mem, body, handle_va);
    if (!nt_success(s)) {
        // No handle exists: the thread must never start. finish_create already dropped the creator's reference.
        sched.abandon_thread(tid);
        return s;
    }
    if (tid_va) mem.wr32(tid_va, tid);
    if (!want_suspended) {
        uint32_t prev = 0;
        sched.resume_thread(tid, prev);
    }
    return s;
}

NTSTATUS Kernel::PsCreateSystemThread(uint32_t handle_va, uint32_t tid_va, uint32_t start, uint32_t ctx, uint32_t debug) {
    // StartRoutine(StartContext) with no system routine: ThreadStart start_routine 0, context1/2 = routine/context.
    return PsCreateSystemThreadEx(handle_va, 0, 0x3000, 0, tid_va, start, ctx, 0, debug, 0);
}

void Kernel::PsTerminateSystemThread(NTSTATUS status) {
    // NT (KeRundownThread): mutants the thread still owns are abandoned (released, marked Abandoned) so their waiters
    // run (with STATUS_ABANDONED_WAIT_0) instead of waiting forever on a thread that is gone.
    const uint32_t tid = sched.current_thread();
    std::vector<uint32_t> owned;
    for (const auto& [m, owner] : mutant_owner_)
        if (owner == tid) owned.push_back(m);
    for (uint32_t m : owned) KeReleaseMutant(m, 0, 1, 0);
    const uint32_t self = sched.current_thread_object();
    if (Object* o = ob.get(self); o && o->type == ObType::Thread) {
        mem.wr32(self + 4, 1);  // the thread object becomes signalled: waiters on its handle wake
        signal(self);
    }
    sched.exit_thread(status);
}

uint32_t Kernel::KeGetCurrentThread() { return sched.current_thread_object(); }

int32_t Kernel::KeSetBasePriorityThread(uint32_t thread, int32_t priority) {
    const uint32_t tid = thread_tid(thread, "KeSetBasePriorityThread");
    return tid ? sched.set_base_priority(tid, priority) : 0;
}

int32_t Kernel::KeQueryBasePriorityThread(uint32_t thread) {
    const uint32_t tid = thread_tid(thread, "KeQueryBasePriorityThread");
    return tid ? sched.base_priority(tid) : 0;
}

int32_t Kernel::KeSetPriorityThread(uint32_t thread, int32_t priority) {
    const uint32_t tid = thread_tid(thread, "KeSetPriorityThread");
    return tid ? sched.set_priority(tid, priority) : 0;
}

uint32_t Kernel::KeSetDisableBoostThread(uint32_t, uint32_t) { return 0; }  // no priority boosts are modelled

NTSTATUS Kernel::NtSuspendThread(uint32_t h, uint32_t prev_va) {
    Object* o = ob.from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    if (o->type != ObType::Thread) return st::OBJECT_TYPE_MISMATCH;
    uint32_t prev = 0;
    const NTSTATUS s = sched.suspend_thread(o->thread_id, prev);
    if (nt_success(s) && prev_va) mem.wr32(prev_va, prev);
    return s;
}

NTSTATUS Kernel::NtResumeThread(uint32_t h, uint32_t prev_va) {
    Object* o = ob.from_handle(h);
    if (!o) return st::INVALID_HANDLE;
    if (o->type != ObType::Thread) return st::OBJECT_TYPE_MISMATCH;
    uint32_t prev = 0;
    const NTSTATUS s = sched.resume_thread(o->thread_id, prev);
    if (nt_success(s) && prev_va) mem.wr32(prev_va, prev);
    return s;
}

NTSTATUS Kernel::PsQueryStatistics(uint32_t va) {
    if (mem.rd32(va) != 12) return st::INVALID_PARAMETER;
    mem.wr32(va + 4, static_cast<uint32_t>(ob.count(ObType::Thread)));  // thread objects still referenced
    mem.wr32(va + 8, static_cast<uint32_t>(ob.handle_count()));
    return st::SUCCESS;
}

// ---- time ----

int64_t Kernel::to_interrupt_time(int64_t t) const {
    if (t <= 0) return t;  // relative (or zero): unchanged
    // Absolute NT system time (100 ns since 1601) -> absolute interrupt time; a time already past becomes 0 (now).
    const uint64_t bias = cfg.boot_time + time_offset_;
    const uint64_t u = static_cast<uint64_t>(t);
    return u > bias ? static_cast<int64_t>(u - bias) : 0;
}

// KeQuerySystemTime / KeQueryInterruptTime read the same tick-aligned value as the KeSystemTime / KeInterruptTime
// data exports (on the console both read the KSYSTEM_TIME the clock interrupt updates), so a function read followed
// by a data read never goes backwards (KINT-4). KeQueryPerformanceCounter stays high-resolution.
void Kernel::KeQuerySystemTime(uint32_t time_va) { mem.wr64(time_va, cfg.boot_time + tick_time() + time_offset_); }

uint64_t Kernel::KeQueryInterruptTime() { return tick_time(); }

uint64_t Kernel::KeQueryPerformanceCounter() {
    const uint64_t t = sched.interrupt_time(), f = cfg.perf_frequency;
    return (t / 10000000ull) * f + (t % 10000000ull) * f / 10000000ull;
}

uint64_t Kernel::KeQueryPerformanceFrequency() { return cfg.perf_frequency; }

NTSTATUS Kernel::NtSetSystemTime(uint32_t new_va, uint32_t prev_va) {
    const uint64_t now = cfg.boot_time + sched.interrupt_time() + time_offset_;
    if (prev_va) mem.wr64(prev_va, now);
    if (new_va) {
        const uint64_t want = mem.rd64(new_va);
        time_offset_ = want - (cfg.boot_time + sched.interrupt_time());  // wraps correctly modulo 2^64
        last_tick_ = ~0ull;  // KeSystemTime moved within the same tick: rewrite the exports now
        tick();
    }
    return st::SUCCESS;
}

// ---- IRQL and bug checks ----

// The IRQL lives on the scheduler side (ISched::irql, KINT-3): raising it masks interrupts at or below it and, from
// DISPATCH_LEVEL, DPCs and thread switches; lowering it delivers what was held back, inside this call.
uint8_t Kernel::KfRaiseIrql(uint8_t irql) {
    const uint8_t old = sched.irql();
    if (irql < old) diag.error("KfRaiseIrql: new IRQL " + std::to_string(irql) + " is below current " + std::to_string(old));
    sched.set_irql(irql);
    return old;
}

void Kernel::KfLowerIrql(uint8_t irql) {
    const uint8_t cur = sched.irql();
    if (irql > cur) diag.error("KfLowerIrql: new IRQL " + std::to_string(irql) + " is above current " + std::to_string(cur));
    sched.set_irql(irql);
}

void Kernel::KeBugCheck(uint32_t code) { KeBugCheckEx(code, 0, 0, 0, 0); }

void Kernel::KeBugCheckEx(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t p4) {
    const uint32_t d = data_address(162);  // KiBugCheckData
    const uint32_t v[5] = {code, p1, p2, p3, p4};
    for (int i = 0; i < 5; ++i) mem.wr32(d + 4 * i, v[i]);
    diag.fatal("KeBugCheckEx: guest bug check " + hex32(code) + " (" + hex32(p1) + ", " + hex32(p2) + ", " + hex32(p3) +
               ", " + hex32(p4) + ")");
}

}  // namespace ngb::kshim
