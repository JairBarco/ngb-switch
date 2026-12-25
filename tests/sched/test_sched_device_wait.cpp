// SPDX-License-Identifier: GPL-3.0-or-later
// ADR 0033 (PERF-10): a device that runs on its own host thread (the async NV2A pusher). While it is busy, an idle
// dispatcher, or a spin_wait() that would sleep to the next timer, waits for it in host time instead of jumping the
// simulated clock; device progress wakes a spin waiter; a device that never progresses is given up after a budget.
//
// The tests use the Config fields device_busy, device_wait, device_user, device_wait_budget_ns and Stats::device_waits /
// device_wait_timeouts; they run on both fiber backends, under ASan+UBSan (`make -C src/sched test`) and TSan
// (`make -C src/sched tsan`).
#define NGB_TEST_NAME "test_sched_device_wait"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "sched_test.hpp"

using namespace schedtest;


namespace {
// A fake device on its own host thread: busy until `release` is set, then done (one unit of progress).
struct FakeDevice {
    std::atomic<bool> busy{true}, done{false};
    std::atomic<uint64_t> waits{0};
    static bool is_busy(void* u) { return static_cast<FakeDevice*>(u)->busy.load(std::memory_order_acquire); }
    static void wait(void* u, int64_t max_wall_ns) {
        auto* d = static_cast<FakeDevice*>(u);
        d->waits.fetch_add(1, std::memory_order_relaxed);
        const auto end = std::chrono::steady_clock::now() + std::chrono::nanoseconds(max_wall_ns);
        while (d->busy.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
};
Config device_cfg(BackendKind b, FakeDevice& d) {
    Config c = cfg(b);
    c.device_busy = &FakeDevice::is_busy;
    c.device_wait = &FakeDevice::wait;
    c.device_user = &d;
    return c;
}
}  // namespace

TEST(spin_wait_does_not_jump_the_clock_while_a_device_is_busy) {
    // The guest polls a device result with spin_wait. A vblank-like timer is due at 16.7 ms. Today spin_wait sleeps
    // straight to it; with a busy device the guest must see the result at (almost) the same guest time instead.
    FOR_EACH_BACKEND(b) {
        FakeDevice d;
        Scheduler s(device_cfg(b, d));
        ngb_handle t, h;
        s.create_timer(false, &t);
        s.set_timer_ns(t, 16'666'667, 16'666'667, nullptr, nullptr);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            d.done.store(true, std::memory_order_release);
            d.busy.store(false, std::memory_order_release);
        });
        int64_t seen_at = -1;
        s.create_thread([&] {
            while (!d.done.load(std::memory_order_acquire)) s.spin_wait(us(100));
            seen_at = s.now_ns();
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        CHECK(seen_at >= 0 && seen_at < 16'666'667);
        CHECK(d.waits.load() > 0 && s.stats().device_waits > 0);
    }
}

TEST(idle_dispatcher_waits_for_a_busy_device) {
    // The only guest thread blocks on an event (1 s timeout) that the device's ISR sets. The device finishes after
    // ~20 ms of wall time and raises its line from its own thread. The idle dispatcher must wait for it instead of
    // jumping the clock to the 1 s timeout: the thread wakes by the event, at (almost) the guest time it blocked.
    FOR_EACH_BACKEND(b) {
        FakeDevice d;
        Scheduler s(device_cfg(b, d));
        struct Ctx { Scheduler* s; ngb_handle ev; } c{&s, 0};
        ngb_handle h;
        s.create_event(true, false, &c.ev);
        s.connect_interrupt(5, [](void* ctx, uint32_t) {
            auto* cc = static_cast<Ctx*>(ctx);
            cc->s->set_event(cc->ev, 0, nullptr);
        }, &c);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            s.post_interrupt(5);  // the device's line first (SchedAdapter::set_line from the pusher thread) ...
            d.busy.store(false, std::memory_order_release);  // ... then quiescent
        });
        ngb_status st = -1;
        int64_t woke = -1;
        s.create_thread([&] {
            st = s.wait_ns(c.ev, ms(1000));
            woke = s.now_ns();
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        CHECK(st == NGB_STATUS_WAIT_0);
        CHECK(woke < ms(1));
        CHECK(d.waits.load() > 0);
        CHECK(s.stats().device_wait_timeouts == 0);
    }
}

TEST(idle_device_hook_changes_nothing) {
    // A hook that is never busy must leave a deterministic run bit-identical (deterministic mode never waits).
    FOR_EACH_BACKEND(b) {
        auto run = [&](bool hook) {
            FakeDevice d;
            d.busy.store(false);
            Scheduler s(hook ? device_cfg(b, d) : cfg(b));
            ngb_handle t, h;
            s.create_timer(false, &t);
            s.set_timer_ns(t, ms(5), ms(5), nullptr, nullptr);
            std::vector<int64_t> times;
            s.create_thread([&] {
                for (int i = 0; i < 20; ++i) {
                    s.spin_wait(us(300));
                    times.push_back(s.now_ns());
                }
            }, 8, &h);
            CHECK(s.run() == RunResult::AllExited);
            return times;
        };
        CHECK(run(false) == run(true));
    }
}

TEST(hold_cap_moves_the_clock_past_a_device_that_keeps_progressing) {
    // rc11c (device_hold_ns): a device that is busy but keeps making progress (a pusher draining frame after frame
    // behind a slow GPU) never trips device_wait_budget_ns. An idle guest sleeping 10 ms per frame then waits for
    // the whole busy period per sleep. With the cap, each sleep ends after about the cap in wall time.
    FOR_EACH_BACKEND(b) {
        auto run = [&](int64_t hold_ns, int64_t* end, uint64_t* releases) {
            FakeDevice d;
            Config c = device_cfg(b, d);
            c.device_progress = [](void* u) { return static_cast<FakeDevice*>(u)->waits.load(); };   // progresses on every wait
            c.device_hold_ns = hold_ns;
            Scheduler s(c);
            std::thread dev([&] {   // busy for 150 ms of wall time, then idle
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                d.busy.store(false, std::memory_order_release);
            });
            ngb_handle h;
            s.create_thread([&] {
                for (int i = 0; i < 3; ++i) s.sleep_ns(ms(10));
                *end = s.now_ns();
            }, 8, &h);
            const auto t0 = std::chrono::steady_clock::now();
            CHECK(s.run() == RunResult::AllExited);
            const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            dev.join();
            *releases = s.stats().device_hold_releases;
            CHECK(s.stats().device_wait_timeouts == 0);
            return wall;
        };
        int64_t end_off = -1, end_on = -1;
        uint64_t rel_off = 0, rel_on = 0;
        const auto wall_off = run(-1, &end_off, &rel_off);
        const auto wall_on = run(ms(5), &end_on, &rel_on);
        CHECK(end_off == ms(30) && end_on == ms(30));   // the guest sees the same guest times either way
        CHECK(wall_off >= 140);                          // off: the first sleep waits out the whole busy period
        CHECK(wall_on < 120);                            // on: about 5 ms of wall per sleep
        CHECK(rel_off == 0 && rel_on >= 3);
    }
}

TEST(live_clock_reports_the_wall_time_guest_time_stood_still_behind_a_device) {
    // RC12 GUEST_CLOCK: the cross-thread copy (live_clock) matches Stats, and device_wait_ns is the wall time the idle
    // dispatcher spent in device_wait() while guest time stood still (here the whole 120 ms busy period).
    FOR_EACH_BACKEND(b) {
        FakeDevice d;
        Config c = device_cfg(b, d);
        c.device_progress = [](void* u) { return static_cast<FakeDevice*>(u)->waits.load(); };
        Scheduler s(c);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            d.busy.store(false, std::memory_order_release);
        });
        std::atomic<int64_t> seen_wait{0};
        std::thread reader([&] {   // a concurrent reader, as the presenter's diag block (TSan: no race)
            for (int i = 0; i < 50; ++i) {
                seen_wait.store(s.live_clock().device_wait_ns, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
        ngb_handle h;
        s.create_thread([&] { s.sleep_ns(ms(10)); }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        reader.join();
        const Scheduler::LiveClock l = s.live_clock();
        CHECK(l.device_waits == s.stats().device_waits && l.device_waits > 0);
        CHECK(l.idle_ns == s.stats().idle_ns && l.idle_ns == ms(10));
        CHECK(l.device_wait_ns >= ms(100));
        CHECK(l.device_wait_timeouts == 0 && l.device_hold_releases == 0);
        CHECK(seen_wait.load() <= l.device_wait_ns);
    }
}

TEST(negative_budget_waits_for_the_device_on_progress_alone) {
    // RC12 deterministic captures: device_wait_budget_ns < 0 never gives up on the wall clock. A device that makes no
    // progress for longer than a (short) budget is waited for, so guest time does not depend on how long the host took;
    // with the budget the same run gives up and the clock moves on (the rc12 lane T divergence on a loaded host).
    FOR_EACH_BACKEND(b) {
        auto run = [&](int64_t budget, uint64_t* timeouts, uint64_t* sleeps_seen) {
            FakeDevice d;
            Config c = device_cfg(b, d);
            c.device_wait_budget_ns = budget;
            Scheduler s(c);
            std::thread dev([&] {   // busy for 120 ms of wall time with no progress (host starved the pusher), then idle
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                d.busy.store(false, std::memory_order_release);
            });
            ngb_handle h;
            uint64_t wakes = 0;
            s.create_thread([&] {
                for (int i = 0; i < 3; ++i) {
                    s.sleep_ns(ms(10));
                    ++wakes;
                }
            }, 8, &h);
            CHECK(s.run() == RunResult::AllExited);
            dev.join();
            *timeouts = s.stats().device_wait_timeouts;
            *sleeps_seen = wakes;
            return s.now_ns();
        };
        uint64_t t_budget = 0, t_none = 0, w1 = 0, w2 = 0;
        run(ms(20), &t_budget, &w1);
        const int64_t end = run(-1, &t_none, &w2);
        CHECK(t_budget >= 1);   // the wall-clock budget fired while the device was busy
        CHECK(t_none == 0);     // progress only: never
        CHECK(end == ms(30) && w2 == 3);
    }
}

TEST(device_that_never_progresses_is_given_up) {
    // A hung device (busy forever, no progress) must not hang the guest: after device_wait_budget_ns of wall time
    // without progress the dispatcher treats it as idle, counts a timeout, and the clock moves on.
    FOR_EACH_BACKEND(b) {
        FakeDevice d;
        Config c = device_cfg(b, d);
        c.device_wait_budget_ns = 50'000'000;  // 50 ms wall
        Scheduler s(c);
        ngb_handle h;
        int64_t end = -1;
        s.create_thread([&] {
            s.sleep_ns(ms(10));
            end = s.now_ns();
        }, 8, &h);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(s.run() == RunResult::AllExited);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CHECK(end == ms(10));
        CHECK(s.stats().device_wait_timeouts >= 1);
    }
}

TEST(raised_irql_spin_waits_for_the_device) {
    // spin_wait at DISPATCH_LEVEL busy-waits in place (spin_raised): with a busy device it waits in host time too.
    FOR_EACH_BACKEND(b) {
        FakeDevice d;
        Scheduler s(device_cfg(b, d));
        ngb_handle t, h;
        s.create_timer(false, &t);
        s.set_timer_ns(t, 16'666'667, 0, nullptr, nullptr);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            d.done.store(true, std::memory_order_release);
            d.busy.store(false, std::memory_order_release);
        });
        int64_t seen_at = -1;
        s.create_thread([&] {
            s.set_irql(Scheduler::kDispatchLevel);
            while (!d.done.load(std::memory_order_acquire)) s.spin_wait(us(100));
            seen_at = s.now_ns();
            s.set_irql(0);
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        CHECK(seen_at >= 0 && seen_at < 16'666'667);
    }
}


TEST(device_waits_are_split_by_kind) {
    // RC13 C2 (counters only): with a device_wait_kind hook every device wait's wall time lands in the kind the hook
    // reported when the wait started; the split sums to the waits' wall time. The device switches from kind 1 to kind
    // 2 halfway; out-of-range kinds count as 0. Without the hook nothing is split.
    FOR_EACH_BACKEND(b) {
        struct KindDevice : FakeDevice {
            std::atomic<int> kind{1};
            static int kind_of(void* u) { return static_cast<KindDevice*>(u)->kind.load(std::memory_order_relaxed); }
        } d;
        Config c = device_cfg(b, d);
        c.device_user = &d;
        c.device_wait_kind = &KindDevice::kind_of;
        Scheduler s(c);
        ngb_handle t, h;
        s.create_timer(false, &t);
        s.set_timer_ns(t, 16'666'667, 0, nullptr, nullptr);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            d.kind.store(2, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            d.kind.store(7, std::memory_order_relaxed);   // out of range: counted as kind 0
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            d.busy.store(false, std::memory_order_release);
        });
        s.create_thread([&] { s.wait_ns(t, ms(100)); }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        const Stats& st = s.stats();
        CHECK(st.device_waits > 0);
        int64_t sum = 0;
        for (int64_t v : st.device_wait_kind_ns) sum += v;
        CHECK(sum == s.live_clock().device_wait_ns);
        CHECK(st.device_wait_kind_ns[1] >= 5'000'000 && st.device_wait_kind_ns[2] >= 5'000'000);
        CHECK(st.device_wait_kind_ns[0] > 0 && st.device_wait_kind_ns[3] == 0);
        const Scheduler::LiveClock lc = s.live_clock();   // the console DEV_WAIT line reads these relaxed copies
        for (int k = 0; k < Config::kDeviceWaitKinds; ++k) CHECK(lc.device_wait_kind_ns[k] == st.device_wait_kind_ns[k]);
    }
    FOR_EACH_BACKEND(b) {   // no hook: the split stays empty
        FakeDevice d;
        Scheduler s(device_cfg(b, d));
        ngb_handle t, h;
        s.create_timer(false, &t);
        s.set_timer_ns(t, 16'666'667, 0, nullptr, nullptr);
        std::thread dev([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            d.busy.store(false, std::memory_order_release);
        });
        s.create_thread([&] { s.wait_ns(t, ms(100)); }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        dev.join();
        CHECK(s.stats().device_waits > 0);
        for (int64_t v : s.stats().device_wait_kind_ns) CHECK(v == 0);
    }
}
