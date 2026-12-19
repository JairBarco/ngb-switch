// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacing (ADR 0031) on a fake clock: swap-interval selection from the fps target, the PresentPacer state machine
// (hardware hold, software hold, late frames re-phase, mode changes), the jitter statistics, the work meter and the
// presenter's swap-interval plumbing on the NullBackend. Synthetic numbers only.
#define NGB_TEST_NAME "frame_pacing"
#include "../platform/check.hpp"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../../src/present/frame_pacing.hpp"
#include "../../src/present/presenter.hpp"

using namespace ngb::present;
using ngb::settings::FpsMode;

static bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

TEST(swap_interval_follows_the_fps_target) {
    CHECK(swap_interval_for(FpsMode::Fps60) == 1);
    CHECK(swap_interval_for(FpsMode::Present30) == 2);
    CHECK(swap_interval_for(FpsMode::TwoTick30) == 2);
    const PacingPlan p60 = plan_pacing(FpsMode::Fps60);
    CHECK(p60.target_fps == 60 && p60.swap_interval == 1 && p60.guest_hz == 60 && !p60.two_tick_requested);
    const PacingPlan p30 = plan_pacing(FpsMode::Present30);
    CHECK(p30.target_fps == 30 && p30.swap_interval == 2 && p30.guest_hz == 60 && !p30.two_tick_requested);
    CHECK(std::string(p30.label) == "30-lock");
    // "30_2tick" cannot be forced by this build: same 30 lock, guest still at 60, and the label says so.
    const PacingPlan p2t = plan_pacing(FpsMode::TwoTick30);
    CHECK(p2t.target_fps == 30 && p2t.swap_interval == 2 && p2t.guest_hz == 60 && p2t.two_tick_requested);
    CHECK(std::string(p2t.label).find("30 full speed (2-tick)") != std::string::npos);
}

TEST(settings_profiles_map_to_intervals) {
    // The fps target the presenter uses is the active profile's: docked and handheld can differ.
    ngb::settings::Settings s;
    s.docked.fps_mode = FpsMode::Fps60;
    s.handheld.fps_mode = FpsMode::Present30;
    const auto d = ngb::settings::resolve(s, ngb::settings::OperationMode::Docked);
    const auto h = ngb::settings::resolve(s, ngb::settings::OperationMode::Handheld);
    CHECK(swap_interval_for(d.profile.fps_mode) == 1);
    CHECK(swap_interval_for(h.profile.fps_mode) == 2);
}

TEST(hardware_hold_at_60_measures_an_exact_cadence) {
    PresentPacer p;
    CHECK(p.state() == PresentPacer::State::Idle);
    p.configure(1, true);
    std::int64_t t = 1'000'000'000;
    CHECK(p.wait_before_present(t) == 0);
    p.on_presented(t);   // first present: starts the cadence, not counted
    CHECK(p.state() == PresentPacer::State::Steady && p.stats().count() == 0);
    for (int i = 1; i <= 120; ++i) {
        CHECK(p.wait_before_present(t) == 0);   // the display holds the frame
        t += i % 3 == 0 ? 16'666'668 : 16'666'666;
        p.on_presented(t);
        CHECK(p.last_slot() == PresentPacer::Slot::OnTime && p.last_vblanks() == 1);
    }
    CHECK(p.stats().count() == 120);
    CHECK(near(p.stats().mean(), 16.666667, 1e-3));
    CHECK(p.stats().stddev() < 0.01);
    CHECK(p.stats().late() == 0 && p.stats().early() == 0);
    CHECK(p.stats().vblank_histogram()[1] == 120);
}

TEST(thirty_lock_holds_each_frame_two_vblanks) {
    PresentPacer p;
    p.configure(2, true);
    CHECK(p.cadence_ns() == 2 * kVblankNs);
    std::int64_t t = 0;
    p.on_presented(t);
    for (int i = 0; i < 60; ++i) {
        t += 2 * kVblankNs;
        p.on_presented(t);
        CHECK(p.last_slot() == PresentPacer::Slot::OnTime && p.last_vblanks() == 2);
    }
    CHECK(near(p.stats().mean(), 33.333334, 1e-3));
    CHECK(p.stats().stddev() < 1e-6);
    CHECK(p.stats().vblank_histogram()[2] == 60);
    // A frame that missed its vblank lands one vblank later: late, counted, never dropped, and the cadence re-phases.
    t += 3 * kVblankNs;
    p.on_presented(t);
    CHECK(p.last_slot() == PresentPacer::Slot::Late && p.last_vblanks() == 3);
    t += 2 * kVblankNs;
    p.on_presented(t);
    CHECK(p.last_slot() == PresentPacer::Slot::OnTime);
    CHECK(p.stats().late() == 1 && p.stats().vblank_histogram()[3] == 1);
    // A frame shown after one vblank at a 30 lock is early (the display did not hold it).
    t += kVblankNs;
    p.on_presented(t);
    CHECK(p.last_slot() == PresentPacer::Slot::Early && p.stats().early() == 1);
}

TEST(software_hold_never_presents_before_the_cadence) {
    // No hardware interval (a backend that cannot set it): the pacer holds frames itself. Fake clock; the "render"
    // takes 0..40 ms per frame; the loop sleeps what the pacer says.
    PresentPacer p;
    p.configure(2, false);
    std::int64_t t = 500'000'000;
    CHECK(p.wait_before_present(t) == 0);   // first frame: nothing to hold against
    p.on_presented(t);
    std::int64_t prev = t;
    std::uint32_t lcg = 12345;
    for (int i = 0; i < 300; ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        t += static_cast<std::int64_t>(lcg % 40'000'000u);   // composition / render time
        const std::int64_t w = p.wait_before_present(t);
        CHECK(w >= 0);
        t += w;
        CHECK(t - prev >= p.cadence_ns() - PresentPacer::kLatchMarginNs);   // never earlier than the cadence
        p.on_presented(t);
        prev = t;
    }
    CHECK(p.stats().early() == 0);
}

TEST(mode_change_rephases_without_counting_the_switch) {
    PresentPacer p;
    p.configure(1, true);
    std::int64_t t = 0;
    p.on_presented(t);
    t += kVblankNs;
    p.on_presented(t);
    CHECK(p.stats().count() == 1);
    p.configure(2, true);   // 60 -> 30 lock
    CHECK(p.state() == PresentPacer::State::Rephase);
    t += kVblankNs;          // the switch interval itself is not judged against either cadence
    p.on_presented(t);
    CHECK(p.state() == PresentPacer::State::Steady && p.stats().count() == 1 && p.last_slot() == PresentPacer::Slot::None);
    t += 2 * kVblankNs;
    p.on_presented(t);
    CHECK(p.last_slot() == PresentPacer::Slot::OnTime && p.stats().count() == 2);
}

TEST(frame_time_stats_report_jitter_and_p99) {
    FrameTimeStats s;
    for (int i = 0; i < 99; ++i) s.add(16.0, 16.67);
    s.add(50.0, 16.67);
    CHECK(s.count() == 100);
    CHECK(near(s.mean(), 16.34, 1e-9));
    // population sd of 99 x 16 and one 50: sqrt(99 * 0.34^2 + 33.66^2) / 10
    CHECK(near(s.stddev(), std::sqrt((99 * 0.34 * 0.34 + 33.66 * 33.66) / 100.0), 1e-9));
    CHECK(near(s.percentile(99), 16.0) && near(s.percentile(100), 50.0));
    CHECK(s.late() == 1 && s.max() == 50.0);
    CHECK(s.vblank_histogram()[1] == 99 && s.vblank_histogram()[3] == 1);
    s.reset();
    CHECK(s.count() == 0 && s.stddev() == 0 && s.percentile(99) == 0);
}

TEST(work_meter_keeps_cpu_and_gpu_apart) {
    WorkMeter m;
    // First frame: no previous CPU reading, so no CPU time yet; GPU from the busy fraction.
    WorkSample w = m.on_frame({1'000'000, 5'000'000, 2'000'000}, 0.5, 16.0);
    CHECK(w.cpu_ms < 0 && near(w.gpu_ms, 8.0));
    // Guest thread +9 ms, render +4 ms, presenter +1 ms: CPU is the busiest thread.
    w = m.on_frame({10'000'000, 9'000'000, 3'000'000}, 0.25, 16.0);
    CHECK(near(w.cpu_ms, 9.0) && near(w.gpu_ms, 4.0));
    // GPU unknown stays unknown (never 0: an unmeasured frame must not open the Enhanced gate).
    w = m.on_frame({11'000'000, 9'500'000, 3'100'000}, -1, 16.0);
    CHECK(near(w.cpu_ms, 1.0) && w.gpu_ms < 0);
    // One thread unreadable (render thread not started, SVC refused): it could be the busiest, so the CPU time is
    // "not measured" this frame and the next (no previous reading), never the other threads' smaller time.
    w = m.on_frame({12'000'000, -1, 3'200'000}, 0.5, 16.0);
    CHECK(w.cpu_ms < 0 && near(w.gpu_ms, 8.0));
    w = m.on_frame({13'000'000, 9'600'000, 3'300'000}, 0.5, 16.0);
    CHECK(w.cpu_ms < 0);
    // A counter that went backwards (handle reused) is not a reading either.
    w = m.on_frame({500, 9'700'000, 3'400'000}, 1.5, 10.0);
    CHECK(w.cpu_ms < 0 && near(w.gpu_ms, 10.0));
    w = m.on_frame({1'500, 9'800'000, 3'500'000}, 0.1, 10.0);
    CHECK(near(w.cpu_ms, 0.1));
}

TEST(presenter_sets_the_display_swap_interval) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    CHECK(p.set_swap_interval(2) && p.swap_interval_hw() && nb.swap_interval == 2);
    CHECK(p.set_swap_interval(1) && nb.swap_interval == 1);
    CHECK(p.set_swap_interval(0) && p.swap_interval() == 1);   // clamped: FIFO only
    nb.no_swap_interval = true;                                 // a display that cannot: the pacer holds in software
    CHECK(!p.set_swap_interval(2) && !p.swap_interval_hw() && p.swap_interval() == 2);
    CHECK(nb.events.back() == "interval 2 SOFT");
    PresentPacer pacer;
    pacer.configure(p.swap_interval(), p.swap_interval_hw());
    pacer.on_presented(0);
    CHECK(pacer.wait_before_present(kVblankNs) == 2 * kVblankNs - PresentPacer::kLatchMarginNs - kVblankNs);
}

TEST(vsync_lock_builds_a_frame_on_every_nth_vsync_and_waits_for_a_fresh_vsync_after_a_gap) {
    PresentPacer p;
    p.configure(1, true);
    p.set_vsync_locked(true);
    CHECK(p.vsync_locked());
    std::int64_t t = 0;
    for (int i = 0; i < 10; ++i) CHECK(p.on_vsync(t += kVblankNs));   // 60: every vsync
    p.configure(2, true);                                              // 30 lock: every second vsync
    int built = 0;
    for (int i = 0; i < 10; ++i) built += p.on_vsync(t += kVblankNs) ? 1 : 0;
    CHECK(built == 5);
    CHECK(p.on_vsync(t += kVblankNs));       // phase: vsync 10 of the new cadence
    CHECK(!p.on_vsync(t += kVblankNs));
    // The presenter was busy for three vsyncs (a slow frame). At a 30 lock the signal it sees is stale (not on a vsync), so
    // it does not start a frame there (that frame would queue behind the late one for good); the next real vsync restarts
    // the count and starts it, then every second one as before.
    t += 3 * kVblankNs;
    CHECK(!p.on_vsync(t));
    CHECK(p.on_vsync(t += kVblankNs));
    CHECK(!p.on_vsync(t += kVblankNs));
    CHECK(p.on_vsync(t += kVblankNs));
    // At 60 the stale wake starts the frame at once: it catches up, and nothing about the phase can be wrong.
    p.configure(1, true);
    CHECK(p.on_vsync(t += kVblankNs));
    t += 3 * kVblankNs;
    CHECK(p.on_vsync(t));
    CHECK(p.on_vsync(t += kVblankNs));
}

TEST(vsync_lock_turns_off_when_the_event_never_fires) {
    PresentPacer p;
    p.configure(2, true);
    p.set_vsync_locked(true);
    // Timeouts with a vsync in between: the count restarts, the lock stays.
    for (int i = 1; i < PresentPacer::kVsyncSilentLimit; ++i) CHECK(!p.on_vsync_timeout());
    p.on_vsync(0);
    for (int i = 1; i < PresentPacer::kVsyncSilentLimit; ++i) CHECK(!p.on_vsync_timeout());
    CHECK(p.vsync_locked());
    // The limit in a row: the lock turns off once (the presenter then blocks on the acquire, never on a dead event).
    CHECK(p.on_vsync_timeout());
    CHECK(!p.vsync_locked());
    CHECK(!p.on_vsync_timeout());
    // A new plan may lock again (the caller only does so when the event is still open).
    p.set_vsync_locked(true);
    CHECK(p.vsync_locked() && !p.on_vsync_timeout());
}

// rc6 pacing review: the phase lock (opt-in) steers each frame's slack before its vsync to the margin, from any start
// phase, in small steps, and reads "just missed the previous vsync" as late (wraps), not as very early.
TEST(phase_lock_converges_from_any_phase_and_treats_a_near_miss_as_late) {
    for (int interval : {1, 2}) {
        const std::int64_t cad = kVblankNs * interval;
        for (std::int64_t start : {0ll, 1'000'000ll, 7'000'000ll, 12'000'000ll, 16'000'000ll, 30'000'000ll}) {
            PhaseLock pl;
            pl.configure(cad, 8'000'000, 500'000);
            std::int64_t phase = start % cad;   // when a frame is ready, after the vsync grid's origin
            for (int k = 1; k <= 400; ++k) {
                const std::int64_t ready = k * cad + phase;
                const std::int64_t vsync = ((ready + cad - 1) / cad) * cad;   // the first vsync at or after it
                const std::int64_t n = pl.on_frame(ready, vsync);
                CHECK(n <= 500'000 && n >= -500'000);
                phase += n;   // the nudge moves the guest's vblank, hence the frame's ready time
            }
            const std::int64_t slack = ((cad - (phase % cad)) % cad + cad) % cad;
            CHECK(slack > 7'000'000 && slack < 9'000'000);
            CHECK(pl.locked());
        }
    }
    PhaseLock pl;
    pl.configure(kVblankNs, 8'000'000, 500'000);
    CHECK(pl.on_frame(0, 16'500'000) < 0);   // waited almost a whole vblank: it missed the one before, go earlier
    CHECK(pl.on_frame(0, 12'000'000) > 0);   // plenty of slack: go later (less latency)
    CHECK(pl.on_frame(0, 8'000'000) == 0);
}
