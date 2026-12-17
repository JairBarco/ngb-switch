// SPDX-License-Identifier: GPL-3.0-or-later
// ADR 0033 (PERF-10): a device that runs on its own host thread (the async NV2A pusher). While it is busy, an idle
// dispatcher, or a spin_wait() that would sleep to the next timer, waits for it in host time instead of jumping the
// simulated clock; device progress wakes a spin waiter; a device that never progresses is given up after a budget.
//
// Status: SKELETON. The bodies use the Config fields of ADR 0033 section "Interfaces" (device_busy, device_wait,
// device_user, device_wait_budget_ns) and Stats::device_waits / device_wait_timeouts. Until scheduler.hpp defines
// NGB_SCHED_HAS_DEVICE_WAIT each test reports "PENDING(PERF-10)" and passes. The implementer keeps the names and
// makes them pass on both fiber backends, under ASan+UBSan (`make -C src/sched test`) and TSan (`make -C src/sched tsan`).
#define NGB_TEST_NAME "test_sched_device_wait"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "sched_test.hpp"

using namespace schedtest;

#ifndef NGB_SCHED_HAS_DEVICE_WAIT

#define PENDING(name) \
    TEST(name) { std::printf("  PENDING(PERF-10) %s: ADR 0033 not implemented yet\n", #name); }
PENDING(spin_wait_does_not_jump_the_clock_while_a_device_is_busy)
PENDING(idle_dispatcher_waits_for_a_busy_device)
PENDING(idle_device_hook_changes_nothing)
PENDING(device_that_never_progresses_is_given_up)
PENDING(raised_irql_spin_waits_for_the_device)

#else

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

#endif  // NGB_SCHED_HAS_DEVICE_WAIT
