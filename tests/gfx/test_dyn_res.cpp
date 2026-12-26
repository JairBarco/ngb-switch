// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/dyn_res: the GPU-time-driven resolution controller. A simple GPU model (fixed cost plus a part that grows with the
// pixel count) stands in for the console; its numbers come from the rc6 console log (balanced handheld, scale 1.5,
// 21.3 GPU ms per flip), the split between the two parts is an assumption.
#include "../../src/gfx/dyn_res.hpp"
#include "../../src/gfx/dyn_res_cadence.hpp"
#include "test_util.hpp"

using namespace ngb::gfx;

namespace {
// gpu = fixed + k * scale^2 * msaa_factor
struct Gpu {
    double fixed = 4.0, k = (21.3 - 4.0) / 2.25, msaa = 1.0;
    double at(double s) const { return fixed + k * s * s * msaa; }
};
// Runs `windows` half-second windows; returns the number of scale changes.
int run(DynResController& c, const Gpu& g, int windows, double* t, double noise = 0) {
    int ch = 0;
    for (int i = 0; i < windows; ++i) {
        *t += 500;
        const double n = noise * ((i * 7919 % 13) / 6.0 - 1.0);   // deterministic +-noise
        if (c.feed(g.at(c.scale()) + n, *t)) ++ch;
    }
    return ch;
}
}  // namespace

TEST(steps_follow_the_ladder_under_the_ceiling) {
    const auto s = dyn_res_steps(2.25);
    CHECK_EQ(s.size(), 6u);
    CHECK_NEAR(s.front(), 2.25, 1e-9);
    CHECK_NEAR(s.back(), 1.0, 1e-9);
    CHECK_EQ(dyn_res_steps(1.0).size(), 1u);   // Performance handheld: nothing to step
    const auto o = dyn_res_steps(1.6);
    CHECK_NEAR(o[0], 1.6, 1e-9);
    CHECK_NEAR(o[1], 1.5, 1e-9);
    for (std::size_t i = 1; i < s.size(); ++i) CHECK(s[i] < s[i - 1]);
    // rc10.1: the ladder continues below native down to the floor; the hard floor is the renderer's 0.5.
    const auto f = dyn_res_steps(2.0, 0.6);
    CHECK_NEAR(f.back(), 0.6, 1e-9);
    CHECK_NEAR(dyn_res_steps(2.0, 0.25).back(), 0.6, 1e-9);   // the ladder's lowest step
    CHECK_NEAR(dyn_res_steps(0.4, 0.25).front(), 0.4, 1e-9);  // a ceiling under the hard floor stays the only step
    DynResConfig low;
    low.floor_scale = 0.25;
    DynResController c(low);
    c.reset(1.5);
    for (int i = 0; i < 400; ++i) c.feed(100.0, i * 500.0);   // far over budget for 200 s
    CHECK_NEAR(c.scale(), 0.6, 1e-9);
    // The default config keeps the rc10 floor of native.
    DynResController d;
    d.reset(1.5);
    for (int i = 0; i < 400; ++i) d.feed(100.0, i * 500.0);
    CHECK_NEAR(d.scale(), 1.0, 1e-9);
}

TEST(balanced_handheld_over_budget_settles_and_stays) {
    DynResController c;
    c.reset(1.5);
    double t = 0;
    run(c, Gpu{}, 60, &t);
    CHECK(c.scale() < 1.5);
    CHECK(Gpu{}.at(c.scale()) < 16.7);
    const int settled = c.changes();
    CHECK(run(c, Gpu{}, 600, &t, 1.0) == 0);   // five minutes with noise: no more changes
    CHECK_EQ(c.changes(), settled);
}

TEST(quality_handheld_steps_down_fast_and_does_not_thrash) {
    Gpu g;
    g.msaa = 1.3;
    DynResController c;
    c.reset(2.25);
    double t = 0;
    run(c, g, 40, &t);   // 20 s
    CHECK(g.at(c.scale()) < 16.7);
    const int n = c.changes();
    CHECK(n <= 5);
    CHECK(run(c, g, 1200, &t, 1.5) == 0);   // ten minutes: stable
}

TEST(headroom_steps_back_up_slowly) {
    DynResController c;
    c.reset(1.5);
    double t = 0;
    Gpu heavy;
    run(c, heavy, 20, &t);
    const double low = c.scale();
    CHECK(low < 1.5);
    Gpu light;
    light.fixed = 1.0;
    light.k = 3.0;   // a light scene: 1.5 costs 7.75 ms
    CHECK(run(c, light, 4, &t) == 0);   // not within 2 s
    run(c, light, 60, &t);
    CHECK_NEAR(c.scale(), 1.5, 1e-9);
}

TEST(failed_step_up_locks_out_with_growing_wait) {
    // A load right at the edge: the next step up is predicted to fit but does not.
    DynResConfig cfg;
    cfg.up_at = 0.9;   // 9 ms at 1.25 predicts 13 ms < 15 ms: it tries 1.5, which costs 17 ms
    DynResController d(cfg);
    d.reset(1.5);
    double t = 0;
    int changes = 0;
    for (int i = 0; i < 2400; ++i) {
        t += 500;
        if (d.feed(d.scale() >= 1.5 ? 17.0 : 9.0, t)) ++changes;
    }
    // Without the lockout it would flip every ~6 s (about 400 changes); with it the waits grow to 120 s.
    CHECK(changes < 30);
    CHECK(d.lockout_ms() >= 120000 - 1e-6);
}

TEST(no_data_never_changes) {
    DynResController c;
    c.reset(2.25);
    for (int i = 0; i < 100; ++i) CHECK(!c.feed(0, i * 500.0));
    for (int i = 0; i < 100; ++i) CHECK(!c.feed(-1, i * 500.0));
    CHECK_NEAR(c.scale(), 2.25, 1e-9);
}

TEST(reset_restores_the_ceiling) {
    DynResController c;
    c.reset(2.25);
    double t = 0;
    run(c, Gpu{}, 40, &t);
    CHECK(c.scale() < 2.25);
    c.reset(1.5);
    CHECK_NEAR(c.scale(), 1.5, 1e-9);
}

TEST(rc11_dock_change_reset_drops_the_lockout_and_takes_the_new_ceiling_and_budget) {
    // Handheld locked out after a failed step up, then docked: the new mode starts clean at its own ceiling and budget.
    DynResController d;
    d.reset(1.5);
    d.set_budget_ms(1000.0 / 30);
    double t = 0;
    for (int i = 0; i < 400; ++i, t += 500) d.feed(d.scale() >= 1.5 ? 40.0 : 20.0, t);
    d.reset(2.25);
    d.set_budget_ms(1000.0 / 60);
    CHECK_NEAR(d.scale(), 2.25, 1e-9);
    CHECK(d.lockout_ms() == 0);
    CHECK(!d.feed(5.0, t + 500));   // well under the new budget at the ceiling: nothing to change
    CHECK_NEAR(d.scale(), 2.25, 1e-9);
}

// rc9 console log: custom preset, ceiling 2.25, 22.8-24.3 GPU ms at 2.0 .. 1.25 (barely pixel-bound): it stepped
// 2.0 -> 1.75 -> 1.5 -> 1.25 -> 1.0, one render-target rebuild per step. The predicted jump reaches the same floor in
// fewer changes, and a pixel-bound GPU lands on its final step in one change.
TEST(far_over_budget_jumps_to_the_fitting_step) {
    Gpu flat;
    flat.fixed = 22.0;
    flat.k = 0.2;
    DynResController c;
    c.reset(2.25);
    double t = 0;
    run(c, flat, 60, &t);
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
    CHECK(c.changes() <= 3);
    Gpu pix;
    pix.fixed = 0;
    pix.k = 24.0 / 4.0;   // 24 ms at 2.0
    DynResController d;
    d.reset(2.0);
    t = 0;
    run(d, pix, 60, &t);
    CHECK_EQ(d.changes(), 1);
    CHECK_NEAR(d.scale(), 1.5, 1e-9);   // 13.5 ms: fits; 1.75 (18.4 ms) does not
}

// rc10.1: the budget follows the frame-rate lock, capped by the console GPU knee (fence waits grow past about 20 ms).
TEST(budget_follows_the_lock_and_the_knee) {
    CHECK_NEAR(dyn_res_budget_ms(60), 1000.0 / 60, 1e-9);
    CHECK_NEAR(dyn_res_budget_ms(30), kDynResGpuKneeMs, 1e-9);
    CHECK_NEAR(dyn_res_budget_ms(30, 0), 1000.0 / 30, 1e-9);   // no knee: the frame
    CHECK_NEAR(dyn_res_budget_ms(30, 40), 1000.0 / 30, 1e-9);  // a knee above the frame never raises the budget
}

// rc10.1 Quality: starts at native and supersamples only while the GPU has headroom; a heavy scene goes back to native,
// never below it.
TEST(start_below_the_ceiling_steps_up_with_headroom_only) {
    DynResController c;
    c.reset(2.25, 1.0, 1.0);
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
    CHECK_NEAR(c.ceiling(), 2.25, 1e-9);
    CHECK_NEAR(c.floor(), 1.0, 1e-9);
    double t = 0;
    const Gpu light{2.0, 1.5};   // 3.5 ms at 1.0: room to supersample
    run(c, light, 200, &t);
    CHECK(c.scale() > 1.0);
    CHECK(light.at(c.scale()) < 16.7);
    const Gpu heavy{6.0, 12.0};  // 18 ms at 1.0: over budget even at native
    run(c, heavy, 200, &t);
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
    // Over budget from the start: nothing to do but stay at native.
    DynResController d;
    d.reset(2.25, 1.0, 1.0);
    double u = 0;
    CHECK_EQ(run(d, heavy, 400, &u), 0);
}

// rc10.1 Performance: a sub-native ceiling drops to the preset's floor when the GPU is over the knee and logs the time at
// each scale.
TEST(performance_drops_to_its_floor_and_counts_time) {
    DynResController c;
    c.reset(0.75, 0.6, 0.75);
    c.set_budget_ms(dyn_res_budget_ms(30));
    CHECK_NEAR(c.scale(), 0.75, 1e-9);
    double t = 0;
    run(c, Gpu{10.0, 25.0}, 40, &t);   // 24 ms at 0.75, 19 ms at 0.6
    CHECK_NEAR(c.scale(), 0.6, 1e-9);
    CHECK(c.time_at_ms(0.75) > 0);
    CHECK(c.time_at_ms(0.6) > 0);
    CHECK_NEAR(c.time_at_ms(0.75) + c.time_at_ms(0.6), 39 * 500.0, 1e-6);   // every window after the first is counted
    const std::string s = c.time_at_summary();
    CHECK(s.find("0.750:") == 0);
    CHECK(s.find(",0.600:") != std::string::npos);
    // Survives a reset (a settings apply): the session total stays in the log.
    c.reset(0.75, 0.6, 0.75);
    CHECK(c.time_at_ms(0.6) > 0);
    DynResController idle;
    CHECK(idle.time_at_summary() == "none");
}

// rc13 cadence fix (dyn_res_cadence.hpp). The RC12 console's GPU time barely follows the scale (diag-009: 18.84 ms at
// 1.0, 19.59 at 1.25, 23.67 at 1.5); interpolated beyond that as +4 ms per step.
namespace {
double rc12_gpu(double s) {
    if (s <= 1.0 + 1e-9) return 18.84;
    if (s <= 1.25 + 1e-9) return 19.59;
    if (s <= 1.5 + 1e-9) return 23.67;
    return 23.67 + (s - 1.5) * 16.0;
}
double run_rc12(DynResController& c, const DynResCadence& cad, unsigned ticks, int windows, double* t) {
    for (int i = 0; i < windows; ++i) {
        *t += 500;
        cad.apply(c, 16.7, ticks);
        c.feed(rc12_gpu(c.scale()), *t);
    }
    return c.scale();
}
DynResController balanced_docked() {   // ceiling 2.0, floor 1.0, start 1.0 (dyn_res_plan_for above 720p)
    DynResController c;
    c.reset(2.0, 1.0, 1.0);
    c.set_budget_ms(16.7);
    c.set_down_at(kDynResDownAt60);
    return c;
}
}  // namespace

TEST(restart_at_floor_moves_down_and_waits) {
    DynResController c;
    c.reset(2.0, 1.0, 2.0);
    CHECK_NEAR(c.scale(), 2.0, 1e-9);
    const int ch = c.changes();
    CHECK(c.restart_at_floor(1000));
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
    CHECK_EQ(c.changes(), ch + 1);
    CHECK(!c.restart_at_floor(1500));                   // already there
    // The cooldown counts from the restart: no step within it, however much headroom.
    CHECK(!c.feed(2.0, 2000));
    CHECK_NEAR(c.ceiling(), 2.0, 1e-9);
}

TEST(cadence_off_changes_nothing) {
    unsetenv("NGB_DYN_RES_CADENCE");
    const DynResCadence cad;
    CHECK(!cad.on());
    DynResController c;
    c.reset(2.0, 1.0, 2.0);
    CHECK(!cad.on_stable30_step(1, 0, c, 1000));
    CHECK_NEAR(c.scale(), 2.0, 1e-9);
    c.set_budget_ms(16.7);
    CHECK(!cad.apply(c, 16.7, 2));
    CHECK_NEAR(c.budget_ms(), 16.7, 1e-9);
    CHECK_NEAR(c.up_at(), kDynResUpAt, 1e-12);
    CHECK_NEAR(cad.budget_ms(16.7, 2), 16.7, 1e-12);
    // Off, the RC12 cadence keeps the controller at 1.0 (the F4 symptom).
    DynResController b = balanced_docked();
    double t = 0;
    CHECK_NEAR(run_rc12(b, cad, 2, 200, &t), 1.0, 1e-9);
}

TEST(cadence_env) {
    setenv("NGB_DYN_RES_CADENCE", "1", 1);
    CHECK(DynResCadence().on());
    setenv("NGB_DYN_RES_CADENCE", "0", 1);
    CHECK(!DynResCadence().on());
    setenv("NGB_DYN_RES_CADENCE", "", 1);
    CHECK(!DynResCadence().on());
    unsetenv("NGB_DYN_RES_CADENCE");
}

TEST(cadence_stable30_release_restarts_at_floor) {
    const DynResCadence cad(true);
    DynResController c;
    c.reset(2.0, 1.0, 2.0);   // the stale 2.0 of the RC12 log
    CHECK(!cad.on_stable30_step(0, 1, c, 1000));   // a step down: the pin itself sets the scale
    CHECK(!cad.on_stable30_step(2, 1, c, 1000));   // still pinned
    CHECK_NEAR(c.scale(), 2.0, 1e-9);
    CHECK(cad.on_stable30_step(1, 0, c, 2000));    // released: the floor, not 2.0
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
}

TEST(cadence_budget_follows_ticks) {
    const DynResCadence cad(true);
    CHECK_NEAR(cad.budget_ms(16.7, 1), 16.7, 1e-12);
    CHECK_NEAR(cad.budget_ms(16.7, 2), 1000.0 / 30.0, 1e-9);
    CHECK_NEAR(cad.budget_ms(20.0, 2), 1000.0 / 30.0, 1e-9);
    CHECK_NEAR(cad.budget_ms(40.0, 2), 40.0, 1e-12);   // never below the plan's own
    CHECK_NEAR(cad.up_at(1), kDynResUpAt, 1e-12);
    CHECK_NEAR(cad.up_at(2), kDynResCadenceUpAt, 1e-12);
    DynResController c = balanced_docked();
    CHECK(cad.apply(c, 16.7, 2));
    CHECK(!cad.apply(c, 16.7, 2));
    CHECK(cad.apply(c, 16.7, 1));                     // back at 60: the plan's budget and rule
    CHECK_NEAR(c.budget_ms(), 16.7, 1e-12);
    CHECK_NEAR(c.up_at(), kDynResUpAt, 1e-12);
}

TEST(cadence_rc12_climbs_to_1_5_and_holds) {
    const DynResCadence cad(true);
    DynResController c = balanced_docked();
    double t = 0;
    const double s = run_rc12(c, cad, 2, 200, &t);   // 100 s at two ticks per frame
    CHECK_MSG(s >= 1.5 - 1e-9 && s <= 2.0 + 1e-9, "scale " + std::to_string(s));
    CHECK(rc12_gpu(s) < c.budget_ms() * c.down_at());   // fits the game's frame
    const int ch = c.changes();
    run_rc12(c, cad, 2, 200, &t);
    CHECK_EQ(c.changes(), ch);                         // stable, no hunting
    // Back to one tick per frame: the 16.7 budget steps it down again.
    run_rc12(c, cad, 1, 40, &t);
    CHECK_NEAR(c.scale(), 1.0, 1e-9);
}

TEST_MAIN("dyn_res")

TEST(rc11c_fence_wait_steps_down_when_the_gpu_time_alone_does_not) {
    // diag-007, the minute at scale 2.25: gpu_ms 10.75 per flip, fence_ms 15.12. Off (the default): nothing moves.
    DynResController off;
    off.reset(2.25, 1.0, 2.25);
    double t = 0;
    for (int i = 0; i < 120; ++i) CHECK(!off.feed(10.75, t += 500, 15.12));
    CHECK_NEAR(off.scale(), 2.25, 1e-9);
    CHECK_EQ(off.fence_downs(), 0);
    // On at 4 ms: one step per cooldown while the wait lasts, never below the floor.
    DynResController on;
    on.reset(2.25, 1.0, 2.25);
    on.set_fence_at_ms(4.0);
    double u = 0;
    int changes = 0;
    for (int i = 0; i < 5; ++i) changes += on.feed(10.75, u += 500, 15.12) ? 1 : 0;
    CHECK_EQ(changes, 1);   // two windows, then the 2 s cooldown
    CHECK_NEAR(on.scale(), 2.0, 1e-9);
    for (int i = 0; i < 200; ++i) on.feed(10.75, u += 500, 15.12);
    CHECK_NEAR(on.scale(), 1.0, 1e-9);
    CHECK_EQ(on.fence_downs(), 5);
    // The wait gone (in-level blocks: 0.03-1.8 ms): steps up by the usual rule, but not while it is half the threshold.
    for (int i = 0; i < 40; ++i) on.feed(4.0, u += 500, 2.5);
    CHECK_NEAR(on.scale(), 1.0, 1e-9);
    for (int i = 0; i < 40; ++i) on.feed(4.0, u += 500, 0.3);
    CHECK(on.scale() > 1.0);
    // A window over on GPU time is not a fence step, and the fit jump still applies.
    DynResController g;
    g.reset(2.25, 1.0, 2.25);
    g.set_fence_at_ms(4.0);
    double v = 0;
    for (int i = 0; i < 3; ++i) g.feed(30.0, v += 500, 0.0);
    CHECK(g.scale() < 2.0);
    CHECK_EQ(g.fence_downs(), 0);
}

TEST(rc11c_panic_window_steps_at_once_and_headroom_steps_earlier) {
    DynResController c;
    c.reset(2.25, 1.0, 2.25);
    double t = 0;
    CHECK(!c.feed(30.0, t += 500));        // rc11b: the first window over never steps
    CHECK(c.feed(30.0, t += 500));
    DynResController p;
    p.reset(2.25, 1.0, 2.25);
    p.set_panic_at(kDynResPanicAt);
    double u = 0;
    CHECK(p.feed(30.0, u += 500));         // 1.8 x budget: at once
    CHECK(p.scale() < 2.0);                // and the fit jump still applies
    CHECK(!p.feed(30.0, u += 500));        // the cooldown spaces the next change
    DynResController q;
    q.reset(2.25, 1.0, 2.25);
    q.set_panic_at(kDynResPanicAt);
    double v = 0;
    CHECK(!q.feed(20.0, v += 500));        // over, but under 1.5 x: two windows as before
    CHECK(q.feed(20.0, v += 500));
    // Headroom: 15 ms of 16.7 holds at 0.95 and steps at 0.85.
    DynResController h;
    h.reset(2.25, 1.0, 2.25);
    h.set_down_at(kDynResDownAt60);
    double w = 0;
    h.feed(15.0, w += 500);
    CHECK(h.feed(15.0, w += 500));
    DynResController n;
    n.reset(2.25, 1.0, 2.25);
    double x = 0;
    for (int i = 0; i < 20; ++i) CHECK(!n.feed(15.0, x += 500));
}
