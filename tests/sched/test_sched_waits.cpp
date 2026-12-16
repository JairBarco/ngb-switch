// SPDX-License-Identifier: GPL-3.0-or-later
// Wait objects and NtWaitForMultipleObjects semantics: events, semaphores, mutants, timers, thread objects, critical
// sections, wait-any/wait-all, timeouts, delays, APCs, DPCs, interrupts, deadlock detection, error codes.
#define NGB_TEST_NAME "test_sched_waits"
#include <atomic>
#include <thread>

#include "sched_test.hpp"

using namespace schedtest;

TEST(notification_event_wakes_all_sync_event_wakes_one) {
    FOR_EACH_BACKEND(b) {
        for (bool notification : {true, false}) {
            Scheduler s(cfg(b));
            ngb_handle ev, h;
            int woke = 0;
            s.create_event(notification, false, &ev);
            for (int i = 0; i < 3; ++i)
                s.create_thread([&] { if (s.wait_ns(ev, ms(10)) == NGB_STATUS_WAIT_0) ++woke; }, 8, &h);
            s.create_thread([&] { s.set_event(ev, 0, nullptr); }, 4, &h, "setter");
            CHECK(s.run() == RunResult::AllExited);
            CHECK(woke == (notification ? 3 : 1));
            CHECK(s.signal_state(ev) == (notification ? 1 : 0));
        }
    }
}

TEST(pulse_and_reset_event) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle ev, h;
        int woke = 0;
        s.create_event(true, false, &ev);
        for (int i = 0; i < 2; ++i) s.create_thread([&] { if (s.wait_ns(ev, ms(1)) == 0) ++woke; }, 8, &h);
        s.create_thread([&] {
            int32_t prev = -1;
            s.pulse_event(ev, 0, &prev);  // wakes current waiters, leaves the event clear
            CHECK(prev == 0);
            CHECK(s.signal_state(ev) == 0);
            s.set_event(ev, 0, nullptr);
            s.reset_event(ev, &prev);
            CHECK(prev == 1);
            CHECK(s.wait_ns(ev, 0) == NGB_STATUS_TIMEOUT);  // zero timeout = poll
        }, 4, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(woke == 2);
    }
}

TEST(semaphore_counts_limit_and_multi_release) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle sem, h;
        Log log;
        CHECK(s.create_semaphore(3, 2, &sem) == NGB_STATUS_INVALID_PARAMETER);
        s.create_semaphore(1, 3, &sem);
        for (int i = 0; i < 3; ++i)
            s.create_thread([&, i] { s.wait(sem, false, nullptr); log.add("w" + std::to_string(i)); }, 8, &h);
        s.create_thread([&] {
            int32_t prev = -1;
            CHECK(s.release_semaphore(sem, 4, 0, &prev) == NGB_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
            CHECK(s.release_semaphore(sem, 0, 0, &prev) == NGB_STATUS_INVALID_PARAMETER);
            CHECK(s.release_semaphore(sem, 3, 0, &prev) == NGB_STATUS_SUCCESS);  // wakes the two FIFO waiters
            CHECK(prev == 0);
            CHECK(s.signal_state(sem) == 1);
            log.add("rel");
        }, 4, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "w0 w1 w2 rel");  // both waiters are above the releaser: they run inside the call
        CHECK(s.signal_state(sem) == 1);
    }
}

TEST(mutant_recursion_ownership_and_abandonment) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle m, h, hx;
        s.create_mutant(false, &m);
        ngb_status abandoned_status = 0;
        s.create_thread([&] {
            CHECK(s.wait(m, false, nullptr) == NGB_STATUS_WAIT_0);
            CHECK(s.wait(m, false, nullptr) == NGB_STATUS_WAIT_0);  // recursive
            CHECK(s.signal_state(m) == -1);
            int32_t prev = 0;
            CHECK(s.release_mutant(m, &prev) == NGB_STATUS_SUCCESS);
            CHECK(prev == -1);
            s.consume(ms(1));
            // exits still owning it once: the mutant is abandoned
        }, 8, &hx, "owner");
        s.create_thread([&] {
            CHECK(s.release_mutant(m, nullptr) == NGB_STATUS_MUTANT_NOT_OWNED);
            abandoned_status = s.wait(m, false, nullptr);
            CHECK(s.wait(m, false, nullptr) == NGB_STATUS_WAIT_0);  // abandoned is reported once
            s.release_mutant(m, nullptr);
            s.release_mutant(m, nullptr);
            CHECK(s.signal_state(m) == 1);
        }, 6, &h, "next");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(abandoned_status == NGB_STATUS_ABANDONED_WAIT_0);
    }
}

TEST(wait_any_reports_lowest_signalled_index) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle e[3], h;
        for (auto& x : e) s.create_event(true, false, &x);
        s.set_event(e[1], 0, nullptr);
        s.set_event(e[2], 0, nullptr);
        ngb_status st1 = -1, st2 = -1;
        s.create_thread([&] {
            st1 = s.wait_multiple(e, 3, false, false, nullptr);
            s.reset_event(e[1], nullptr);
            s.reset_event(e[2], nullptr);
            st2 = s.wait_multiple(e, 3, false, false, nullptr);  // blocks until the setter
        }, 8, &h);
        s.create_thread([&] { s.set_event(e[2], 0, nullptr); }, 4, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(st1 == NGB_STATUS_WAIT_0 + 1);
        CHECK(st2 == NGB_STATUS_WAIT_0 + 2);
    }
}

TEST(wait_all_is_atomic) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle sem1, sem2, ev, h;
        s.create_semaphore(1, 5, &sem1);
        s.create_semaphore(0, 5, &sem2);
        s.create_event(false, false, &ev);
        ngb_status st = -1;
        int64_t when = -1;
        s.create_thread([&] {
            ngb_handle hs[3] = {sem1, sem2, ev};
            st = s.wait_multiple(hs, 3, true, false, nullptr);
            when = s.now_ns();
        }, 8, &h, "all");
        s.create_thread([&] {
            s.release_semaphore(sem2, 1, 0, nullptr);
            CHECK(s.signal_state(sem1) == 1);  // not taken: the event is still missing
            CHECK(s.signal_state(sem2) == 1);
            s.consume(ms(2));
            s.set_event(ev, 0, nullptr);       // now all three are signalled: taken together
            CHECK(s.signal_state(sem1) == 0);
            CHECK(s.signal_state(sem2) == 0);
            CHECK(s.signal_state(ev) == 0);
        }, 4, &h, "setter");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(st == NGB_STATUS_WAIT_0);
        CHECK(when == ms(2));

        Scheduler s2(cfg(b));
        ngb_handle e2;
        s2.create_event(true, false, &e2);
        ngb_status dup = 0;
        s2.create_thread([&] { ngb_handle hs[2] = {e2, e2}; dup = s2.wait_multiple(hs, 2, true, false, nullptr); }, 8, &h);
        CHECK(s2.run() == RunResult::AllExited);
        CHECK(dup == static_cast<ngb_status>(0xC0000030));  // STATUS_INVALID_PARAMETER_MIX
    }
}

TEST(wait_all_with_timeout_takes_nothing) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle sem, ev, h;
        s.create_semaphore(1, 1, &sem);
        s.create_event(false, false, &ev);
        ngb_status st = -1;
        int64_t when = -1;
        s.create_thread([&] {
            ngb_handle hs[2] = {sem, ev};
            const int64_t to = -50'000;  // 5 ms relative
            st = s.wait_multiple(hs, 2, true, false, &to);
            when = s.now_ns();
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(st == NGB_STATUS_TIMEOUT);
        CHECK(when == ms(5));
        CHECK(s.signal_state(sem) == 1);
    }
}

TEST(timeouts_relative_absolute_and_zero) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle ev, h;
        s.create_event(false, false, &ev);
        int64_t t1 = -1, t2 = -1;
        ngb_status a = -1, c = -1, d = -1;
        s.create_thread([&] {
            const int64_t rel = -30'000;  // 3 ms
            a = s.wait(ev, false, &rel);
            t1 = s.now_ns();
            const int64_t abs = 100'000;  // absolute 10 ms
            c = s.wait(ev, false, &abs);
            t2 = s.now_ns();
            const int64_t zero = 0;
            d = s.wait(ev, false, &zero);
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(a == NGB_STATUS_TIMEOUT && t1 == ms(3));
        CHECK(c == NGB_STATUS_TIMEOUT && t2 == ms(10));
        CHECK(d == NGB_STATUS_TIMEOUT);
    }
}

TEST(timers_one_shot_periodic_sync_cancel_and_dpc) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle one, per, h;
        s.create_timer(true, &one);
        s.create_timer(false, &per);
        struct Ctx { int dpcs = 0; } ctx;
        int ticks = 0;
        int64_t one_at = -1;
        s.create_thread([&] {
            int was = -1;
            s.set_timer(one, -20'000, 0, nullptr, nullptr, &was);  // 2 ms
            CHECK(was == 0);
            s.wait(one, false, nullptr);
            one_at = s.now_ns();
            CHECK(s.signal_state(one) == 1);                         // notification timer stays signalled
            CHECK(s.wait_ns(one, 0) == NGB_STATUS_WAIT_0);
            s.set_timer(per, -166'667, 17, [](void* p) { ++static_cast<Ctx*>(p)->dpcs; }, &ctx, &was);
            for (int i = 0; i < 10; ++i) { s.wait(per, false, nullptr); ++ticks; }
            s.cancel_timer(per, &was);
            CHECK(was == 1);
            CHECK(s.wait_ns(per, ms(100)) == NGB_STATUS_TIMEOUT);    // cancelled: never fires again
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(one_at == ms(2));
        CHECK(ticks == 10);
        CHECK(ctx.dpcs == 10);
        CHECK(s.stats().timers_fired == 11);
        CHECK(s.stats().max_timer_lateness_ns == 0);
    }
}

TEST(periodic_vblank_counts_sixty_per_second) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle t, h;
        s.create_timer(false, &t);
        int n = 0;
        int64_t end = 0;
        s.set_timer_ns(t, 16'666'667, 16'666'667, nullptr, nullptr);
        s.create_thread([&] {
            while (s.now_ns() < 1'000'000'000) { s.consume(ms(3)); s.wait(t, false, nullptr); ++n; }
            end = s.now_ns();
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(n == 60);
        CHECK(end == 60 * 16'666'667);  // no drift: each period re-armed at its exact expiry
    }
}

TEST(delay_execution) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle h;
        int64_t t1 = -1, t2 = -1;
        ngb_status st = -1;
        s.create_thread([&] {
            st = s.delay(false, -15'000);  // 1.5 ms
            t1 = s.now_ns();
            s.delay(false, 50'000);        // absolute 5 ms
            t2 = s.now_ns();
            CHECK(s.delay(false, 10) == NGB_STATUS_SUCCESS);  // absolute time in the past: returns at once
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(st == NGB_STATUS_SUCCESS);
        CHECK(t1 == us(1500));
        CHECK(t2 == ms(5));
    }
}

// spin_wait (busy-wait pause): alone, it sleeps to the next timer deadline in one hop; with another thread ready it
// waits at most max_ns; a delivered interrupt or DPC wakes it early; with no timer at all it is a max_ns delay.
TEST(spin_wait_blocks_until_the_next_event) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle t, h;
        s.create_timer(false, &t);
        s.set_timer_ns(t, ms(5), 0, nullptr, nullptr);
        int64_t alone = -1, busy = -1, irq = -1;
        s.connect_interrupt(4, [](void*, uint32_t) {}, nullptr);
        s.create_thread([&] {
            CHECK(s.spin_wait(us(100)) == NGB_STATUS_SUCCESS);
            alone = s.now_ns();  // the timer at 5 ms, not 100 us
            ngb_handle o;
            bool ran = false;
            s.create_thread([&] { ran = true; s.consume(ms(1)); }, 4, &o, "worker");
            s.spin_wait(us(100));  // the worker is ready: 100 us at most
            busy = s.now_ns();
            CHECK(ran);
            s.post_interrupt(4);   // pending before the wait: delivered at the next service pass, which wakes us
            const int64_t t0 = s.now_ns();
            s.spin_wait(ms(50));
            irq = s.now_ns() - t0;
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(alone == ms(5));
        CHECK(busy == ms(5) + us(100));
        CHECK(irq < ms(1));
        CHECK(s.stats().spin_waits == 3);
        CHECK(s.stats().spin_wakes >= 1);
    }
}

TEST(spin_wait_without_timers_is_a_bounded_delay) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle h;
        int64_t t1 = -1;
        s.create_thread([&] { s.spin_wait(us(100)); t1 = s.now_ns(); }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(t1 == us(100));
    }
}

TEST(user_apc_needs_an_alertable_wait) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle ev, hw, h;
        s.create_event(false, false, &ev);
        Log log;
        ngb_status st1 = -1, st2 = -1, st3 = -1;
        s.create_thread([&] {
            st1 = s.wait_ns(ev, ms(2));                          // not alertable: the APC stays queued
            const int64_t to = -100'000;
            st2 = s.wait(ev, true, &to);                         // alertable: APC delivered at once
            st3 = s.delay(true, -100'000);                       // alerted while delaying
            log.add("W-end");
        }, 8, &hw, "W");
        s.create_thread([&] {
            s.queue_apc(hw, [](void* p, void*, void*) { static_cast<Log*>(p)->add("apc"); }, &log, nullptr, nullptr, true);
            log.add("queued");
            s.sleep_ns(ms(3));
            s.alert_thread(hw);
        }, 4, &h, "Q");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(st1 == NGB_STATUS_TIMEOUT);
        CHECK(st2 == NGB_STATUS_USER_APC);
        CHECK(st3 == NGB_STATUS_ALERTED);
        CHECK(log.str() == "queued apc W-end");
    }
}

TEST(kernel_apc_runs_when_the_thread_runs) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle hw, h;
        Log log;
        s.create_thread([&] { log.add("W1"); s.sleep_ns(ms(1)); log.add("W2"); }, 8, &hw, "W");
        s.create_thread([&] {
            s.queue_apc(hw, [](void* p, void*, void*) { static_cast<Log*>(p)->add("kapc"); }, &log, nullptr, nullptr, false);
            log.add("Q");
        }, 4, &h, "Q");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "W1 Q kapc W2");
    }
}

TEST(thread_object_is_a_join) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle hw, h;
        int64_t joined = -1;
        s.create_thread([&] { s.consume(ms(7)); }, 4, &hw, "worker");
        s.create_thread([&] {
            CHECK(s.wait(hw, false, nullptr) == NGB_STATUS_WAIT_0);
            joined = s.now_ns();
            CHECK(s.wait(hw, false, nullptr) == NGB_STATUS_WAIT_0);  // stays signalled
        }, 8, &h, "joiner");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(joined == ms(7));
        CHECK(s.signal_state(hw) == 1);
    }
}

TEST(critical_section_recursion_and_handoff) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_sched_critical_section cs;
        s.cs_init(&cs);
        ngb_handle h;
        Log log;
        s.create_thread([&] {
            s.cs_enter(&cs);
            s.cs_enter(&cs);
            CHECK(cs.recursion_count == 2 && cs.lock_count == 1);
            s.sleep_ns(ms(1));  // H contends while we hold it
            s.cs_leave(&cs);
            log.add("L-inner");
            s.cs_leave(&cs);    // hands over to H, which preempts us here
            log.add("L-out");
        }, 4, &h, "L");
        s.create_thread([&] {
            s.sleep_ns(us(500));
            CHECK(!s.cs_try_enter(&cs));
            s.cs_enter(&cs);
            log.add("H-in");
            CHECK(cs.owner == s.current_thread());
            s.cs_leave(&cs);
        }, 12, &h, "H");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "L-inner H-in L-out");
        CHECK(cs.lock_count == -1 && cs.owner == 0);
        s.cs_delete(&cs);
    }
}

TEST(signal_and_wait_has_no_preemption_window) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle a, bev, h;
        s.create_event(false, false, &a);
        s.create_event(false, false, &bev);
        Log log;
        s.create_thread([&] { s.wait(a, false, nullptr); log.add("H"); s.set_event(bev, 0, nullptr); }, 12, &h, "H");
        s.create_thread([&] {
            CHECK(s.signal_and_wait(a, bev, false, nullptr) == NGB_STATUS_WAIT_0);
            log.add("L");
        }, 4, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(log.str() == "H L");
    }
}

TEST(dpc_and_isr_ready_threads_asynchronously) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle ev, h;
        s.create_event(false, false, &ev);
        struct Ctx { Scheduler* s; ngb_handle ev; int isr = 0; } ctx{&s, ev};
        s.connect_interrupt(3, [](void* p, uint32_t v) {
            auto* c = static_cast<Ctx*>(p);
            c->isr += static_cast<int>(v);
            c->s->queue_dpc([](void* q) { auto* cc = static_cast<Ctx*>(q); cc->s->set_event(cc->ev, 0, nullptr); }, c);
        }, &ctx);
        int64_t woke = -1;
        s.create_thread([&] { s.wait(ev, false, nullptr); woke = s.now_ns(); }, 12, &h, "H");
        s.create_thread([&] {
            s.consume(ms(1));
            s.raise_interrupt(3);  // from a guest thread here; any host thread may do it
            for (int i = 0; i < 1000; ++i) ngb_sched_checkpoint();
        }, 4, &h, "L");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(ctx.isr == 3);
        CHECK(woke >= ms(1) && woke <= ms(1) + 64 * 100);
        CHECK(count_switches(s, Reason::PreemptAsync) == 1);
        CHECK(s.stats().dpcs == 1 && s.stats().isrs == 1);
    }
}

TEST(posted_interrupt_runs_at_the_next_service_point_not_inside_the_post) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle h;
        struct Ctx { int isr = 0, again = 0; Scheduler* s; } ctx;
        ctx.s = &s;
        s.connect_interrupt(7, [](void* p, uint32_t) {
            auto* c = static_cast<Ctx*>(p);
            ++c->isr;
            if (c->again-- > 0) c->s->post_interrupt(7);  // still asserted: delivered again in the same pass
        }, &ctx);
        int seen_inside = -1, seen_after = -1, polls = 0;
        s.create_thread([&] {
            s.post_interrupt(7);
            seen_inside = ctx.isr;  // a post never runs the ISR itself
            while (ctx.isr == 0 && polls < 1000) { ngb_sched_checkpoint(); ++polls; }
            seen_after = ctx.isr;
            ctx.again = 2;
            s.post_interrupt(7);
            s.yield();  // a kernel entry is a service point
        }, 8, &h, "T");
        CHECK(s.run() == RunResult::AllExited);
        CHECK(seen_inside == 0 && seen_after == 1);
        CHECK(polls <= 64);  // within one poll interval
        CHECK(ctx.isr == 4 && s.stats().isrs == 4);
        s.post_interrupt(64);  // out of range: ignored
    }
}

TEST(interrupt_from_another_host_thread_wakes_idle_dispatcher) {
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.clock = ClockMode::Host;
        Scheduler s(c);
        ngb_handle ev, h;
        s.create_event(false, false, &ev);
        struct Ctx { Scheduler* s; ngb_handle ev; } ctx{&s, ev};
        s.connect_interrupt(5, [](void* p, uint32_t) {
            auto* cc = static_cast<Ctx*>(p);
            cc->s->set_event(cc->ev, 0, nullptr);
        }, &ctx);
        std::atomic<bool> waiting{false};
        bool woke = false;
        s.create_thread([&] { waiting = true; woke = s.wait_ns(ev, ms(1500)) == NGB_STATUS_WAIT_0; }, 8, &h);
        std::thread irq([&] {
            while (!waiting.load()) std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            s.raise_interrupt(5);
        });
        const RunResult rr = s.run();
        irq.join();
        CHECK(rr == RunResult::AllExited);
        CHECK(woke);
    }
}

TEST(deadlock_is_detected_and_reported) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle m1, m2, h;
        s.create_mutant(false, &m1);
        s.create_mutant(false, &m2);
        s.create_thread([&] { s.wait(m1, false, nullptr); s.sleep_ns(ms(1)); s.wait(m2, false, nullptr); }, 8, &h, "A");
        s.create_thread([&] { s.wait(m2, false, nullptr); s.sleep_ns(ms(1)); s.wait(m1, false, nullptr); }, 8, &h, "B");
        CHECK(s.run() == RunResult::Deadlock);
        const std::string rep = s.deadlock_report();
        CHECK(rep.find("thread 1 prio 8 waiting wait-any [mutant owned by 2]") != std::string::npos);
        CHECK(rep.find("thread 2 prio 8 waiting wait-any [mutant owned by 1]") != std::string::npos);
    }  // destructor unwinds both blocked threads
}

TEST(time_limit_stops_and_shutdown_unwinds) {
    FOR_EACH_BACKEND(b) {
        int dtors = 0;
        {
            Config c = cfg(b);
            c.time_limit_ns = ms(30);
            Scheduler s(c);
            struct Guard { int* n; ~Guard() { ++*n; } };
            ngb_handle h, ev;
            s.create_event(false, false, &ev);
            s.create_thread([&] { Guard g{&dtors}; for (;;) s.consume(ms(1)); }, 8, &h, "spin");
            s.create_thread([&] { Guard g{&dtors}; s.wait(ev, false, nullptr); }, 9, &h, "blocked");
            s.create_thread([&] { Guard g{&dtors}; }, 7, &h, "never-started", NGB_THREAD_CREATE_SUSPENDED);
            CHECK(s.run() == RunResult::TimeLimit);
            CHECK(s.now_ns() == ms(30));
        }
        CHECK(dtors == 2);  // the never-started thread had no frame to unwind
    }
}

TEST(error_codes) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        ngb_handle ev, sem, h;
        s.create_event(false, false, &ev);
        s.create_semaphore(0, 1, &sem);
        CHECK(s.set_event(sem, 0, nullptr) == NGB_STATUS_OBJECT_TYPE_MISMATCH);
        CHECK(s.set_event(0, 0, nullptr) == NGB_STATUS_INVALID_HANDLE);
        CHECK(s.set_event(ev ^ 0x10000u, 0, nullptr) == NGB_STATUS_INVALID_HANDLE);  // stale generation
        CHECK(s.wait(ev, false, nullptr) == NGB_STATUS_INVALID_STATE);               // not on a guest thread
        CHECK(s.create_thread([] {}, 32, &h) == NGB_STATUS_INVALID_PARAMETER);
        CHECK(s.close(ev) == NGB_STATUS_SUCCESS);
        CHECK(s.close(ev) == NGB_STATUS_INVALID_HANDLE);
        ngb_status in_dpc = 0;
        s.create_thread([&] {
            s.queue_dpc([&] { in_dpc = s.wait_ns(sem, 0); });
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(in_dpc == NGB_STATUS_INVALID_STATE);
    }
}

TEST(c_api_round_trip) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        struct Ctx { ngb_handle ev = 0; int got = 0; uint64_t tsc = 0; uint32_t ticks = 0; } c;
        ngb_handle h;
        s.create_thread([&] {
            CHECK(ngb_sched_create_event(0, 0, &c.ev) == NGB_STATUS_SUCCESS);
            ngb_handle t;
            CHECK(ngb_sched_create_thread([](void* p) {
                auto* cc = static_cast<Ctx*>(p);
                const int64_t to = -10'000;
                if (ngb_sched_wait(cc->ev, 0, &to) == NGB_STATUS_WAIT_0) cc->got = 1;
            }, &c, 9, 0, 0, &t) == NGB_STATUS_SUCCESS);
            ngb_sched_consume(ms(2));
            c.tsc = ngb_sched_rdtsc();
            c.ticks = ngb_sched_tick_count();
            ngb_sched_set_event(c.ev, 0, nullptr);
            CHECK(ngb_sched_get_priority(ngb_sched_current_thread()) == 8);
            ngb_sched_close(t);
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(c.got == 0);  // the waiter timed out at 1 ms, before the set at 2 ms
        CHECK(c.ticks == 2);
        CHECK(c.tsc == 1'466'666ull);  // 2 ms at 733.333 MHz
        CHECK(ngb_sched_priority_from_xapi(0) == 8 && ngb_sched_priority_from_xapi(2) == 10);
        CHECK(ngb_sched_priority_from_xapi(-15) == 1 && ngb_sched_priority_from_xapi(15) == 15);
    }
}
