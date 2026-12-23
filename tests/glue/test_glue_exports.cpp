// SPDX-License-Identifier: GPL-3.0-or-later
// The 22 forwarded kernel exports (KERNEL_SHIM.md section 2, status FWD) on the REAL scheduler through the glue
// adapter: thread creation/exit/join, waits with NT semantics and exact timeouts, timers, DPCs, priorities,
// suspend/resume, delay/stall/yield, the thunk ABI path, the guest-context switch hook (ADR 0017 S1) and the SEH
// interface stub. Every test runs on each fiber backend and ends with a leak check of every table.
#include <set>

#include "glue_test.hpp"

using namespace gt;

namespace {

std::set<std::string>& covered() {
    static std::set<std::string> s;
    return s;
}
void cover(std::initializer_list<const char*> names) {
    for (const char* n : names) covered().insert(n);
}

constexpr NTSTATUS kNoYield = 0x40000024, kThreadIsTerminating = 0xC000004B, kInvalidDeviceState = 0xC0000184;

// Leak check shared by every test: same tables as right after attach.
struct LeakGuard {
    Env& e;
    Env::Tables before;
    explicit LeakGuard(Env& env) : e(env), before(env.tables()) {}
    void check() {
        const Env::Tables after = e.tables();
        if (!same_tables(before, after)) { print_tables("before", before); print_tables("after", after); }
        CHECK(same_tables(before, after));
        CHECK(e.g.bad_calls == 0);
        CHECK(e.g.ctx_mismatch == 0);
        CHECK(e.fatals.empty());
    }
};

}  // namespace

TEST(threads_start_conventions_exit_and_join) {
    cover({"PsCreateSystemThreadEx", "PsCreateSystemThread", "PsTerminateSystemThread", "KeGetCurrentThread",
           "NtWaitForMultipleObjectsEx"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        std::vector<uint32_t> sys_args, start_args, ps_args;
        uint32_t self_obj[3] = {}, ctx_obj[3] = {};
        bool after_terminate = false;
        const uint32_t sysr = e.g.add([&](ngb_guest_ctx& c, const uint32_t* a, uint32_t n) {
            sys_args.assign(a, a + n);
            self_obj[0] = e.k.KeGetCurrentThread();
            ctx_obj[0] = c.thread_object;
            return 0u;
        });
        const uint32_t start = e.g.add([&](ngb_guest_ctx& c, const uint32_t* a, uint32_t n) {
            start_args.assign(a, a + n);
            self_obj[1] = e.k.KeGetCurrentThread();
            ctx_obj[1] = c.thread_object;
            return 0u;
        });
        const uint32_t killer = e.g.add([&](ngb_guest_ctx& c, const uint32_t* a, uint32_t n) {
            ps_args.assign(a, a + n);
            self_obj[2] = e.k.KeGetCurrentThread();
            ctx_obj[2] = c.thread_object;
            e.k.PsTerminateSystemThread(0x1234);
            after_terminate = true;  // never reached
            return 0u;
        });
        uint32_t objs[3] = {};
        NTSTATUS wait_status = 1;
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            const uint32_t hs = e.buf(12), pt = e.buf(4);
            // SystemRoutine given: SystemRoutine(StartRoutine, StartContext).
            CHECK(e.k.PsCreateSystemThreadEx(hs, 0, 0x4000, 0x40, pt, 0xAAAA0000, 0xBBBB, 0, 0, sysr) == st::SUCCESS);
            CHECK(e.k.mem.rd32(pt) != 0);
            // No SystemRoutine: StartRoutine(StartContext).
            CHECK(e.k.PsCreateSystemThreadEx(hs + 4, 0, 0, 0, 0, start, 0xCCCC, 0, 0, 0) == st::SUCCESS);
            CHECK(e.k.PsCreateSystemThread(hs + 8, 0, killer, 0x77, 0) == st::SUCCESS);
            for (int i = 0; i < 3; ++i) objs[i] = e.body(e.k.mem.rd32(hs + 4 * i));
            wait_status = e.k.NtWaitForMultipleObjectsEx(3, hs, 0 /* WaitAll */, 0, 0, 0);
            for (int i = 0; i < 3; ++i) CHECK(e.k.NtClose(e.k.mem.rd32(hs + 4 * i)) == st::SUCCESS);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(wait_status == st::WAIT_0);
        CHECK(sys_args.size() == 2 && sys_args[0] == 0xAAAA0000 && sys_args[1] == 0xBBBB);
        CHECK(start_args.size() == 1 && start_args[0] == 0xCCCC);
        CHECK(ps_args.size() == 1 && ps_args[0] == 0x77);
        CHECK(!after_terminate);
        for (int i = 0; i < 3; ++i) CHECK(self_obj[i] == objs[i] && ctx_obj[i] == objs[i] && objs[i] != 0);
        CHECK(e.a.stats().threads_created == 4 && e.a.stats().threads_exited == 4);
        lg.check();
    }
}

TEST(guest_context_follows_every_switch_and_has_its_own_stack) {
    // ADR 0017 S1: ngb_guest_cur is swapped by the scheduler's switch hook; each thread always sees its own context,
    // through preemption at checkpoints, quantum ends, blocking waits and wake-ups.
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        int wrong = 0, steps = 0;
        bool layout_ok = true;
        const uint32_t ev = e.buf(16);
        e.k.KeInitializeEvent(ev, 0, 0);
        const uint32_t worker = e.g.add([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            // Stack / TLS / TIB layout (guest_context.h).
            layout_ok &= c.stack_limit < c.esp && c.esp <= c.tls_base && c.tls_base <= c.fs_base &&
                         c.fs_base < c.stack_base && (c.esp & 15) == 0;
            layout_ok &= e.k.mem.rd32(c.fs_base) == 0xFFFFFFFFu && e.k.mem.rd32(c.fs_base + 0x18) == c.fs_base &&
                         e.k.mem.rd32(c.fs_base + 0x28) == c.thread_object;
            // StackBase = end of the TLS data (sizes here are multiples of 16, so the TIB); KTHREAD.TlsData = the
            // TLS block, 0 without TLS (ADR 0023).
            layout_ok &= e.k.mem.rd32(c.fs_base + 4) == c.fs_base &&
                         e.k.mem.rd32(c.thread_object + 0x28) == (c.tls_base != c.fs_base ? c.tls_base : 0u);
            layout_ok &= c.kind == 0 && c.thread_id == e.k.sched.current_thread();
            const uint32_t w = e.k.KeWaitForSingleObject(ev, 0, 0, 0, 0);
            CHECK(w == st::WAIT_0);
            for (int i = 0; i < 200; ++i) {
                for (int j = 0; j < 100; ++j) {
                    ngb_sched_checkpoint();
                    if (ngb_guest_cur != &c) ++wrong;
                }
                e.s.consume(150'000);  // 0.15 ms of work: quantum ends interleave the three workers
                if (ngb_guest_cur != &c) ++wrong;
                ++steps;
            }
            return 0u;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            uint32_t h[3];
            const uint32_t sizes[3] = {0x1000, 0x8000, 0x20000};
            for (int i = 0; i < 3; ++i) {
                const uint32_t ph = e.buf(4);
                CHECK(e.k.PsCreateSystemThreadEx(ph, 0, sizes[i], 0x100 * i, 0, worker, 0, 0, 0, 0) == st::SUCCESS);
                h[i] = e.k.mem.rd32(ph);
            }
            const uint32_t iv = e.i64(-ms100(1));
            e.k.KeDelayExecutionThread(0, 0, iv);  // all three block on the event
            if (ngb_guest_cur != &c) ++wrong;
            e.k.KeSetEvent(ev, 0, 0);  // notification: wakes all three
            for (uint32_t x : h) {
                CHECK(e.k.NtWaitForSingleObject(x, 0, 0) == st::WAIT_0);
                if (ngb_guest_cur != &c) ++wrong;
                e.k.NtClose(x);
            }
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(wrong == 0);
        CHECK(steps == 600);
        CHECK(layout_ok);
        CHECK(e.s.stats().switches > 5);
        CHECK(ngb_guest_cur == nullptr);
        lg.check();
    }
}

TEST(wait_timeouts_are_exact_and_statuses_are_nt) {
    cover({"NtWaitForSingleObject", "NtWaitForSingleObjectEx", "KeWaitForSingleObject"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            const uint32_t ev = e.event(1, 0);
            uint64_t t0 = e.a.interrupt_time();
            CHECK(e.k.NtWaitForSingleObject(ev, 0, e.i64(-ms100(10))) == st::TIMEOUT);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(10)));
            t0 = e.a.interrupt_time();
            CHECK(e.k.NtWaitForSingleObjectEx(ev, 0, 0, e.i64(0)) == st::TIMEOUT);  // poll: no time passes
            CHECK(e.a.interrupt_time() == t0);
            // Absolute timeout in NT system time (100 ns since 1601): now + 5 ms.
            const uint32_t now = e.buf(8);
            e.k.KeQuerySystemTime(now);
            CHECK(e.k.KeWaitForSingleObject(e.body(ev), 0, 0, 0, e.i64(static_cast<int64_t>(e.k.mem.rd64(now)) +
                                                                       ms100(5))) == st::TIMEOUT);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(5)));
            // An absolute time already past is a poll.
            t0 = e.a.interrupt_time();
            CHECK(e.k.KeWaitForSingleObject(e.body(ev), 0, 0, 0, e.i64(1000)) == st::TIMEOUT);
            CHECK(e.a.interrupt_time() == t0);
            // Already signalled: immediate WAIT_0, synchronization event consumed.
            e.k.NtSetEvent(ev, 0);
            CHECK(e.k.NtWaitForSingleObject(ev, 0, 0) == st::WAIT_0);
            CHECK(e.k.NtWaitForSingleObject(ev, 0, e.i64(0)) == st::TIMEOUT);
            CHECK(e.k.NtWaitForSingleObject(0x7777, 0, 0) == st::INVALID_HANDLE);
            CHECK(e.k.NtWaitForSingleObject(0xFFFFFFFE, 0, 0) == st::INVALID_HANDLE);  // own pseudo-handle
            e.k.NtClose(ev);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(e.a.stats().waits_timed_out >= 4);
        e.fatals.clear();
        lg.check();
    }
}

TEST(sync_event_goes_to_the_longest_waiter_and_pulse_releases_all) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t sync = e.buf(16), notif = e.buf(16);
        e.k.KeInitializeEvent(sync, 1, 0);
        e.k.KeInitializeEvent(notif, 0, 0);
        std::vector<std::string> order;
        auto waiter = [&](const char* name) {
            return e.g.add([&, name](ngb_guest_ctx&, const uint32_t*, uint32_t) {
                CHECK(e.k.KeWaitForSingleObject(sync, 0, 0, 0, 0) == st::WAIT_0);
                order.push_back(name);
                CHECK(e.k.KeWaitForSingleObject(notif, 0, 0, 0, 0) == st::WAIT_0);  // released by a pulse
                order.push_back(std::string(name) + "-pulsed");
                return 0u;
            });
        };
        const uint32_t wa = waiter("A"), wb = waiter("B");
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeSetPriorityThread(e.k.KeGetCurrentThread(), 14);  // main above both waiters
            const uint32_t iv = e.i64(-ms100(1));
            const uint32_t ha = e.thread(wa);  // A: priority 8, waits first
            e.k.KeDelayExecutionThread(0, 0, iv);
            const uint32_t hb = e.thread(wb);  // B: priority 12, waits second
            e.k.KeSetBasePriorityThread(e.body(hb), 4);
            e.k.KeDelayExecutionThread(0, 0, iv);
            e.k.KeSetEvent(sync, 0, 0);  // NT: the first waiter in the list gets it, whatever the priorities
            e.k.KeDelayExecutionThread(0, 0, iv);
            CHECK(order.size() == 1 && order[0] == "A");
            e.k.KeSetEvent(sync, 0, 0);
            e.k.KeDelayExecutionThread(0, 0, iv);
            // Both now wait on the notification event; both are below main, so neither runs before the pulse ends.
            CHECK(e.k.KePulseEvent(notif, 0, 0) == 0);
            CHECK(e.k.mem.rd32(notif + 4) == 0);
            CHECK(e.k.NtWaitForSingleObject(ha, 0, 0) == st::WAIT_0);
            CHECK(e.k.NtWaitForSingleObject(hb, 0, 0) == st::WAIT_0);
            e.k.NtClose(ha);
            e.k.NtClose(hb);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(order.size() == 4);
        if (order.size() == 4) {
            CHECK(order[0] == "A" && order[1] == "B");
            CHECK(order[2] == "B-pulsed" && order[3] == "A-pulsed");  // B (12) runs before A (8) after the pulse
        }
        lg.check();
    }
}

TEST(wait_any_lowest_index_and_wait_all_is_atomic) {
    cover({"KeWaitForMultipleObjects", "NtWaitForMultipleObjectsEx"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t sem = e.buf(20), ev = e.buf(16), ev2 = e.buf(16), arr = e.buf(12);
        e.k.KeInitializeSemaphore(sem, 0, 4);
        e.k.KeInitializeEvent(ev, 1, 0);
        e.k.KeInitializeEvent(ev2, 1, 0);
        NTSTATUS all_status = 1;
        uint64_t woke_at = 0;
        const uint32_t waiter = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            const uint32_t objs = e.buf(8);
            e.k.mem.wr32(objs, sem);
            e.k.mem.wr32(objs + 4, ev);
            all_status = e.k.KeWaitForMultipleObjects(2, objs, 0 /* WaitAll */, 0, 0, 0, 0, 0);
            woke_at = e.a.interrupt_time();
            return 0u;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            // Wait-any: lowest signalled index wins.
            e.k.mem.wr32(arr, ev);
            e.k.mem.wr32(arr + 4, sem);
            e.k.mem.wr32(arr + 8, ev2);
            e.k.KeReleaseSemaphore(sem, 0, 1, 0);
            e.k.KeSetEvent(ev2, 0, 0);
            CHECK(e.k.KeWaitForMultipleObjects(3, arr, 1 /* WaitAny */, 0, 0, 0, 0, 0) == st::WAIT_0 + 1);
            CHECK(e.k.mem.rd32(sem + 4) == 0 && e.k.mem.rd32(ev2 + 4) == 1);
            CHECK(e.k.KeWaitForMultipleObjects(3, arr, 1, 0, 0, 0, 0, 0) == st::WAIT_0 + 2);
            // Duplicates in a wait-all.
            e.k.mem.wr32(arr + 4, ev);
            CHECK(e.k.KeWaitForMultipleObjects(2, arr, 0, 0, 0, 0, e.i64(0), 0) == st::INVALID_PARAMETER_MIX);
            // Wait-all on handles with a timeout takes nothing.
            const uint32_t hs = e.semaphore(1, 4), he = e.event(1, 0), hv = e.buf(8);
            e.k.mem.wr32(hv, hs);
            e.k.mem.wr32(hv + 4, he);
            CHECK(e.k.NtWaitForMultipleObjectsEx(2, hv, 0, 0, 0, e.i64(-ms100(2))) == st::TIMEOUT);
            const uint32_t q = e.buf(8);
            CHECK(e.k.NtQuerySemaphore(hs, q) == st::SUCCESS && e.k.mem.rd32(q) == 1);
            CHECK(e.k.NtWaitForMultipleObjectsEx(0, hv, 0, 0, 0, 0) == st::INVALID_PARAMETER);
            // A blocked wait-all is satisfied only when everything is signalled at once, and consumes both.
            const uint32_t ht = e.thread(waiter);
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));
            e.k.KeReleaseSemaphore(sem, 0, 1, 0);
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));
            CHECK(all_status == 1 && e.k.mem.rd32(sem + 4) == 1);  // still waiting, semaphore untouched
            const uint64_t set_at = e.a.interrupt_time();
            e.k.KeSetEvent(ev, 0, 0);
            CHECK(e.k.NtWaitForSingleObject(ht, 0, 0) == st::WAIT_0);
            CHECK(all_status == st::WAIT_0 && woke_at == set_at);
            CHECK(e.k.mem.rd32(sem + 4) == 0 && e.k.mem.rd32(ev + 4) == 0);
            e.k.NtClose(ht);
            e.k.NtClose(hs);
            e.k.NtClose(he);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        lg.check();
    }
}

TEST(semaphores_mutants_and_critical_sections_across_threads) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t cs = e.buf(0x1C), m = e.buf(0x20);
        e.k.RtlInitializeCriticalSection(cs);
        std::vector<std::string> order;
        uint32_t owner_seen = 0, worker_obj = 0;
        const uint32_t worker = e.g.add([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            worker_obj = c.thread_object;
            e.k.RtlEnterCriticalSection(cs);  // blocks: main holds it
            order.push_back("worker-in");
            e.k.RtlLeaveCriticalSection(cs);
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, 0) == st::WAIT_0);  // blocks: main owns the mutant
            owner_seen = e.k.mem.rd32(m + 0x18);
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, 0) == st::WAIT_0);  // recursive
            CHECK(e.k.KeReleaseMutant(m, 0, 0, 0) == -1);
            CHECK(e.k.KeReleaseMutant(m, 0, 0, 0) == 0);
            return 0u;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeInitializeMutant(m, 1);  // owned by main
            e.k.RtlEnterCriticalSection(cs);
            const uint32_t h = e.thread(worker);
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));  // worker blocks on the critical section
            order.push_back("main-leave");
            e.k.RtlLeaveCriticalSection(cs);  // hands over
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));
            CHECK(e.k.mem.rd32(cs + 0x10) == 0xFFFFFFFFu);
            e.k.KeReleaseMutant(m, 0, 0, 0);  // worker takes it: OwnerThread is the worker's object
            CHECK(e.k.NtWaitForSingleObject(h, 0, 0) == st::WAIT_0);
            // Nt status codes on handles.
            const uint32_t hs = e.semaphore(0, 1), hm = e.mutant(false);
            CHECK(e.k.NtReleaseSemaphore(hs, 1, 0) == st::SUCCESS);
            CHECK(e.k.NtReleaseSemaphore(hs, 1, 0) == st::SEMAPHORE_LIMIT_EXCEEDED);
            CHECK(e.k.NtReleaseMutant(hm, 0) == st::MUTANT_NOT_OWNED);
            CHECK(e.k.NtWaitForSingleObject(hm, 0, 0) == st::WAIT_0);
            CHECK(e.k.NtReleaseMutant(hm, 0) == st::SUCCESS);
            e.k.NtClose(hs);
            e.k.NtClose(hm);
            e.k.NtClose(h);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(order.size() == 2 && order[0] == "main-leave" && order[1] == "worker-in");
        CHECK(owner_seen == worker_obj && worker_obj != 0);
        CHECK(e.a.stats().waits_satisfied_by_signal >= 2);
        lg.check();
    }
}

TEST(a_thread_that_exits_holding_a_mutant_abandons_it) {
    // RC12 3.2 (wait status, lost wakes): NT abandons the mutants of an exiting thread. Before, the owner record
    // stayed and a waiter (here main, blocked before the exit) waited forever on a thread that was gone.
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t m = e.buf(0x20);
        const uint32_t worker = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, 0) == st::WAIT_0);
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, 0) == st::WAIT_0);  // recursive: depth 2
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(2)));             // main blocks on it meanwhile
            return 0u;                                                       // exits still owning it
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeInitializeMutant(m, 0);
            const uint32_t h = e.thread(worker);
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, e.i64(-ms100(50))) == st::ABANDONED_WAIT_0);
            CHECK(e.k.mem.rd32(m + 0x18) == e.k.KeGetCurrentThread());  // main owns it now
            CHECK(e.k.KeReleaseMutant(m, 0, 0, 0) == 0);
            // Abandoned is reported once: the next acquisition is a plain WAIT_0.
            CHECK(e.k.KeWaitForSingleObject(m, 0, 0, 0, e.i64(0)) == st::WAIT_0);
            CHECK(e.k.KeReleaseMutant(m, 0, 0, 0) == 0);
            CHECK(e.k.NtWaitForSingleObject(h, 0, 0) == st::WAIT_0);
            e.k.NtClose(h);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        lg.check();
    }
}

TEST(delay_stall_and_yield) {
    cover({"KeDelayExecutionThread", "KeStallExecutionProcessor", "NtYieldExecution"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        int other_ran = 0;
        const uint32_t other = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            ++other_ran;
            return 0u;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            uint64_t t0 = e.a.interrupt_time();
            CHECK(e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(16))) == st::SUCCESS);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(16)));
            CHECK(e.k.mem.rd32(e.k.data_address(156)) == 16);  // KeTickCount follows the clock
            const uint32_t now = e.buf(8);
            e.k.KeQuerySystemTime(now);
            t0 = e.a.interrupt_time();
            CHECK(e.k.KeDelayExecutionThread(0, 0, e.i64(static_cast<int64_t>(e.k.mem.rd64(now)) + ms100(2))) ==
                  st::SUCCESS);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(2)));
            t0 = e.a.interrupt_time();
            e.k.KeStallExecutionProcessor(50);
            CHECK(e.a.interrupt_time() - t0 == 500);
            CHECK(e.k.NtYieldExecution() == kNoYield);  // nothing else ready
            const uint32_t h = e.thread(other);
            CHECK(other_ran == 0);
            CHECK(e.k.NtYieldExecution() == st::SUCCESS);  // the equal-priority thread runs
            CHECK(other_ran == 1);
            e.k.NtWaitForSingleObject(h, 0, 0);
            e.k.NtClose(h);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        lg.check();
    }
}

TEST(timers_signal_guest_objects_and_queue_their_dpcs) {
    cover({"KeSetTimer", "KeSetTimerEx", "KeCancelTimer"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t t1 = e.buf(0x28), t2 = e.buf(0x28), t3 = e.buf(0x28), dpc = e.buf(0x1C), vbl = e.buf(16);
        std::vector<uint64_t> ticks;
        int bad_dpc_ctx = 0;
        const uint32_t routine = e.g.add([&](ngb_guest_ctx& c, const uint32_t* a, uint32_t n) {
            if (c.kind != 1 || n != 4 || a[0] != dpc || a[1] != 0x5150 || e.k.KeGetCurrentIrql() != 2) ++bad_dpc_ctx;
            ticks.push_back(e.a.interrupt_time());
            e.k.KeSetEvent(vbl, 0, 0);  // like a vblank DPC
            return 0u;
        });
        std::vector<uint64_t> frames;
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeInitializeTimerEx(t1, 1);
            e.k.KeInitializeTimerEx(t2, 0);
            e.k.KeInitializeTimerEx(t3, 0);
            e.k.KeInitializeEvent(vbl, 1, 0);
            e.k.KeInitializeDpc(dpc, routine, 0x5150);
            // One-shot synchronization timer: the waiter wakes exactly at the due time, the timer resets.
            const uint64_t t0 = e.a.interrupt_time();
            CHECK(e.k.KeSetTimer(t1, -ms100(5), 0) == 0);
            CHECK(e.a.live_timers() == 1);
            CHECK(e.k.KeWaitForSingleObject(t1, 0, 0, 0, 0) == st::WAIT_0);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(5)));
            CHECK(e.k.mem.rd32(t1 + 4) == 0);
            CHECK(e.a.live_timers() == 0);  // a fired one-shot timer is released
            // Periodic notification timer with a DPC: 16 ms frames.
            const uint64_t p0 = e.a.interrupt_time();
            CHECK(e.k.KeSetTimerEx(t2, -ms100(16), 16, dpc) == 0);
            for (int i = 0; i < 10; ++i) {
                CHECK(e.k.KeWaitForSingleObject(vbl, 0, 0, 0, 0) == st::WAIT_0);
                frames.push_back(e.a.interrupt_time() - p0);
            }
            CHECK(e.k.mem.rd32(t2 + 4) == 1);  // notification timer stays signalled
            CHECK(e.k.KeCancelTimer(t2) == 1);
            CHECK(e.k.KeCancelTimer(t2) == 0);
            // Re-arming an armed timer reports it was set; cancelling a never-set timer reports 0.
            CHECK(e.k.KeSetTimer(t3, -ms100(100), 0) == 0);
            CHECK(e.k.KeSetTimerEx(t3, -ms100(100), 0, 0) == 1);
            CHECK(e.k.KeCancelTimer(t3) == 1);
            CHECK(e.k.KeCancelTimer(t1) == 0);
            CHECK(e.a.live_timers() == 0);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(frames.size() == 10);
        for (size_t i = 0; i < frames.size(); ++i) CHECK(frames[i] == static_cast<uint64_t>(ms100(16) * (i + 1)));
        CHECK(ticks.size() == 10);
        CHECK(bad_dpc_ctx == 0);
        CHECK(e.a.stats().timers_fired == 11);
        lg.check();
    }
}

TEST(practically_infinite_due_times_never_wrap_into_the_past) {
    // RC12 3.2: a guest "forever" (INT64_MIN, or a relative/absolute time whose x100 overflows) must stay in the future.
    // The adapter computed now - due * 100 for the timer's due time: signed overflow (UBSan), and a wrapped value.
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t t1 = e.buf(0x28), t2 = e.buf(0x28), ev = e.buf(16);
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeInitializeTimerEx(t1, 0);
            e.k.KeInitializeTimerEx(t2, 0);
            e.k.KeInitializeEvent(ev, 1, 0);
            CHECK(e.k.KeSetTimer(t1, INT64_MIN, 0) == 0);
            CHECK(e.k.KeSetTimer(t2, -(INT64_MAX / 50), 0) == 0);
            const uint64_t t0 = e.a.interrupt_time();
            // Neither fires: a 50 ms wait on the first times out after exactly 50 ms.
            CHECK(e.k.KeWaitForSingleObject(t1, 0, 0, 0, e.i64(-ms100(50))) == st::TIMEOUT);
            CHECK(e.k.KeWaitForSingleObject(t2, 0, 0, 0, e.i64(0)) == st::TIMEOUT);
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(50)));
            CHECK(e.k.KeCancelTimer(t1) == 1 && e.k.KeCancelTimer(t2) == 1);
            // A wait with an INT64_MIN timeout is a wait without end: a timer satisfies it.
            CHECK(e.k.KeSetTimer(t1, -ms100(3), 0) == 0);
            CHECK(e.k.KeWaitForSingleObject(t1, 0, 0, 0, e.i64(INT64_MIN)) == st::WAIT_0);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        lg.check();
    }
}

TEST(cancelling_a_timer_whose_expiry_is_already_queued_is_safe) {
    // A device callback (or guest DPC) earlier in the same service pass cancels a KTIMER whose expiry callback is
    // already queued behind it: the callback must see a retired record, not freed memory (ASan checks).
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        struct Ctx { Env* e; uint32_t timer; uint32_t result; } ctx{&e, 0, 7};
        uint32_t dev = 0;
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            ctx.timer = e.buf(0x28);
            e.k.KeInitializeTimerEx(ctx.timer, 1);
            CHECK(e.s.create_timer(false, &dev) == NGB_STATUS_SUCCESS);
            CHECK(e.s.set_timer_ns(dev, 5'000'000, 0, [](void* p) {
                Ctx* c = static_cast<Ctx*>(p);
                c->result = c->e->k.KeCancelTimer(c->timer);
            }, &ctx) == NGB_STATUS_SUCCESS);
            CHECK(e.k.KeSetTimer(ctx.timer, -ms100(5), 0) == 0);  // same deadline, queued after the device timer
            CHECK(e.k.KeWaitForSingleObject(ctx.timer, 0, 0, 0, e.i64(-ms100(10))) == st::TIMEOUT);
            CHECK(e.a.live_timers() == 0);
            return 0u;
        });
        e.s.close(dev);
        CHECK(r == RunResult::AllExited);
        CHECK(ctx.result == 0);  // already expired in the scheduler: nothing left to cancel
        CHECK(e.a.stats().timers_fired == 0);
        lg.check();
    }
}

TEST(dpcs_run_in_dpc_context_and_can_be_removed) {
    cover({"KeInsertQueueDpc", "KeRemoveQueueDpc"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const uint32_t d1 = e.buf(0x1C), d2 = e.buf(0x1C);
        std::vector<std::string> log;
        bool ctx_ok = true;
        uint32_t interrupted_thread = 0;
        const uint32_t routine = e.g.add([&](ngb_guest_ctx& c, const uint32_t* a, uint32_t n) {
            ctx_ok &= &c == e.a.dpc_context() && c.kind == 1 && n == 4 && e.k.KeGetCurrentIrql() == 2;
            ctx_ok &= e.k.mem.rd8(a[0] + 2) == 0;  // Inserted is cleared before the routine runs
            interrupted_thread = e.k.KeGetCurrentThread();
            log.push_back("dpc " + std::to_string(a[1]) + " " + std::to_string(a[2]) + " " + std::to_string(a[3]));
            // A DPC may not block.
            const uint32_t ev = e.buf(16);
            e.k.KeInitializeEvent(ev, 1, 0);
            if (e.k.KeWaitForSingleObject(ev, 0, 0, 0, 0) != kInvalidDeviceState) ctx_ok = false;
            return 0u;
        });
        e.k.KeInitializeDpc(d1, routine, 1);
        e.k.KeInitializeDpc(d2, routine, 2);
        // Before the scheduler runs, a queued DPC waits for the first service pass: it can be removed.
        CHECK(e.k.KeInsertQueueDpc(d2, 7, 8) == 1);
        CHECK(e.k.KeInsertQueueDpc(d2, 9, 9) == 0);
        CHECK(e.k.mem.rd32(d2 + 0x14) == 7);  // a refused insertion leaves the KDPC untouched
        CHECK(e.k.KeRemoveQueueDpc(d2) == 1);
        CHECK(e.k.KeRemoveQueueDpc(d2) == 0);
        uint32_t main_obj = 0;
        const RunResult r = e.boot([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            main_obj = c.thread_object;
            CHECK(e.k.KeInsertQueueDpc(d1, 3, 4) == 1);  // runs inside the call (dispatch level above any thread)
            CHECK(log.size() == 1);
            CHECK(ngb_guest_cur == &c);
            CHECK(e.k.mem.rd8(d1 + 2) == 0);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(log.size() == 1 && log[0] == "dpc 1 3 4");
        CHECK(ctx_ok);
        CHECK(interrupted_thread == main_obj);  // KeGetCurrentThread in a DPC: the interrupted thread
        CHECK(e.a.stats().dpcs_run == 1 && e.a.stats().dpcs_removed == 1);
        CHECK(e.saw_error("blocking wait outside a guest thread"));
        e.errors.clear();
        lg.check();
    }
}

TEST(priorities_suspend_and_resume) {
    cover({"KeSetBasePriorityThread", "KeQueryBasePriorityThread", "KeSetPriorityThread", "NtSuspendThread",
           "NtResumeThread"});
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        std::vector<std::string> order;
        const uint32_t worker = e.g.add([&](ngb_guest_ctx&, const uint32_t* a, uint32_t) {
            order.push_back("w" + std::to_string(a[0]));
            return 0u;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            const uint32_t me = c.thread_object, prev = e.buf(4);
            CHECK(e.k.KeQueryBasePriorityThread(me) == 0);
            CHECK(e.s.get_priority(c.thread_id) == 8);
            CHECK(e.k.KeSetBasePriorityThread(me, 2) == 0);  // returns the previous increment
            CHECK(e.s.get_priority(c.thread_id) == 10);
            CHECK(e.k.KeQueryBasePriorityThread(me) == 2);
            CHECK(e.k.KeSetBasePriorityThread(me, 16) == 2);  // saturates at 15
            CHECK(e.s.get_priority(c.thread_id) == 15);
            CHECK(e.k.KeSetBasePriorityThread(me, -16) == 16);
            CHECK(e.s.get_priority(c.thread_id) == 1);
            CHECK(e.k.KeSetPriorityThread(me, 12) == 1);  // absolute; returns the old priority
            CHECK(e.s.get_priority(c.thread_id) == 12);
            // A suspended thread does not run; resuming it at a higher priority runs it inside the call.
            const uint32_t h = e.thread(worker, 1, true);
            CHECK(e.k.NtResumeThread(h, prev) == st::SUCCESS && e.k.mem.rd32(prev) == 1);
            CHECK(order.empty());  // priority 8 < 12
            CHECK(e.k.NtSuspendThread(h, prev) == st::SUCCESS && e.k.mem.rd32(prev) == 0);
            CHECK(e.k.NtSuspendThread(h, prev) == st::SUCCESS && e.k.mem.rd32(prev) == 1);
            e.k.KeDelayExecutionThread(0, 0, e.i64(-ms100(1)));
            CHECK(order.empty());  // suspended: main's sleep let nothing run
            CHECK(e.k.NtResumeThread(h, prev) == st::SUCCESS && e.k.mem.rd32(prev) == 2);
            CHECK(e.k.KeSetPriorityThread(e.body(h), 13) == 8);
            CHECK(order.empty());  // still suspended once
            CHECK(e.k.NtResumeThread(h, prev) == st::SUCCESS && e.k.mem.rd32(prev) == 1);
            CHECK(order.size() == 1);  // ran at once: 13 > 12
            CHECK(e.k.NtSuspendThread(h, prev) == kThreadIsTerminating);
            CHECK(e.k.NtSuspendThread(0x4444, prev) == st::INVALID_HANDLE);
            const uint32_t ev = e.event(0, 0);
            CHECK(e.k.NtSuspendThread(ev, prev) == st::OBJECT_TYPE_MISMATCH);
            e.k.NtClose(ev);
            e.k.NtClose(h);
            // A boosted thread runs before the creator; a lowered one after it.
            const uint32_t h2 = e.thread(worker, 2, true), h3 = e.thread(worker, 3, true);
            e.k.KeSetBasePriorityThread(e.body(h2), 6);  // 14
            e.k.KeSetBasePriorityThread(e.body(h3), -2);  // 6
            e.k.NtResumeThread(h3, prev);
            e.k.NtResumeThread(h2, prev);
            order.push_back("main");
            e.k.NtWaitForSingleObject(h3, 0, 0);
            e.k.NtClose(h2);
            e.k.NtClose(h3);
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(order.size() == 4 && order[1] == "w2" && order[2] == "main" && order[3] == "w3");
        lg.check();
    }
}

TEST(thunk_abi_calls_reach_the_scheduler) {
    // The recompiled code's path: Kernel::call(ordinal, regs) with stdcall arguments on the thread's guest stack.
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        const RunResult r = e.boot([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) {
            auto call = [&](uint32_t ordinal, std::vector<uint32_t> args) {
                CpuRegs regs;
                uint32_t sp = c.esp - 4 * static_cast<uint32_t>(args.size() + 1);
                regs.esp = sp;
                e.k.mem.wr32(sp, 0x00012345);  // return address
                for (size_t i = 0; i < args.size(); ++i) e.k.mem.wr32(sp + 4 + 4 * static_cast<uint32_t>(i), args[i]);
                e.k.call(ordinal, regs);
                CHECK(regs.esp == c.esp);  // stdcall: the callee popped everything
                return regs.eax;
            };
            const uint32_t iv = e.i64(-ms100(3));
            const uint64_t t0 = e.a.interrupt_time();
            CHECK(call(99, {0, 0, iv}) == st::SUCCESS);  // KeDelayExecutionThread
            CHECK(e.a.interrupt_time() - t0 == static_cast<uint64_t>(ms100(3)));
            CHECK(call(238, {}) == 0x40000024);  // NtYieldExecution, nothing to yield to
            const uint32_t ev = e.buf(16);
            e.k.KeInitializeEvent(ev, 0, 1);
            CHECK(call(159, {ev, 0, 0, 0, 0}) == st::WAIT_0);  // KeWaitForSingleObject
            CHECK(call(104, {}) == c.thread_object);           // KeGetCurrentThread
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        lg.check();
    }
}

TEST(thread_creation_failing_after_the_scheduler_thread_exists_never_runs_it) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        LeakGuard lg(e);
        bool ran = false;
        const uint32_t fn = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) { ran = true; return 0u; });
        NTSTATUS failed = st::SUCCESS;
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            const uint32_t h = e.buf(4);
            const uint32_t keep = e.k.ob.max_handles;
            e.k.ob.max_handles = static_cast<uint32_t>(e.k.ob.handle_count());  // the table is full: no handle for it
            failed = e.k.PsCreateSystemThreadEx(h, 0, 0x4000, 0, 0, fn, 0, 0, 0, 0);
            e.k.ob.max_handles = keep;
            return 0u;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(failed == st::INSUFFICIENT_RESOURCES);
        CHECK(!ran);
        CHECK(e.a.stats().threads_created == 2 && e.a.stats().threads_exited == 2);  // boot thread + the abandoned one
        CHECK(e.a.live_threads() == 0);
        lg.check();
    }
}

TEST(deadlock_is_reported_and_shutdown_releases_everything) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        const Env::Tables before = e.tables();
        const uint32_t ev = e.buf(16);
        e.k.KeInitializeEvent(ev, 1, 0);
        uint32_t h = 0;
        const uint32_t fn = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) {
            e.k.KeWaitForSingleObject(ev, 0, 0, 0, 0);  // nobody will ever set it
            return 0u;
        });
        CHECK(e.a.start_thread(fn, 0, h) == st::SUCCESS);
        CHECK(e.s.run() == RunResult::Deadlock);
        CHECK(e.a.wait_lists() == 1);
        CHECK(!e.s.deadlock_report().empty());
        e.a.detach();  // unwinds the blocked thread (host build) and frees its guest stack and records
        CHECK(e.a.wait_lists() == 0 && e.a.live_threads() == 0);
        CHECK(e.k.NtClose(h) == st::SUCCESS);
        // The thread object still carries the reference of a thread that never exited: reported, not hidden.
        const Env::Tables after = e.tables();
        CHECK(after.stacks == before.stacks - 1);  // the DPC stack went with detach; no thread stack is left
        CHECK(after.handles == before.handles);
    }
}

TEST(seh_interface_stub_contract) {
    // RtlUnwind & co. are an interface stub (guest_seh.h): they fail loudly with STATUS_NOT_IMPLEMENTED and touch
    // nothing until the recompiler installs its resume/capture hooks.
    ngb_guest_ctx c{};
    CHECK(ngb_seh_unwind(&c, 0x1000, 0x2000, 0, 0) == NGB_STATUS_NOT_IMPLEMENTED);
    CHECK(std::string(ngb_seh_last_error()).find("RtlUnwind") != std::string::npos);
    CHECK(ngb_seh_raise(&c, 0x3000, 0x4000) == NGB_STATUS_NOT_IMPLEMENTED);
    CHECK(std::string(ngb_seh_last_error()).find("RtlRaiseException") != std::string::npos);
    CHECK(ngb_seh_capture_context(&c, 0x5000) == NGB_STATUS_NOT_IMPLEMENTED);
    static uint32_t captured = 0;
    static const ngb_seh_hooks hooks = {nullptr, [](ngb_guest_ctx*, uint32_t va) { captured = va; }};
    CHECK(ngb_seh_install(&hooks) == nullptr);
    CHECK(ngb_seh_capture_context(&c, 0x5000) == 0 && captured == 0x5000);
    CHECK(ngb_seh_install(nullptr) == &hooks);
}

TEST(all_22_forwarded_exports_are_covered) {
    // KERNEL_SHIM.md section 2, status FWD: every one is exercised above on the real scheduler.
    const char* fwd[] = {"KeCancelTimer", "KeDelayExecutionThread", "KeGetCurrentThread", "KeInsertQueueDpc",
                         "KeQueryBasePriorityThread", "KeRemoveQueueDpc", "KeSetBasePriorityThread",
                         "KeSetPriorityThread", "KeSetTimer", "KeSetTimerEx", "KeStallExecutionProcessor",
                         "KeWaitForMultipleObjects", "KeWaitForSingleObject", "NtResumeThread", "NtSuspendThread",
                         "NtWaitForSingleObject", "NtWaitForSingleObjectEx", "NtWaitForMultipleObjectsEx",
                         "NtYieldExecution", "PsCreateSystemThread", "PsCreateSystemThreadEx",
                         "PsTerminateSystemThread"};
    CHECK(sizeof(fwd) / sizeof(fwd[0]) == 22);
    for (const char* n : fwd) {
        if (!covered().count(n)) std::printf("  not covered: %s\n", n);
        CHECK(covered().count(n) == 1);
    }
}
