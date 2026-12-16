// SPDX-License-Identifier: GPL-3.0-or-later
// ServiceTick (src/glue/service_tick.hpp, OVERLAY_MENU.md follow-up F1): the periodic host service point on the
// scheduler's clock, and the overlay's PauseGate parked at it. Synthetic guest threads only; no game data.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <thread>
#include <vector>

#include "../../src/overlay/pause.hpp"
#include "../platform/check.hpp"
#include "scheduler.hpp"
#include "service_tick.hpp"

using ngb::sched::BackendKind;
using ngb::sched::Config;
using ngb::sched::RunResult;
using ngb::sched::Scheduler;

namespace {

// NGB_SCHED_BACKENDS ("asm", "threads") narrows the set, as in glue_test.hpp (the TSan job runs threads only).
std::vector<BackendKind> backends() {
    std::vector<BackendKind> out;
    const char* env = std::getenv("NGB_SCHED_BACKENDS");
    for (BackendKind k : {BackendKind::Asm, BackendKind::Threads}) {
        if (!ngb::sched::backend_available(k)) continue;
        if (env && !std::strstr(env, ngb::sched::to_string(k))) continue;
        out.push_back(k);
    }
    return out;
}

Config cfg(BackendKind b) {
    Config c;
    c.backend = b;
    c.clock = ngb::sched::ClockMode::Simulated;
    return c;
}

constexpr int64_t kPeriod = 16'666'667;

struct Probe {
    Scheduler* s = nullptr;
    std::vector<int64_t> at;  // guest clock at each tick
    int sleep_on = -1;        // tick index that blocks the host for a while
};

void on_tick(void* u) {
    Probe* p = static_cast<Probe*>(u);
    if (static_cast<int>(p->at.size()) == p->sleep_on) std::this_thread::sleep_for(std::chrono::milliseconds(40));
    p->at.push_back(p->s->now_ns());
}

// A guest thread that sleeps in 1 ms steps for `ms` of guest time.
void sleeper(Scheduler& s, int ms) {
    for (int i = 0; i < ms; ++i) s.sleep_ns(1'000'000);
}

}  // namespace

TEST(ticks_follow_the_guest_clock_and_ignore_host_time) {
    for (BackendKind b : backends()) {
        Scheduler s(cfg(b));
        Probe p;
        p.s = &s;
        p.sleep_on = 2;  // host time spent inside the callback must not reach the guest clock
        ngb::glue::ServiceTick tick(s, kPeriod, &on_tick, &p);
        CHECK(tick.start());
        ngb_handle h = 0;
        CHECK(s.create_thread([&] { sleeper(s, 100); }, 8, &h) == NGB_STATUS_SUCCESS);
        CHECK(s.run() == RunResult::AllExited);
        tick.stop();
        CHECK(p.at.size() >= 5u);
        bool even = true;
        for (size_t i = 1; i < p.at.size(); ++i) even = even && p.at[i] - p.at[i - 1] == kPeriod;
        CHECK(even);
        CHECK(tick.ticks() == p.at.size());
        CHECK(!tick.running());
    }
}

TEST(pause_gate_parks_the_guest_at_the_tick) {
    for (BackendKind b : backends()) {
        Scheduler s(cfg(b));
        ngb::overlay::PauseGate gate;
        ngb::glue::ServiceTick tick(
            s, kPeriod, [](void* g) { static_cast<ngb::overlay::PauseGate*>(g)->service_point(); }, &gate);
        CHECK(tick.start());
        std::atomic<int64_t> progress{0};
        ngb_handle h = 0;
        CHECK(s.create_thread(
                  [&] {
                      for (int i = 0; i < 200; ++i) {
                          s.sleep_ns(1'000'000);
                          progress.store(s.now_ns());
                      }
                  },
                  8, &h) == NGB_STATUS_SUCCESS);
        gate.set_paused(true);  // requested before the run: the first tick parks
        std::thread host([&] { s.run(); });
        const bool parked = gate.wait_parked(2000);
        CHECK(parked);
        const int64_t frozen = progress.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(progress.load() == frozen);   // no guest progress while parked
        CHECK(frozen < kPeriod + 1'000'000);  // stopped at the first tick
        gate.set_paused(false);
        host.join();
        CHECK(progress.load() >= 200'000'000);  // resumed and finished
        CHECK(gate.parks() == 1u);
        CHECK(!gate.parked());
        tick.stop();
    }
}
