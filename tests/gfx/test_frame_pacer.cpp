// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacer tests: unit tests of the pacer and the selector, plus simulated-clock runs over synthetic traces
// asserting stability metrics. Thresholds follow ADR 0004's proposed gates (speed >= 0.98, <= 1 % off cadence).
// All results are from a model (pacer_sim.hpp), not from a console.
#include "../../src/gfx/frame_pacer.hpp"
#include "../../src/gfx/frame_stats.hpp"
#include "../../src/gfx/pacer_sim.hpp"
#include "../../src/gfx/rate_selector.hpp"
#include "test_util.hpp"

#include <cstdio>

using namespace ngb::gfx;

static const bool kVerbose = std::getenv("NGB_VERBOSE") != nullptr;
static void report(const char* name, const SimResult& r) {
    if (kVerbose) std::printf("  %-34s %s\n", name, summarize(r).c_str());
}

TEST(history_percentiles_and_counts) {
    FrameTimeHistory h(100);
    for (int i = 1; i <= 100; ++i) h.push(i);
    CHECK_NEAR(h.percentile(50), 50, 0);
    CHECK_NEAR(h.percentile(95), 95, 0);
    CHECK_NEAR(h.percentile(99), 99, 0);
    CHECK_NEAR(h.percentile(100), 100, 0);
    CHECK_NEAR(h.percentile(0), 1, 0);
    FrameStats s = h.stats();
    CHECK_EQ(s.count, 100u);
    CHECK_NEAR(s.mean, 50.5, 1e-9);
    CHECK_EQ(s.over_33, 67u);
    CHECK_EQ(s.over_50, 50u);
    CHECK_EQ(s.over_100, 0u);
    // Ring behaviour: capacity 100, push 50 more -> oldest 50 gone.
    for (int i = 0; i < 50; ++i) h.push(1000);
    CHECK_EQ(h.size(), 100u);
    CHECK_NEAR(h.samples().front(), 51, 0);
    CHECK_NEAR(h.percentile(50), 100, 0);
    FrameTimeHistory e(4);
    CHECK_NEAR(e.percentile(99), 0, 0);
    CHECK_EQ(e.stats().count, 0u);
    FrameTimeHistory c(10);
    for (int i = 0; i < 9; ++i) c.push(16.67);
    c.push(33.3);
    CHECK_NEAR(c.off_cadence_share(16.67), 0.1, 1e-12);
}

TEST(pacer_holds_minimum_interval_and_never_drops) {
    PacerConfig pc;
    FramePacer p(pc);
    const Nanos P = pc.vblank_period;
    CHECK_EQ(p.present_time(0, 1), 0);  // first frame: present at once
    p.on_frame_shown(P);
    // Ready early: wait until one vblank after the last shown, minus the latch margin.
    CHECK_EQ(p.present_time(P + 2 * kNsPerMs, 1), 2 * P - pc.latch_margin);
    p.on_frame_shown(2 * P);
    // Ready late: present now (no drop), count it.
    Nanos late = 3 * P + 3 * kNsPerMs;
    CHECK_EQ(p.present_time(late, 1), late);
    CHECK_EQ(p.late_frames(), 1u);
    // 2 guest flips (game's own 30 fps scene) -> 2 vblanks even in 60 mode.
    p.on_frame_shown(4 * P);
    CHECK_EQ(p.present_time(4 * P, 2), 6 * P - pc.latch_margin);
    CHECK_EQ(p.min_vblanks(1), 1);
    p.set_rate_mode(RateMode::FullSpeed30);
    CHECK_EQ(p.min_vblanks(1), 2);
    CHECK_EQ(p.min_vblanks(3), 3);
}

TEST(present_cap_renders_every_other_frame_only_in_cap_mode) {
    FramePacer p;
    CHECK(p.should_submit(0) && p.should_submit(1));
    p.set_rate_mode(RateMode::PresentCap30);
    CHECK(p.should_submit(0) && !p.should_submit(1) && p.should_submit(2));
    p.set_rate_mode(RateMode::FullSpeed30);
    CHECK(p.should_submit(1));  // 2-tick mode: the game itself draws once per 2 ticks
}

TEST(swap_interval_guard_reapplies_after_recreation) {
    FramePacer p;  // Immediate
    CHECK_EQ(p.swap_interval_to_apply(1), 0);
    CHECK_EQ(p.swap_interval_to_apply(1), -1);  // no IPC per frame
    p.on_swapchain_recreated();
    CHECK_EQ(p.swap_interval_to_apply(1), 0);   // re-applied; never a stale non-zero value over IMMEDIATE
    p.set_present_mode(PresentMode::Fifo);
    p.set_rate_mode(RateMode::FullSpeed30);
    CHECK_EQ(p.swap_interval_to_apply(2), 2);
    CHECK_EQ(p.swap_interval_to_apply(2), -1);
    p.on_swapchain_recreated();  // the WSI reset the interval to 1
    CHECK_EQ(p.swap_interval_to_apply(2), 2);
    p.set_rate_mode(RateMode::Fps60);
    CHECK_EQ(p.swap_interval_to_apply(1), 1);
}

TEST(vblank_prediction) {
    PacerConfig pc;
    FramePacer p(pc);
    CHECK_EQ(p.next_vblank_at_or_after(123), 123);  // no phase yet
    p.on_vblank(1000);
    CHECK_EQ(p.next_vblank_at_or_after(1000), 1000);
    CHECK_EQ(p.next_vblank_at_or_after(1001), 1000 + pc.vblank_period);
    CHECK_EQ(p.next_vblank_at_or_after(1000 - pc.vblank_period + 1), 1000);
}

TEST(tick_controller_contract) {
    FakeTickController t;
    CHECK(t.supports_forced_two_tick());
    CHECK(t.request_ticks_per_frame(2));
    CHECK_EQ(t.ticks_per_frame(), 1);  // takes effect at the next frame boundary
    t.begin_frame();
    CHECK_EQ(t.ticks_per_frame(), 2);
    CHECK(!t.request_ticks_per_frame(3));
    FakeTickController no(false);
    CHECK(!no.request_ticks_per_frame(2));
    CHECK(no.request_ticks_per_frame(1));
}

TEST(selector_hysteresis_unit) {
    RateSelectorConfig c;
    c.window_frames = 10;
    c.down_windows = 2;
    c.up_windows = 3;
    c.min_dwell_s = 0;
    AdaptiveRateSelector s(c);
    FrameCostSample heavy{12.0, 1, 8.0};  // cost60 = 20
    FrameCostSample light{6.0, 1, 5.0};   // 11
    for (int i = 0; i < 10; ++i) s.update(heavy);
    CHECK(s.mode() == RateMode::Fps60);  // one bad window is not enough
    for (int i = 0; i < 10; ++i) s.update(heavy);
    CHECK(s.mode() == RateMode::FullSpeed30);
    // In 2-tick mode the projected 1-tick cost is used: logic 24 over 2 ticks + render 8 = 20.
    FrameCostSample heavy2{24.0, 2, 8.0};
    for (int i = 0; i < 50; ++i) s.update(heavy2);
    CHECK(s.mode() == RateMode::FullSpeed30);
    FrameCostSample mid{14.0, 2, 7.5};  // 14.5: inside the hysteresis band -> stays
    for (int i = 0; i < 100; ++i) s.update(mid);
    CHECK(s.mode() == RateMode::FullSpeed30);
    FrameCostSample light2{12.0, 2, 5.0};  // 11
    for (int i = 0; i < 20; ++i) s.update(light2);
    CHECK(s.mode() == RateMode::FullSpeed30);  // 2 good windows < 3
    for (int i = 0; i < 10; ++i) s.update(light2);
    CHECK(s.mode() == RateMode::Fps60);
    CHECK_EQ(s.switches(), 2u);
    // Hitches are ignored entirely.
    AdaptiveRateSelector h(c);
    FrameCostSample hitch{6.0, 1, 200.0, true};
    for (int i = 0; i < 100; ++i) h.update(i % 2 ? hitch : light);
    CHECK(h.mode() == RateMode::Fps60);
    (void)light;
}

// ---- Simulated traces ---------------------------------------------------------------------------------

TEST(sim_steady_holds_60) {
    SimConfig c;
    SimResult r = simulate(make_trace(TraceKind::Steady, 3600, 1), c);
    report("steady / immediate+pacer / 60", r);
    CHECK(r.off_cadence <= 0.001);
    CHECK(r.min_window_speed >= 0.98);
    CHECK_EQ(r.compositor_dropped, 0u);
    CHECK_EQ(r.early_shows, 0u);
    CHECK(r.stats.p99 < 17.0);
}

TEST(sim_spiky_stays_60_without_oscillation) {
    SimConfig c;
    c.policy = RatePolicy::Auto;
    SimResult r = simulate(make_trace(TraceKind::Spiky, 3600, 2), c);
    report("spiky / auto", r);
    CHECK_EQ(r.mode_switches, 0u);
    CHECK(r.final_mode == RateMode::Fps60);
    CHECK(r.off_cadence < 0.08);  // spikes show as single 33.3 ms intervals
    CHECK(r.stats.max <= 33.4);   // a 20-30 ms spike costs exactly one extra vblank, never more
    CHECK_EQ(r.early_shows, 0u);
}

TEST(sim_cpu_bound_switches_once_to_full_speed_30) {
    SimConfig c;
    c.policy = RatePolicy::Auto;
    SimResult r = simulate(make_trace(TraceKind::CpuBound, 3600, 3), c);
    report("cpu-bound / auto", r);
    CHECK_EQ(r.mode_switches, 1u);
    CHECK(r.final_mode == RateMode::FullSpeed30);
    // Manual 60 on the same trace: slow motion (the problem ADR 0004 describes).
    SimConfig m;
    SimResult s60 = simulate(make_trace(TraceKind::CpuBound, 3600, 3), m);
    report("cpu-bound / manual 60", s60);
    CHECK(s60.speed < 0.85);
    // Manual full-speed 30: meets the proposed MVP gate in the model.
    SimConfig f;
    f.pacer.rate = RateMode::FullSpeed30;
    SimResult s30 = simulate(make_trace(TraceKind::CpuBound, 3600, 3), f);
    report("cpu-bound / manual full-speed 30", s30);
    CHECK(s30.min_window_speed >= 0.98);
    CHECK(s30.off_cadence <= 0.01);
    CHECK_EQ(s30.count_ge(66.6), 0u);
    CHECK_EQ(s30.early_shows, 0u);
    // Present cap 30 saves no CPU: still slow motion on a CPU-bound trace.
    SimConfig pc;
    pc.pacer.rate = RateMode::PresentCap30;
    SimResult cap = simulate(make_trace(TraceKind::CpuBound, 3600, 3), pc);
    report("cpu-bound / present cap 30", cap);
    CHECK(cap.speed < 0.98);
}

TEST(sim_shader_hitch_no_mode_change_and_recovers) {
    SimConfig c;
    c.policy = RatePolicy::Auto;
    auto trace = make_trace(TraceKind::ShaderHitch, 3600, 4);
    SimResult r = simulate(trace, c);
    report("shader-hitch / auto", r);
    CHECK_EQ(r.mode_switches, 0u);
    CHECK_EQ(r.compositor_dropped, 0u);
    CHECK_EQ(r.early_shows, 0u);  // no catch-up burst after a hitch
    std::size_t hitches = 0;
    for (const auto& f : trace) hitches += f.compile_hitch;
    // Every off-cadence interval is a hitch; the frame after a hitch is back on cadence.
    std::size_t off = 0;
    for (std::size_t i = 0; i < r.shown_intervals_ms.size(); ++i)
        if (r.shown_intervals_ms[i] > 17.0) ++off;
    CHECK(off <= hitches);
    CHECK(r.stats.over_100 >= 1u);
}

TEST(sim_swap_interval_2_trap_vs_immediate_pacer) {
    // RENDERER.md §12: compare swap interval 2 with IMMEDIATE + our pacer at a 33.3 ms cadence.
    auto trace = make_trace(TraceKind::Borderline30, 3600, 5);
    SimConfig fifo;
    fifo.pacer.present_mode = PresentMode::Fifo;
    fifo.pacer.rate = RateMode::FullSpeed30;
    SimResult f = simulate(trace, fifo);
    report("borderline / FIFO interval 2", f);
    SimConfig imm;
    imm.pacer.rate = RateMode::FullSpeed30;
    SimResult i = simulate(trace, imm);
    report("borderline / immediate+pacer", i);
    // The model reproduces the trap: producer blocking + quantization push frames to 50 and 66.7 ms.
    CHECK(f.count_ge(66.6) > 0u);
    CHECK(f.off_cadence > 0.3);
    CHECK(f.speed < 0.95);
    // The pacer never shows 66.7 unless the work itself exceeds 50 ms, keeps speed and cadence far better.
    CHECK_EQ(i.count_ge(66.6), 0u);
    CHECK(i.off_cadence < f.off_cadence / 4);
    CHECK(i.speed > f.speed);
    CHECK(i.min_window_speed > 0.9);
    CHECK_EQ(i.early_shows, 0u);
}

TEST(sim_free_running_timer_beats_against_panel) {
    // nfsmw-nx: a 30 Hz process timer and the panel's 30 Hz cadence beat -> periodic off-cadence frames.
    auto trace = make_trace(TraceKind::Steady, 3600, 6);
    SimConfig bad;
    bad.pacer.rate = RateMode::FullSpeed30;
    bad.free_running_timer = true;
    bad.panel_period_ms = 1000.0 / 59.94;  // any small mismatch between the two clocks
    SimResult b = simulate(trace, bad);
    report("steady 30 / free-running timer", b);
    SimConfig good = bad;
    good.free_running_timer = false;
    SimResult g = simulate(trace, good);
    report("steady 30 / phase-locked pacer", g);
    CHECK(b.off_cadence > 0.0);
    CHECK_EQ(g.off_cadence, 0.0);
    CHECK_EQ(g.early_shows, 0u);
}

TEST(sim_swapchain_recreation_midtrace) {
    SimConfig c;
    c.pacer.rate = RateMode::FullSpeed30;
    c.swapchain_recreate_at = 1800;  // docked <-> handheld flip
    SimResult r = simulate(make_trace(TraceKind::CpuBound, 3600, 7), c);
    report("cpu-bound 30 / recreate mid-trace", r);
    CHECK_EQ(r.swap_interval_calls, 2u);  // once at start, once after re-creation
    CHECK(r.off_cadence <= 0.01);
    CHECK_EQ(r.count_ge(66.6), 0u);
}

TEST(sim_two_tick_unsupported_falls_back_cleanly) {
    SimConfig c;
    c.policy = RatePolicy::Auto;
    c.tick_mode_supported = false;  // e.g. the hook is not located yet
    SimResult r = simulate(make_trace(TraceKind::CpuBound, 3600, 8), c);
    report("cpu-bound / auto, 2-tick unsupported", r);
    CHECK_EQ(r.mode_switches, 0u);
    CHECK(r.final_mode == RateMode::Fps60);
}

TEST(sim_is_deterministic) {
    SimConfig c;
    c.policy = RatePolicy::Auto;
    SimResult a = simulate(make_trace(TraceKind::Spiky, 1200, 9), c);
    SimResult b = simulate(make_trace(TraceKind::Spiky, 1200, 9), c);
    CHECK(a.shown_intervals_ms == b.shown_intervals_ms);
}

TEST_MAIN("frame_pacer")
