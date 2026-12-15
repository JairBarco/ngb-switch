// SPDX-License-Identifier: GPL-3.0-or-later
// Time services tied to the simulated clock, dispatcher objects, waits/threads/timers forwarded through
// sched_iface.h (exercised with SchedStub), critical sections, IRQL and bug checks.
#include "kshim_test.hpp"

using namespace kt;

TEST(time_services_follow_the_simulated_clock) {
    Env e;
    Kernel& k = e.k;
    const uint32_t t = e.buf(8);
    k.KeQuerySystemTime(t);
    const uint64_t boot = k.mem.rd64(t);
    CHECK(boot == 127490112000000000ull);  // 2005-01-01 00:00 UTC default
    e.sched.now = 12345678;               // 1.2345678 s
    k.KeQuerySystemTime(t);
    CHECK(k.mem.rd64(t) == boot + 12340000);         // tick-aligned (1 ms), as the data exports (KINT-4)
    CHECK(k.KeQueryInterruptTime() == 12340000);
    CHECK(k.KeQueryPerformanceFrequency() == 3375000);
    CHECK(k.KeQueryPerformanceCounter() == 12345678ull * 3375000 / 10000000);
    e.sched.now = 36000000000ull * 24;  // a day: no overflow in the counter maths
    CHECK(k.KeQueryPerformanceCounter() == 86400ull * 3375000);
}

TEST(KeTickCount_and_KSYSTEM_TIME_data_exports) {
    Env e;
    Kernel& k = e.k;
    const uint32_t tick = k.data_address(156), itime = k.data_address(120), stime = k.data_address(154);
    CHECK(k.mem.rd32(k.data_address(157)) == 10000);  // KeTimeIncrement: 1 ms
    e.sched.now = 0x1234567890ull;
    k.tick();
    // The data exports show the tick-aligned time, as NT's clock interrupt writes them (ADR 0021 F2).
    const uint64_t aligned = 0x1234567890ull / 10000 * 10000;
    CHECK(k.mem.rd32(tick) == static_cast<uint32_t>(0x1234567890ull / 10000));
    CHECK(k.mem.rd32(itime) == static_cast<uint32_t>(aligned));
    CHECK(k.mem.rd32(itime + 4) == uint32_t(aligned >> 32) && k.mem.rd32(itime + 8) == uint32_t(aligned >> 32));
    const uint64_t sys = uint64_t(k.mem.rd32(stime)) | (uint64_t(k.mem.rd32(stime + 4)) << 32);
    CHECK(sys == 127490112000000000ull + aligned);
    // The query function returns the same tick-aligned value as the data export.
    CHECK(k.KeQueryInterruptTime() == aligned);
    // Within the same 1 ms tick nothing is rewritten: a guest scribble survives a kernel call.
    k.mem.wr32(itime, 0xDEADBEEF);
    e.sched.now = aligned + 9999;
    CpuRegs r = e.stack({});
    k.call(238, r);  // NtYieldExecution
    CHECK(k.mem.rd32(itime) == 0xDEADBEEF);
    // Every dispatched call refreshes the data exports once the tick changed.
    e.sched.now = 0x1234567890ull + 50000;
    r = e.stack({});
    k.call(238, r);
    CHECK(k.mem.rd32(tick) == static_cast<uint32_t>(0x1234567890ull / 10000) + 5);
    CHECK(k.mem.rd32(itime) == static_cast<uint32_t>(aligned + 50000));
    // Deterministic: the same clock gives the same exports, however many calls happened in between.
    for (int i = 0; i < 7; ++i) { e.sched.now += 1234; r = e.stack({}); k.call(238, r); }
    const uint64_t at = e.sched.now;
    Env e2;
    e2.sched.now = at;
    e2.k.tick();
    CHECK(e2.k.mem.rd32(e2.k.data_address(120)) == k.mem.rd32(itime));
    CHECK(e2.k.mem.rd32(e2.k.data_address(156)) == k.mem.rd32(tick));
}

TEST(NtSetSystemTime_moves_wall_clock_only) {
    Env e;
    Kernel& k = e.k;
    const uint32_t nt = e.buf(8), prev = e.buf(8), now = e.buf(8);
    k.mem.wr64(nt, 132000000000000000ull);
    CHECK(k.NtSetSystemTime(nt, prev) == st::SUCCESS);
    CHECK(k.mem.rd64(prev) == 127490112000000000ull);
    k.KeQuerySystemTime(now);
    CHECK(k.mem.rd64(now) == 132000000000000000ull);
    e.sched.now += 10010;
    k.KeQuerySystemTime(now);
    CHECK(k.mem.rd64(now) == 132000000000010000ull);  // tick-aligned
    CHECK(k.KeQueryInterruptTime() == 10000);  // interrupt time unaffected by the wall clock
}

TEST(KeInitializeEvent_KeSetEvent_KeResetEvent_KePulseEvent) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ev = e.buf(16);
    k.KeInitializeEvent(ev, 0, 0);
    CHECK(k.mem.rd8(ev) == dobj::EventNotification && k.mem.rd8(ev + 2) == 4);
    CHECK(k.mem.rd32(ev + 8) == ev + 8);  // empty wait list
    CHECK(k.KeSetEvent(ev, 0, 0) == 0);
    CHECK(k.mem.rd32(ev + 4) == 1);
    CHECK(e.sched.signalled_keys.back() == ev);
    CHECK(k.KeResetEvent(ev) == 1);
    CHECK(k.KePulseEvent(ev, 0, 0) == 0);
    CHECK(k.mem.rd32(ev + 4) == 0);
    CHECK(e.sched.signalled_keys.size() == 2);
    // Notification events stay set for every waiter; synchronization events release one.
    k.KeSetEvent(ev, 0, 0);
    CHECK(k.KeWaitForSingleObject(ev, 0, 0, 0, 0) == st::WAIT_0);
    CHECK(k.KeWaitForSingleObject(ev, 0, 0, 0, 0) == st::WAIT_0);
    k.KeInitializeEvent(ev, 1, 1);
    CHECK(k.mem.rd8(ev) == dobj::EventSynchronization);
    CHECK(k.KeWaitForSingleObject(ev, 0, 0, 0, 0) == st::WAIT_0);
    const uint32_t zero = e.buf(8);
    CHECK(k.KeWaitForSingleObject(ev, 0, 0, 0, zero) == st::TIMEOUT);  // auto-reset consumed it
}

TEST(KeInitializeSemaphore_KeReleaseSemaphore) {
    Env e;
    Kernel& k = e.k;
    const uint32_t s = e.buf(20), zero = e.buf(8);
    k.KeInitializeSemaphore(s, 1, 2);
    CHECK(k.mem.rd8(s) == dobj::Semaphore && k.mem.rd32(s + 0x10) == 2);
    CHECK(k.KeWaitForSingleObject(s, 0, 0, 0, zero) == st::WAIT_0);
    CHECK(k.KeWaitForSingleObject(s, 0, 0, 0, zero) == st::TIMEOUT);
    CHECK(k.KeReleaseSemaphore(s, 0, 2, 0) == 0);
    CHECK(k.mem.rd32(s + 4) == 2);
    CHECK(k.KeReleaseSemaphore(s, 0, 1, 0) == 2);  // over the limit: refused loudly
    CHECK(k.mem.rd32(s + 4) == 2);
    CHECK(e.saw("STATUS_SEMAPHORE_LIMIT_EXCEEDED"));
}

TEST(KeInitializeMutant_KeReleaseMutant_recursion) {
    Env e;
    Kernel& k = e.k;
    const uint32_t m = e.buf(32), zero = e.buf(8);
    k.KeInitializeMutant(m, 0);
    CHECK(k.mem.rd32(m + 4) == 1);  // free
    CHECK(k.KeWaitForSingleObject(m, 0, 0, 0, zero) == st::WAIT_0);
    CHECK(k.KeWaitForSingleObject(m, 0, 0, 0, zero) == st::WAIT_0);  // owner may re-acquire
    CHECK(static_cast<int32_t>(k.mem.rd32(m + 4)) == -1);
    e.sched.tid = 2;
    CHECK(k.KeWaitForSingleObject(m, 0, 0, 0, zero) == st::TIMEOUT);  // other thread blocks
    CHECK(k.KeReleaseMutant(m, 0, 0, 0) == -1);                       // not the owner
    CHECK(e.saw("STATUS_MUTANT_NOT_OWNED"));
    e.sched.tid = 1;
    CHECK(k.KeReleaseMutant(m, 0, 0, 0) == -1);
    CHECK(k.KeReleaseMutant(m, 0, 0, 0) == 0);
    CHECK(k.mem.rd32(m + 4) == 1);
    e.sched.tid = 2;
    CHECK(k.KeWaitForSingleObject(m, 0, 0, 0, zero) == st::WAIT_0);
    k.KeInitializeMutant(m, 1);  // initially owned by the caller
    CHECK(k.mem.rd32(m + 4) == 0);
}

TEST(Nt_events_semaphores_mutants_through_handles) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), prev = e.buf(4), info = e.buf(8);
    CHECK(k.NtCreateEvent(ph, 0, 1, 1) == st::SUCCESS);
    const uint32_t ev = k.mem.rd32(ph);
    CHECK(k.NtQueryEvent(ev, info) == st::SUCCESS);
    CHECK(k.mem.rd32(info) == 1 && k.mem.rd32(info + 4) == 1);
    CHECK(k.NtClearEvent(ev) == st::SUCCESS);
    CHECK(k.NtSetEvent(ev, prev) == st::SUCCESS && k.mem.rd32(prev) == 0);
    CHECK(k.NtPulseEvent(ev, prev) == st::SUCCESS && k.mem.rd32(prev) == 1);
    CHECK(k.NtCreateEvent(ph, 0, 7, 0) == st::INVALID_PARAMETER);

    CHECK(k.NtCreateSemaphore(ph, 0, 0, 3) == st::SUCCESS);
    const uint32_t sem = k.mem.rd32(ph);
    CHECK(k.NtReleaseSemaphore(sem, 2, prev) == st::SUCCESS && k.mem.rd32(prev) == 0);
    CHECK(k.NtReleaseSemaphore(sem, 2, prev) == st::SEMAPHORE_LIMIT_EXCEEDED);
    CHECK(k.NtReleaseSemaphore(sem, 0, prev) == st::INVALID_PARAMETER);
    CHECK(k.NtQuerySemaphore(sem, info) == st::SUCCESS);
    CHECK(k.mem.rd32(info) == 2 && k.mem.rd32(info + 4) == 3);
    CHECK(k.NtCreateSemaphore(ph, 0, 4, 3) == st::INVALID_PARAMETER);
    CHECK(k.NtSetEvent(sem, prev) == st::OBJECT_TYPE_MISMATCH);

    CHECK(k.NtCreateMutant(ph, 0, 1) == st::SUCCESS);
    const uint32_t mu = k.mem.rd32(ph);
    CHECK(k.NtQueryMutant(mu, info) == st::SUCCESS);
    CHECK(k.mem.rd32(info) == 0 && k.mem.rd8(info + 4) == 1 && k.mem.rd8(info + 5) == 0);
    e.sched.tid = 9;
    CHECK(k.NtReleaseMutant(mu, prev) == st::MUTANT_NOT_OWNED);
    e.sched.tid = 1;
    CHECK(k.NtReleaseMutant(mu, prev) == st::SUCCESS);
    CHECK(k.NtQuerySemaphore(mu, info) == st::OBJECT_TYPE_MISMATCH);
    k.NtClose(ev);
    k.NtClose(sem);
    k.NtClose(mu);
    CHECK(k.ob.handle_count() == 0);
}

TEST(NtWaitForSingleObject_and_Ex_timeouts) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), to = e.buf(8);
    k.NtCreateEvent(ph, 0, 1, 0);
    const uint32_t ev = k.mem.rd32(ph);
    k.mem.wr64(to, static_cast<uint64_t>(-500000));  // 50 ms relative
    CHECK(k.NtWaitForSingleObject(ev, 0, to) == st::TIMEOUT);
    CHECK(e.sched.now == 500000);
    k.NtSetEvent(ev, 0);
    CHECK(k.NtWaitForSingleObjectEx(ev, 1, 0, to) == st::WAIT_0);
    CHECK(k.NtWaitForSingleObject(0x7000, 0, to) == st::INVALID_HANDLE);
    CHECK(k.NtWaitForSingleObject(0xFFFFFFFE, 0, to) == st::INVALID_HANDLE);
    // Infinite wait nobody can satisfy: the stub reports the deadlock and the shim says so loudly.
    CHECK(k.NtWaitForSingleObject(ev, 0, 0) == st::INTERNAL_ERROR);
    CHECK(e.saw("can never be satisfied"));
}

TEST(NtWaitForMultipleObjectsEx_any_and_all) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), hs = e.buf(8), zero = e.buf(8);
    k.NtCreateEvent(ph, 0, 1, 0);
    const uint32_t a = k.mem.rd32(ph);
    k.NtCreateSemaphore(ph, 0, 1, 1);
    const uint32_t b = k.mem.rd32(ph);
    k.mem.wr32(hs, a);
    k.mem.wr32(hs + 4, b);
    CHECK(k.NtWaitForMultipleObjectsEx(2, hs, 1, 0, 0, zero) == st::WAIT_0 + 1);  // WaitAny: the semaphore
    CHECK(k.NtWaitForMultipleObjectsEx(2, hs, 0, 0, 0, zero) == st::TIMEOUT);     // WaitAll: not yet
    k.NtSetEvent(a, 0);
    k.NtReleaseSemaphore(b, 1, 0);
    CHECK(k.NtWaitForMultipleObjectsEx(2, hs, 0, 0, 0, zero) == st::WAIT_0);
    CHECK(k.mem.rd32(k.ob.from_handle(a)->body + 4) == 0);  // both consumed
    CHECK(k.mem.rd32(k.ob.from_handle(b)->body + 4) == 0);
    CHECK(k.NtWaitForMultipleObjectsEx(0, hs, 0, 0, 0, zero) == st::INVALID_PARAMETER);
    CHECK(k.NtWaitForMultipleObjectsEx(65, hs, 0, 0, 0, zero) == st::INVALID_PARAMETER);
    CHECK(k.NtWaitForMultipleObjectsEx(2, hs, 2, 0, 0, zero) == st::INVALID_PARAMETER);
}

TEST(KeWaitForMultipleObjects_and_bad_objects) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = e.buf(16), b = e.buf(16), objs = e.buf(8), zero = e.buf(8);
    k.KeInitializeEvent(a, 0, 0);
    k.KeInitializeEvent(b, 0, 1);
    k.mem.wr32(objs, a);
    k.mem.wr32(objs + 4, b);
    CHECK(k.KeWaitForMultipleObjects(2, objs, 1, 0, 0, 0, zero, 0) == st::WAIT_0 + 1);
    CHECK(k.KeWaitForMultipleObjects(2, objs, 0, 0, 0, 0, zero, 0) == st::TIMEOUT);
    CHECK(k.KeWaitForMultipleObjects(0, objs, 0, 0, 0, 0, zero, 0) == st::INVALID_PARAMETER);
    const uint32_t junk = e.buf(16);
    k.mem.wr8(junk, 0x33);
    CHECK(k.KeWaitForSingleObject(junk, 0, 0, 0, zero) == st::TIMEOUT);
    CHECK(e.saw("not a dispatcher object"));
}

TEST(critical_sections_recursion_and_contention) {
    Env e;
    Kernel& k = e.k;
    const uint32_t cs = e.buf(0x1C);
    k.RtlInitializeCriticalSection(cs);
    CHECK(k.mem.rd32(cs + 0x10) == 0xFFFFFFFFu);
    CHECK(k.mem.rd8(cs) == dobj::EventSynchronization);
    k.RtlEnterCriticalSection(cs);
    CHECK(k.mem.rd32(cs + 0x10) == 0 && k.mem.rd32(cs + 0x14) == 1 && k.mem.rd32(cs + 0x18) == 1);
    k.RtlEnterCriticalSectionAndRegion(cs);  // recursive
    CHECK(k.mem.rd32(cs + 0x14) == 2);
    CHECK(k.RtlTryEnterCriticalSection(cs) == 1);
    CHECK(k.mem.rd32(cs + 0x14) == 3);
    k.RtlLeaveCriticalSection(cs);
    k.RtlLeaveCriticalSectionAndRegion(cs);
    // Thread 2 tries while thread 1 still holds it.
    e.sched.tid = 2;
    CHECK(k.RtlTryEnterCriticalSection(cs) == 0);
    k.RtlLeaveCriticalSection(cs);  // not the owner: loud, no state change
    CHECK(e.saw("is not owned by the current thread"));
    // Contention: thread 2 blocks; the stub's on_block lets thread 1 leave, which hands the section over.
    e.sched.on_block = [&] {
        e.sched.tid = 1;
        k.RtlLeaveCriticalSection(cs);
        e.sched.tid = 2;
    };
    k.RtlEnterCriticalSection(cs);
    CHECK(k.mem.rd32(cs + 0x18) == 2 && k.mem.rd32(cs + 0x14) == 1);
    CHECK(k.mem.rd32(cs + 0x10) == 0);
    k.RtlLeaveCriticalSection(cs);
    CHECK(k.mem.rd32(cs + 0x10) == 0xFFFFFFFFu && k.mem.rd32(cs + 0x18) == 0);
    CHECK(e.sched.deadlocks == 0);
}

TEST(timers_and_dpcs_are_forwarded) {
    Env e;
    Kernel& k = e.k;
    const uint32_t t = e.buf(0x28), dpc = e.buf(0x1C), zero = e.buf(8);
    k.KeInitializeTimerEx(t, 1);
    CHECK(k.mem.rd8(t) == dobj::TimerSynchronization && k.mem.rd8(t + 2) == 10);
    k.KeInitializeDpc(dpc, 0x00011234, 0x55);
    CHECK(k.mem.rd16(dpc) == 19 && k.mem.rd32(dpc + 0xC) == 0x00011234 && k.mem.rd32(dpc + 0x10) == 0x55);
    CHECK(k.KeSetTimer(t, -10000, dpc) == 0);
    CHECK(e.sched.timers.at(t) == 10000);
    CHECK(k.mem.rd32(t + 0x20) == dpc);
    CHECK(k.KeSetTimerEx(t, -20000, 16, 0) == 1);  // was already set
    CHECK(k.mem.rd32(t + 0x24) == 16);
    CHECK(k.KeWaitForSingleObject(t, 0, 0, 0, zero) == st::TIMEOUT);
    k.mem.wr32(t + 4, 1);  // the scheduler fires it
    CHECK(k.KeWaitForSingleObject(t, 0, 0, 0, zero) == st::WAIT_0);
    CHECK(k.mem.rd32(t + 4) == 0);  // synchronization timer resets
    CHECK(k.KeCancelTimer(t) == 1);
    CHECK(k.KeCancelTimer(t) == 0);
    CHECK(k.KeInsertQueueDpc(dpc, 1, 2) == 1);
    CHECK(k.mem.rd8(dpc + 2) == 1 && k.mem.rd32(dpc + 0x14) == 1 && k.mem.rd32(dpc + 0x18) == 2);
    CHECK(k.KeInsertQueueDpc(dpc, 1, 2) == 0);
    CHECK(k.KeRemoveQueueDpc(dpc) == 1);
    CHECK(k.KeRemoveQueueDpc(dpc) == 0);
}

TEST(threads_are_forwarded) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), ptid = e.buf(4), prev = e.buf(4), zero = e.buf(8);
    CHECK(k.PsCreateSystemThreadEx(ph, 0, 0x10000, 0x20, ptid, 0xAA, 0xBB, 1, 0, 0x00012000) == st::SUCCESS);
    const uint32_t h = k.mem.rd32(ph), tid = k.mem.rd32(ptid);
    CHECK(tid != 0);
    const ThreadStart& s = e.sched.created.back();
    CHECK(s.start_routine == 0x00012000 && s.context1 == 0xAA && s.context2 == 0xBB && s.suspended);
    CHECK(s.stack_size == 0x10000 && s.tls_size == 0x20);
    CHECK(s.thread_object == k.ob.from_handle(h)->body);
    CHECK(k.NtResumeThread(h, prev) == st::SUCCESS && k.mem.rd32(prev) == 1);
    CHECK(k.NtSuspendThread(h, prev) == st::SUCCESS && k.mem.rd32(prev) == 0);
    CHECK(k.NtSuspendThread(0x4440, prev) == st::INVALID_HANDLE);
    const uint32_t body = s.thread_object;
    CHECK(k.KeSetBasePriorityThread(body, 5) == 0);
    CHECK(k.KeQueryBasePriorityThread(body) == 5);
    CHECK(k.KeSetPriorityThread(body, 7) == 5);
    CHECK(k.KeSetDisableBoostThread(body, 1) == 0);
    CHECK(k.KeQueryBasePriorityThread(e.buf(4)) == 0);
    CHECK(e.saw("is not a thread object"));
    // The thread object is signalled when the thread terminates.
    CHECK(k.NtWaitForSingleObject(h, 0, zero) == st::TIMEOUT);
    e.sched.thread_object = body;
    CHECK(k.KeGetCurrentThread() == body);
    k.PsTerminateSystemThread(0x1234);
    CHECK(e.sched.exits.back() == 0x1234);
    CHECK(k.NtWaitForSingleObject(h, 0, zero) == st::WAIT_0);
    CHECK(k.PsCreateSystemThread(ph, 0, 0x00013000, 0x77, 0) == st::SUCCESS);
    CHECK(e.sched.created.back().start_routine == 0 && e.sched.created.back().context1 == 0x00013000 &&
          e.sched.created.back().context2 == 0x77);
    const uint32_t ps = e.buf(12);
    k.mem.wr32(ps, 12);
    CHECK(k.PsQueryStatistics(ps) == st::SUCCESS);
    CHECK(k.mem.rd32(ps + 4) == 2 && k.mem.rd32(ps + 8) == k.ob.handle_count());
    k.mem.wr32(ps, 4);
    CHECK(k.PsQueryStatistics(ps) == st::INVALID_PARAMETER);
}

TEST(thread_create_failure_never_starts_the_thread) {
    KernelConfig c = small_config();
    c.max_handles = 1;
    Env e(c);
    Kernel& k = e.k;
    const uint32_t ph = e.buf(4), ptid = e.buf(4);
    CHECK(k.NtCreateEvent(ph, 0, 0, 0) == st::SUCCESS);  // fills the handle table: the thread cannot get a handle
    const size_t before = k.ob.handle_count();
    CHECK(k.PsCreateSystemThreadEx(ph, 0, 0x4000, 0, ptid, 0xAA, 0xBB, 0, 0, 0x00012000) == st::INSUFFICIENT_RESOURCES);
    CHECK(e.sched.created.size() == 1);
    CHECK(e.sched.abandoned.size() == 1);  // torn down, never resumed
    CHECK(e.sched.suspend_counts.count(e.sched.abandoned[0]) == 0);
    CHECK(k.mem.rd32(ptid) == 0);
    CHECK(k.ob.handle_count() == before);
}

TEST(delay_stall_yield_are_forwarded) {
    Env e;
    Kernel& k = e.k;
    const uint32_t iv = e.buf(8);
    k.mem.wr64(iv, static_cast<uint64_t>(-10000 * 16));  // 16 ms
    CHECK(k.KeDelayExecutionThread(0, 0, iv) == st::SUCCESS);
    CHECK(e.sched.now == 160000);
    CHECK(k.mem.rd32(k.data_address(156)) == 16);  // KeTickCount followed
    k.KeStallExecutionProcessor(50);
    CHECK(e.sched.now == 160500);
    CHECK(k.NtYieldExecution() == st::SUCCESS);
    CHECK(e.sched.yields == 1);
}

TEST(irql_tracking) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.KeGetCurrentIrql() == 0);
    CHECK(k.KeRaiseIrqlToDpcLevel() == 0);
    CHECK(k.KeGetCurrentIrql() == 2);
    CHECK(k.KfRaiseIrql(28) == 2);
    k.KfLowerIrql(2);
    k.KfLowerIrql(0);
    CHECK(k.KeRaiseIrqlToSynchLevel() == 0);
    CHECK(k.KeGetCurrentIrql() == 28);
    k.KfRaiseIrql(1);  // lowering through raise is a bug
    CHECK(e.saw("KfRaiseIrql: new IRQL 1 is below"));
    k.KfLowerIrql(5);
    CHECK(e.saw("KfLowerIrql: new IRQL 5 is above"));
}

TEST(KeBugCheck_and_KeBugCheckEx_are_fatal) {
    Env e;
    Kernel& k = e.k;
    k.KeBugCheckEx(0xDEAD, 1, 2, 3, 4);
    CHECK(e.fatals.size() == 1);
    CHECK(e.fatals[0].find("0x0000DEAD") != std::string::npos);
    CHECK(k.mem.rd32(k.data_address(162)) == 0xDEAD);       // KiBugCheckData
    CHECK(k.mem.rd32(k.data_address(162) + 16) == 4);
    k.KeBugCheck(0x77);
    CHECK(e.fatals.size() == 2);
}

// KINT-4: a query-function read followed by a data-export read never sees time go backwards (both read the same
// tick-aligned clock, as on the console); the performance counter stays high-resolution.
TEST(query_functions_and_data_exports_never_go_backwards) {
    Env e;
    Kernel& k = e.k;
    const uint32_t itime = k.data_address(120), stime = k.data_address(154), out = e.buf(8);
    auto ksys = [&](uint32_t va) { return uint64_t(k.mem.rd32(va)) | (uint64_t(k.mem.rd32(va + 4)) << 32); };
    uint64_t last_i = 0, last_s = 0, steps = 0, bad = 0;
    for (uint64_t now = 0; now < 50000; now += 1237) {  // crosses tick boundaries at odd phases
        e.sched.now = now;
        CpuRegs r = e.stack({});
        k.call(238, r);  // any kernel call refreshes the data exports
        const uint64_t fi = k.KeQueryInterruptTime();
        k.KeQuerySystemTime(out);
        const uint64_t fs = k.mem.rd64(out);
        const uint64_t di = ksys(itime), ds = ksys(stime);
        bad += di < fi || ds < fs || fi < last_i || fs < last_s;
        bad += fi != di || fs != ds;  // same value, not just ordered
        last_i = di;
        last_s = ds;
        ++steps;
        e.used = 0;  // reuse the scratch frame
    }
    CHECK(steps > 30 && bad == 0);
    e.sched.now = 12345678;
    CHECK(k.KeQueryPerformanceCounter() == 12345678ull * 3375000 / 10000000);  // not tick-aligned
}
