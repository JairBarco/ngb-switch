// SPDX-License-Identifier: GPL-3.0-or-later
// Priority, preemption, quantum, starvation, inversion, suspend/resume: the Xbox scheduling rules on synthetic programs.
#define NGB_TEST_NAME "test_sched_core"
#include "sched_test.hpp"

using namespace schedtest;

TEST(higher_priority_created_runs_at_once) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle h;
        s.create_thread([&] {
            ngb_handle x;
            log.add("M1");
            s.create_thread([&] { log.add("H"); }, 10, &x, "H");  // above M: runs inside create_thread
            log.add("M2");
            s.create_thread([&] { log.add("L"); }, 4, &x, "L");   // below M: waits until M blocks or exits
            log.add("M3");
        }, 8, &h, "M");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "M1 H M2 M3 L");
        CHECK(count_switches(s, Reason::PreemptSync) == 1);
    }
}

TEST(set_event_switches_inside_the_call) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle ev, h;
        s.create_event(false, false, &ev);
        s.create_thread([&] {
            log.add("H-wait");
            CHECK(s.wait(ev, false, nullptr) == NGB_STATUS_WAIT_0);
            log.add("H-woke");
        }, 12, &h, "H");
        s.create_thread([&] {
            log.add("L-set");
            int32_t prev = -1;
            s.set_event(ev, 0, &prev);
            CHECK(prev == 0);
            log.add("L-after");
        }, 4, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "H-wait L-set H-woke L-after");
        CHECK(count_switches(s, Reason::PreemptSync) == 1);
        CHECK(s.signal_state(ev) == 0);  // synchronization event consumed by the waiter
    }
}

TEST(equal_priority_round_robin_by_quantum) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        int64_t end_a = 0, end_b = 0;
        ngb_handle h;
        s.create_thread([&] { s.consume(ms(35)); end_a = s.now_ns(); }, 8, &h, "A");
        s.create_thread([&] { s.consume(ms(35)); end_b = s.now_ns(); }, 8, &h, "B");
        CHECK(s.run() == RunResult::AllExited);
        // A 0-10, B 10-20, A 20-30, B 30-40, A 40-50, B 50-60, A 60-65 done, B 65-70 done.
        CHECK(end_a == ms(65));
        CHECK(end_b == ms(70));
        CHECK(count_switches(s, Reason::Quantum) == 6);
    }
}

TEST(quantum_measured_at_checkpoints) {
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.ns_per_checkpoint = 1000;  // 1 us of guest time per back-edge
        c.poll_interval = 16;        // slow path every 16 us
        Scheduler s(c);
        ngb_handle h;
        auto spin = [] { for (int i = 0; i < 25'000; ++i) ngb_sched_checkpoint(); };
        s.create_thread(spin, 8, &h, "A");
        s.create_thread(spin, 8, &h, "B");
        CHECK(s.run() == RunResult::AllExited);
        // Each slice ends at the first slow path at or after 10 ms of its own run time.
        int64_t last = 0;
        int slices = 0;
        for (const auto& r : s.trace().records()) {
            if (r.kind != TraceKind::Switch || r.reason != Reason::Quantum) continue;
            const int64_t len = r.t_ns - last;
            CHECK(len >= ms(10) && len < ms(10) + us(16));
            last = r.t_ns;
            ++slices;
        }
        CHECK(slices == 4);
        CHECK(s.now_ns() == ms(50));
    }
}

TEST(lower_priority_gets_one_quantum_after_starving) {
    FOR_EACH_BACKEND(b) {
        for (bool starve_on : {true, false}) {
            Config c = cfg(b);
            if (!starve_on) c.starve_ns = 0;
            Scheduler s(c);
            int64_t l_done = -1;
            ngb_handle h;
            s.create_thread([&] { s.consume(ms(200)); }, 10, &h, "H");
            s.create_thread([&] { s.consume(ms(5)); l_done = s.now_ns(); }, 5, &h, "L");
            CHECK(s.run() == RunResult::AllExited);
            if (starve_on) {
                CHECK(l_done == ms(55));  // ready since 0, starved at H's quantum end at 50 ms
                CHECK(count_switches(s, Reason::Starve) == 1);
            } else {
                CHECK(l_done == ms(205));
                CHECK(count_switches(s, Reason::Starve) == 0);
            }
        }
    }
}

TEST(priority_inversion_is_bounded_by_the_starvation_rule) {
    FOR_EACH_BACKEND(b) {
        for (bool cs : {false, true}) {
            ScenarioResult r = scenario_inversion(cfg(b), cs);
            CHECK(r.ok);
            // L took the lock at 0, lost the CPU at 1 ms; M spins; L is starved from 51 ms, finishes its 4 ms: 55 ms.
            CHECK(r.values[1] == 0);
            CHECK(r.values[0] == ms(55));
            Config off = cfg(b);
            off.starve_ns = 0;
            ScenarioResult r2 = scenario_inversion(off, cs);
            CHECK(r2.ok);
            CHECK(r2.values[0] == ms(305));  // without the rule H waits for M's whole 300 ms spin
        }
    }
}

TEST(async_readiness_waits_for_the_next_checkpoint) {
    FOR_EACH_BACKEND(b) {
        for (int interval : {1, 16, 64, 256}) {
            Config c = cfg(b);
            c.ns_per_checkpoint = 300;
            c.poll_interval = interval;
            Scheduler s(c);
            int64_t woke = -1;
            const int64_t due = us(1000) + 100;  // not a multiple of 300 ns: lands between two checkpoints
            ngb_handle h;
            s.create_thread([&] { s.sleep_ns(due); woke = s.now_ns(); }, 12, &h, "H");
            s.create_thread([&] { for (int i = 0; i < 100'000; ++i) ngb_sched_checkpoint(); }, 4, &h, "L");
            CHECK(s.run() == RunResult::AllExited);
            CHECK(woke > due);
            CHECK(s.stats().max_async_latency_ns <= static_cast<int64_t>(interval) * 300);
            CHECK(woke - due <= static_cast<int64_t>(interval) * 300);
            CHECK(count_switches(s, Reason::PreemptAsync) == 1);
        }
    }
}

TEST(consume_is_preemptible_exactly_at_deadlines) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        int64_t woke = -1;
        ngb_handle h;
        s.create_thread([&] { s.sleep_ns(us(1234)); woke = s.now_ns(); }, 12, &h, "H");
        s.create_thread([&] { s.consume(ms(3)); }, 4, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(woke == us(1234));
        CHECK(s.stats().max_async_latency_ns == 0);
    }
}

TEST(preempted_thread_resumes_before_its_peers) {
    FOR_EACH_BACKEND(b) {
        for (bool front : {true, false}) {
            Config c = cfg(b);
            c.preempted_to_front = front;
            Scheduler s(c);
            Log log;
            ngb_handle ev, h;
            s.create_event(false, false, &ev);
            s.create_thread([&] { s.wait(ev, false, nullptr); log.add("H"); }, 12, &h, "H");
            s.create_thread([&] {
                log.add("A1");
                s.set_event(ev, 0, nullptr);  // H preempts A
                log.add("A2");
            }, 8, &h, "A");
            s.create_thread([&] { log.add("B"); }, 8, &h, "B");
            CHECK(s.run() == RunResult::AllExited);
            CHECK(log.str() == (front ? "A1 H A2 B" : "A1 H B A2"));
        }
    }
}

TEST(yield_only_to_equal_or_higher) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle h;
        s.create_thread([&] {
            log.add("A1");
            CHECK(s.yield() == NGB_STATUS_SUCCESS);  // B (equal) runs
            log.add("A2");
        }, 8, &h, "A");
        s.create_thread([&] {
            log.add("B1");
            CHECK(s.yield() == NGB_STATUS_SUCCESS);
            log.add("B2");
        }, 8, &h, "B");
        s.create_thread([&] { log.add("L"); }, 2, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "A1 B1 A2 B2 L");

        Scheduler s2(cfg(b));
        ngb_status st = 0;
        s2.create_thread([&] { st = s2.yield(); }, 8, &h, "A");
        s2.create_thread([&] {}, 2, &h, "L");
        CHECK(s2.run() == RunResult::AllExited);
        CHECK(st == 0x40000024);  // STATUS_NO_YIELD_PERFORMED: only a lower-priority thread was ready
        CHECK(s2.delay(false, 0) == NGB_STATUS_INVALID_STATE);  // not from the dispatcher context
    }
}

TEST(priority_changes_reschedule) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle hb, ha;
        s.create_thread([&] {
            log.add("A1");
            int old = -1;
            s.set_priority(s.current_thread(), 6, &old);  // below B: B runs now
            CHECK(old == 10);
            log.add("A2");
        }, 10, &ha, "A");
        s.create_thread([&] {
            log.add("B1");
            s.set_priority(ha, 9, nullptr);  // raise a ready thread above B: it preempts B
            log.add("B2");
        }, 8, &hb, "B");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "A1 B1 A2 B2");
    }
}

TEST(wait_increment_boost_and_decay) {
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.wait_increments = true;
        Scheduler s(c);
        ngb_handle ev, hw, hm;
        int boosted = -1, later = -1;
        s.create_event(false, false, &ev);
        s.create_thread([&] {
            s.wait(ev, false, nullptr);
            boosted = s.get_priority(s.current_thread());
            s.consume(ms(25));  // two quantum ends: decays by one level each
            later = s.get_priority(s.current_thread());
        }, 6, &hw, "W");
        s.create_thread([&] { s.sleep_ns(ms(1)); s.set_event(ev, 2, nullptr); }, 7, &hm, "S");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(boosted == 8);
        CHECK(later == 6);

        Scheduler s2(cfg(b));  // increments ignored by default (as the PC port)
        s2.create_event(false, false, &ev);
        s2.create_thread([&] { s2.wait(ev, false, nullptr); boosted = s2.get_priority(s2.current_thread()); }, 6, &hw);
        s2.create_thread([&] { s2.sleep_ns(ms(1)); s2.set_event(ev, 2, nullptr); }, 7, &hm);
        CHECK(s2.run() == RunResult::AllExited);
        CHECK(boosted == 6);
    }
}

TEST(suspend_and_resume) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle hv, hs;
        s.create_thread([&] { log.add("V1"); s.yield(); log.add("V2"); }, 8, &hv, "V");
        s.create_thread([&] { log.add("S"); }, 8, &hs, "S", NGB_THREAD_CREATE_SUSPENDED);
        ngb_handle hc;
        s.create_thread([&] {
            uint32_t prev = 99;
            CHECK(s.suspend_thread(hv, &prev) == NGB_STATUS_SUCCESS);  // V is ready: leaves the ready queue
            CHECK(prev == 0);
            CHECK(s.thread_state(hv) == ThreadState::Suspended);
            s.consume(ms(1));
            log.add("C1");
            CHECK(s.resume_thread(hs, &prev) == NGB_STATUS_SUCCESS);
            CHECK(prev == 1);
            CHECK(s.resume_thread(hv, nullptr) == NGB_STATUS_SUCCESS);
            log.add("C2");
            s.suspend_thread(s.current_thread(), nullptr);  // self-suspend: blocks here
            log.add("C3");
        }, 9, &hc, "C");
        ngb_handle hr;
        s.create_thread([&] { s.consume(ms(2)); s.resume_thread(hc, nullptr); log.add("R"); }, 1, &hr, "R");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "C1 C2 S V1 V2 C3 R");
    }
}

TEST(exit_thread_from_deep_stack) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle h;
        bool after = false;
        struct Guard { int* n; ~Guard() { ++*n; } };
        int dtors = 0;
        s.create_thread([&] {
            Guard g{&dtors};
            auto deep = [&](auto&& self, int d) -> void {
                if (d < 0) return;  // never taken; gives gcc a returning path (-Winfinite-recursion)
                if (d == 0) ngb_sched_exit_thread(42);
                self(self, d - 1);
            };
            deep(deep, 10);
            after = true;
        }, 8, &h, "X");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(!after);
        CHECK(s.exit_status(h) == 42);
        CHECK(dtors == 1);
        CHECK(s.thread_state(h) == ThreadState::Terminated);
    }
}

TEST(switch_hook_sees_every_incoming_thread) {
    // Config::on_switch_in (ADR 0017, guest register-state pointer): called on the incoming thread each time it gets
    // the CPU, with its set_thread_user pointer; never while another thread runs.
    static void* g_cur = nullptr;
    static int g_calls = 0;
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.on_switch_in = [](void* u) { g_cur = u; ++g_calls; };
        g_cur = nullptr;
        g_calls = 0;
        Scheduler s(c);
        int a_tag = 1, b_tag = 2, wrong = 0;
        ngb_handle ha, hb;
        s.create_thread([&] {
            for (int i = 0; i < 20; ++i) { s.consume(ms(6)); if (g_cur != &a_tag) ++wrong; }
        }, 8, &ha, "A", NGB_THREAD_CREATE_SUSPENDED);
        s.create_thread([&] {
            for (int i = 0; i < 20; ++i) { s.consume(ms(6)); if (g_cur != &b_tag) ++wrong; }
        }, 8, &hb, "B", NGB_THREAD_CREATE_SUSPENDED);
        CHECK(s.set_thread_user(ha, &a_tag) == NGB_STATUS_SUCCESS);
        CHECK(s.set_thread_user(hb, &b_tag) == NGB_STATUS_SUCCESS);
        CHECK(s.thread_user(ha) == &a_tag);
        CHECK(s.set_thread_user(0x1234, nullptr) == NGB_STATUS_INVALID_HANDLE);
        s.resume_thread(ha, nullptr);
        s.resume_thread(hb, nullptr);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(wrong == 0);
        CHECK(g_calls >= 10);  // 240 ms of work in 10 ms quanta, two threads
    }
}

// FiberBackend::adopt (asm): a record for a context the backend did not create, here a fiber of a second backend
// instance (as src/recomp_rt/rt_fibers.cpp does inside a scheduler thread). Switching away from it and back must
// resume it, under ASan/TSan too (the record learns its real stack when it first leaves). The threads backend has
// no adopt.
TEST(asm_backend_adopts_a_foreign_context) {
    if (!backend_available(BackendKind::Asm)) return;
    struct Ctx {
        FiberBackend* outer;
        FiberBackend* inner;
        Fiber* outer_fiber;
        Fiber* adopted = nullptr;
        Fiber* worker = nullptr;
        int hops = 0;
        bool done = false;
    };
    auto outer = make_backend(BackendKind::Asm);
    auto inner = make_backend(BackendKind::Asm);
    Ctx c{outer.get(), inner.get(), nullptr};
    c.worker = inner->create([](void* p) {
        auto* x = static_cast<Ctx*>(p);
        for (;;) {
            ++x->hops;
            x->inner->switch_to(x->worker, x->adopted);
        }
    }, &c, 64 * 1024);
    c.outer_fiber = outer->create([](void* p) {
        auto* x = static_cast<Ctx*>(p);
        x->adopted = x->inner->adopt();  // this context, owned by the outer backend
        volatile int on_stack = 7;
        for (int i = 0; i < 3; ++i) x->inner->switch_to(x->adopted, x->worker);
        x->done = on_stack == 7 && x->hops == 3;
        x->outer->exit_to(x->outer_fiber, x->outer->main_fiber());
    }, &c, 64 * 1024);
    CHECK(c.worker != nullptr && c.outer_fiber != nullptr);
    outer->switch_to(outer->main_fiber(), c.outer_fiber);
    CHECK(c.done);
    CHECK(c.adopted != nullptr);
    inner->destroy(c.adopted);  // frees only the record
    inner->destroy(c.worker);
    outer->destroy(c.outer_fiber);
    if (backend_available(BackendKind::Threads)) CHECK(make_backend(BackendKind::Threads)->adopt() == nullptr);
}

// IRQL model (SCHEDULER.md section 4a): a vector is delivered only above the current IRQL, DPCs and switches only
// below DISPATCH_LEVEL (2), lowering delivers what was held back inside set_irql, and the IRQL is per thread.
TEST(irql_masks_vectors_dpcs_and_switches_until_lowered) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        s.connect_interrupt(5, [](void* p, uint32_t) { static_cast<Log*>(p)->add("isr5"); }, &log);
        s.set_interrupt_irql(5, 22);
        ngb_handle h, ev;
        CHECK(s.create_event(false, false, &ev) == NGB_STATUS_SUCCESS);
        s.create_thread([&] {
            s.wait(ev, false, nullptr);
            log.add("hi@" + std::to_string(s.irql()));
        }, 12, &h, "H");
        s.create_thread([&] {
            s.set_irql(22);
            s.post_interrupt(5);
            s.consume(us(100));
            log.add("raised");
            s.set_irql(2);  // 22 > 2: delivered here
            s.queue_dpc([&] { log.add("dpc"); });
            s.set_event(ev, 0, nullptr);  // readies H (12 > 4): held at DISPATCH_LEVEL
            s.consume(ms(30));            // past the quantum: still no switch
            CHECK(s.yield() == 0x40000024);
            const int64_t t = s.now_ns();
            CHECK(s.spin_wait(us(100)) == NGB_STATUS_SUCCESS);  // returns in place, the clock moved on
            CHECK(s.now_ns() == t + us(100));
            log.add("dispatch");
            s.set_irql(0);  // the DPC, then H, inside this call
            log.add("passive");
        }, 4, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "raised isr5 dispatch dpc hi@0 passive");
        CHECK(s.stats().irql_deferred_isrs == 1 && s.stats().irql_deferred_dpcs == 1);
        CHECK(s.stats().irql_deferred_switches >= 1 && s.stats().spin_waits_raised == 1);
        CHECK(s.irql() == 0);
    }
}

TEST(irql_is_saved_per_thread_and_device_timers_ignore_it) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        Log log;
        ngb_handle h, ev, tm, tm2;
        CHECK(s.create_event(false, false, &ev) == NGB_STATUS_SUCCESS);
        CHECK(s.create_timer(false, &tm) == NGB_STATUS_SUCCESS);
        CHECK(s.create_timer(false, &tm2) == NGB_STATUS_SUCCESS);
        s.create_thread([&] {
            s.set_irql(2);
            s.set_device_timer_ns(tm, us(50), 0, [](void* p) { static_cast<Log*>(p)->add("hw"); }, &log);
            s.set_timer_ns(tm2, us(50), 0, [](void* p) { static_cast<Log*>(p)->add("timer-dpc"); }, &log);
            for (int i = 0; i < 3; ++i) s.spin_wait(us(100));
            log.add("spun");
            s.wait(ev, false, nullptr);  // blocks at DISPATCH_LEVEL (counted); resumes at 2
            log.add("A@" + std::to_string(s.irql()));
            s.set_irql(0);
        }, 8, &h, "A");
        s.create_thread([&] {
            log.add("B@" + std::to_string(s.irql()));
            s.set_event(ev, 0, nullptr);
        }, 8, &h, "B");
        CHECK(s.run() == RunResult::AllExited);
        // The device timer fires while A spins raised; the timer DPC waits until A blocks (B's context is PASSIVE).
        CHECK(log.str() == "hw spun timer-dpc B@0 A@2");
        if (log.str() != "hw spun timer-dpc B@0 A@2") std::printf("%s\n", log.str().c_str());
        CHECK(s.stats().raised_blocks == 1);
    }
}
