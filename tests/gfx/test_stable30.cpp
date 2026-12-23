// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/stable30: the graded quality controller on the measured frame time. A console-like stand-in drives it: the GPU
// cost is a fixed part plus a part that grows with the pixel count (the dyn_res test's model), times an MSAA factor, plus
// small shadow-filter and anisotropy parts; a presented frame is the larger of the CPU and GPU cost rounded up to the
// 60 Hz grid, never shorter than the 30 fps slot.
#include "../../src/gfx/stable30.hpp"
#include "../../src/gfx/stable30_under30.hpp"
#include "test_util.hpp"

#include <cmath>
#include <vector>

using namespace ngb::gfx;

namespace {
struct Console {
    double cpu = 20.0;      // busiest CPU thread per frame, ms
    double fixed = 14.0;    // GPU: the part that does not scale with pixels
    double k = 4.0;         // GPU: ms per scale^2
    double load = 1.0;      // scene factor on the GPU cost
    double gpu(const NvQuality& q) const {
        return load * (fixed + k * q.scale * q.scale * (q.msaa > 1 ? 1.3 : 1.0) + (q.shadow_pcf ? 1.5 : 0.0) +
                       (q.anisotropy > 1 ? 1.0 : 0.0));
    }
    Stable30Frame frame(const NvQuality& q, double jitter = 0) const {
        Stable30Frame f;
        f.cpu_ms = cpu;
        f.gpu_ms = gpu(q) + jitter;
        const double work = std::max(f.cpu_ms, f.gpu_ms);
        f.frame_ms = std::max(2.0, std::ceil(work / (1000.0 / 60) - 1e-9)) * (1000.0 / 60);   // the 30 lock: 2 vblanks at least
        return f;
    }
};
// Quality preset like: 1.5 x, 2x MSAA, PCF, 8x anisotropy; dynamic-resolution floor 0.75.
NvQuality quality_like() {
    NvQuality q;
    q.scale = 1.5;
    q.msaa = 2;
    q.anisotropy = 8;
    return q;
}
struct Run {
    std::vector<int> levels;   // the level after each change
    int late = 0, frames = 0;
};
// Plays `seconds` of presented frames; the level in force shapes each frame.
Run play(Stable30Controller& c, const Console& con, const NvQuality& base, double floor, double seconds, double* t,
         double noise = 0) {
    Run r;
    const double end = *t + seconds * 1000;
    int i = 0;
    while (*t < end) {
        const double j = noise * ((i++ * 7919 % 13) / 6.0 - 1.0);   // deterministic +-noise
        const Stable30Frame f = con.frame(stable30_apply(base, c.level(), floor), j);
        *t += f.frame_ms;
        c.frame(f);
        ++r.frames;
        if (f.frame_ms > c.config().late_ms) ++r.late;
        if (c.tick(*t)) r.levels.push_back(c.level());
    }
    return r;
}
}  // namespace

TEST(levels_apply_in_order_and_are_cumulative) {
    const NvQuality b = quality_like();
    bool fsr = false;
    NvQuality q = stable30_apply(b, 0, 0.75, &fsr);
    CHECK(q == b && !fsr);
    q = stable30_apply(b, 1, 0.75, &fsr);
    CHECK_NEAR(q.scale, 0.75, 1e-9);
    CHECK(q.msaa == 2 && q.shadow_pcf && q.anisotropy == 8 && !fsr);
    q = stable30_apply(b, 2, 0.75, &fsr);
    CHECK(q.msaa == 1 && q.shadow_pcf && q.anisotropy == 8 && !fsr);
    q = stable30_apply(b, 3, 0.75, &fsr);
    CHECK(q.msaa == 1 && !q.shadow_pcf && q.shadow_maps && q.anisotropy == 8 && !fsr);   // shadows stay on
    CHECK_NEAR(q.scale, 0.75, 1e-9);
    q = stable30_apply(b, 4, 0.75, &fsr);
    CHECK_NEAR(q.scale, kStable30SubNativeScale, 1e-9);
    CHECK(fsr && q.anisotropy == 8);
    q = stable30_apply(b, 5, 0.75, &fsr);
    CHECK(q.anisotropy == 1 && q.msaa == 1 && !q.shadow_pcf);
    CHECK_NEAR(q.scale, kStable30SubNativeScale, 1e-9);
    // A scale already under a level's target is never raised (dynamic resolution or Performance at 0.6).
    NvQuality low = b;
    low.scale = 0.6;
    CHECK_NEAR(stable30_apply(low, 5, 0.75).scale, 0.6, 1e-9);
    // The movie upscaler, the LOD bias and shadows on/off are never touched.
    CHECK(q.movie_fsr == b.movie_fsr && q.lod_bias == b.lod_bias && q.shadow_maps == b.shadow_maps);
}

TEST(available_levels_follow_the_profile) {
    CHECK_EQ(stable30_available(quality_like(), 0.75), 0x3fu);
    CHECK_EQ(stable30_available(quality_like(), 0.75, false), 0x3bu);   // 1x pipelines not built yet: no MSAA step
    NvQuality perf;   // Performance handheld: 0.75, no MSAA, shadows Low (one compare), no anisotropy, floor 0.6
    perf.scale = 0.75;
    perf.shadow_pcf = false;
    CHECK_EQ(stable30_available(perf, 0.6), 0x3u);   // only the scale floor: 0.6 is already under the sub-native step
    NvQuality bal;    // Balanced handheld: 1.5, 4x anisotropy, floor 0.75
    bal.scale = 1.5;
    bal.anisotropy = 4;
    CHECK_EQ(stable30_available(bal, 0.75), 0x3bu);
    bal.shadow_maps = false;   // shadows off: nothing to make cheaper
    CHECK_EQ(stable30_available(bal, 0.75), 0x33u);
    CHECK_EQ(stable30_available(NvQuality(), 1.0), 0x19u);   // native, floor native: PCF and sub-native only
    CHECK(stable30_enabled(false, "1") && !stable30_enabled(true, "0") && stable30_enabled(true, nullptr) &&
          !stable30_enabled(false, nullptr) && !stable30_enabled(false, "") && stable30_enabled(true, "x"));
}

TEST(steps_down_in_order_one_level_at_a_time_until_the_frames_fit) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 1.85;   // a heavy fight: needs level 3 to get under 33.3 ms
    double t = 0;
    const Run r = play(c, con, quality_like(), 0.75, 60, &t);
    CHECK(r.levels.size() >= 2);
    for (std::size_t i = 0; i < r.levels.size(); ++i) CHECK_EQ(r.levels[i], static_cast<int>(i) + 1);   // 1, 2, 3 in order
    CHECK_EQ(c.level(), 3);
    CHECK_EQ(c.steps_down(), 3);
    CHECK_EQ(c.steps_up(), 0);
    // Once it fits, no frame is late any more.
    const Run after = play(c, con, quality_like(), 0.75, 120, &t);
    CHECK_EQ(after.late, 0);
    CHECK(after.levels.empty());
    CHECK(c.time_at_ms(3) > 100000 && c.time_at_ms(0) > 0 && c.time_at_ms(0) < 5000);
}

TEST(reaches_the_last_level_and_stops_there) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 3.0;   // nothing fits
    double t = 0;
    const Run r = play(c, con, quality_like(), 0.75, 60, &t);
    CHECK_EQ(c.level(), 5);
    CHECK_EQ(r.levels.size(), 5u);
    CHECK_EQ(c.steps_down(), 5);
    const Run more = play(c, con, quality_like(), 0.75, 60, &t);
    CHECK(more.levels.empty());
}

TEST(unavailable_levels_are_skipped_both_ways) {
    NvQuality bal;
    bal.scale = 1.5;
    bal.anisotropy = 4;
    Stable30Controller c;
    c.set_available(stable30_available(bal, 0.75));   // no MSAA level
    Console con;
    con.load = 2.6;
    double t = 0;
    const Run r = play(c, con, bal, 0.75, 60, &t);
    const std::vector<int> want{1, 3, 4, 5};
    CHECK(r.levels == want);
    con.load = 0.5;   // light scene: all the way back, the same levels in reverse
    const Run back = play(c, con, bal, 0.75, 900, &t);
    const std::vector<int> want_up{4, 3, 1, 0};
    CHECK(back.levels == want_up);
    CHECK_EQ(back.late, 0);
    // A level that stops being available while in force is left for the one above it.
    Stable30Controller d;
    d.set_available(0x3f);
    con.load = 4.0;
    double u = 0;
    play(d, con, quality_like(), 0.75, 4.5, &u);
    CHECK_EQ(d.level(), 2);
    d.set_available(0x3b);
    CHECK_EQ(d.level(), 1);
}

TEST(steps_up_only_after_a_long_clean_stretch_with_headroom) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 1.85;
    double t = 0;
    play(c, con, quality_like(), 0.75, 30, &t);
    CHECK_EQ(c.level(), 3);
    // Still heavy, frames on time but the GPU near the slot: no headroom, it holds for ten minutes.
    con.load = 1.75;
    Run r = play(c, con, quality_like(), 0.75, 600, &t);
    CHECK(r.levels.empty());
    CHECK_EQ(r.late, 0);
    // The scene gets light: one level per ten clean windows, not faster.
    con.load = 0.6;
    const double t0 = t;
    r = play(c, con, quality_like(), 0.75, 9, &t);
    CHECK(r.levels.empty());
    r = play(c, con, quality_like(), 0.75, 60, &t);
    CHECK_EQ(c.level(), 0);
    CHECK_EQ(r.levels.size(), 3u);
    CHECK(t - t0 >= 30000);
    CHECK_EQ(r.late, 0);
    CHECK_EQ(c.steps_up(), 3);
}

TEST(a_blocked_step_up_waits_and_then_goes) {
    // The caller blocks step-ups while the pipelines of the level above are not built (MSAA back on).
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 1.85;
    double t = 0;
    play(c, con, quality_like(), 0.75, 30, &t);
    CHECK_EQ(c.level(), 3);
    con.load = 0.6;
    c.set_up_blocked(true);
    Run r = play(c, con, quality_like(), 0.75, 120, &t);
    CHECK(r.levels.empty());
    CHECK_EQ(c.level(), 3);
    c.set_up_blocked(false);
    r = play(c, con, quality_like(), 0.75, 5, &t);
    CHECK_EQ(c.level(), 2);   // the clean stretch already counted: it goes at the next window
}

TEST(a_step_up_that_does_not_hold_backs_off_and_does_not_oscillate) {
    // At level 1 the scene fits with headroom by the CPU/GPU numbers, at level 0 it does not: the edge case that would
    // ping-pong. The lockout doubles each time, so 30 minutes see a handful of changes, and few late frames.
    Stable30Controller c;
    NvQuality b;
    b.scale = 1.5;
    c.set_available(stable30_available(b, 0.75) & 0x3u);   // levels 0 and 1 only
    Console con;
    con.cpu = 10;
    con.fixed = 2;
    con.k = 16;   // level 0: 2 + 36 + 1.5 = 39.5 ms (late); level 1: 2 + 9 + 1.5 = 12.5 ms (plenty of headroom)
    double t = 0;
    const Run r = play(c, con, b, 0.75, 1800, &t);
    CHECK_EQ(c.level(), 1);
    CHECK(r.levels.size() <= 15);    // not 1800 s / 12 s = 150 changes
    CHECK(c.steps_up() <= 7);
    CHECK(c.lockout_ms() >= 160000);
    CHECK(r.late * 100 < r.frames);   // under 1 % of the frames, all in the probes
    CHECK(c.time_at_ms(1) > 0.97 * 1800000);
}

TEST(noise_at_the_edge_makes_no_oscillation) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 1.45;   // level 1 lands near the slot edge with noise
    double t = 0;
    const Run r = play(c, con, quality_like(), 0.75, 1200, &t, 2.5);
    CHECK(r.levels.size() <= 6);
    CHECK(c.steps_up() <= 2);
}

TEST(cpu_bound_late_frames_do_not_cost_image_quality) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.cpu = 45;      // the guest or the render thread misses the slot on its own
    con.load = 0.3;    // GPU about 8 ms: under the gate
    double t = 0;
    const Run r = play(c, con, quality_like(), 0.75, 120, &t);
    CHECK(r.late == r.frames);
    CHECK(r.levels.empty());
    CHECK_EQ(c.level(), 0);
    CHECK(c.cpu_bound_windows() > 100 && c.late_windows() == c.cpu_bound_windows());
    // Without a GPU time the gate cannot tell: it steps (the conservative reading of "frames are late").
    Stable30Controller n;
    n.set_available(0x3f);
    double u = 0;
    for (int i = 0; i < 200; ++i) {
        Stable30Frame f;
        f.frame_ms = 50;
        n.frame(f);
        u += 50;
        n.tick(u);
    }
    CHECK(n.level() >= 1);
    // And with the gate off it steps on a CPU-bound scene too.
    Stable30Config cfg;
    cfg.gpu_gate_ms = 0;
    Stable30Controller g(cfg);
    g.set_available(0x3f);
    double v = 0;
    play(g, con, quality_like(), 0.75, 8, &v);
    CHECK(g.level() >= 1);
}

TEST(steps_that_do_not_help_are_undone_and_not_tried_again_soon) {
    // The render thread or the guest misses the slot and the GPU is busy enough to pass the gate: it steps (until the GPU
    // is under the gate), nothing changes, the preset comes back, and the next tries are 1, 2, 4, 8, 10 minutes apart.
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.cpu = 45;
    con.load = 0.9;   // GPU 25 ms at level 0, 17 ms at level 1: never the limit, over the gate at the top
    double t = 0;
    Run r = play(c, con, quality_like(), 0.75, 30, &t);
    CHECK_EQ(c.level(), 0);
    CHECK_EQ(c.reverts(), 1);
    CHECK(c.steps_down() >= 1 && c.steps_up() == 0);
    CHECK_NEAR(c.down_lockout_ms(), 60000, 1e-6);
    r = play(c, con, quality_like(), 0.75, 1770, &t);   // 30 minutes in all
    CHECK_EQ(c.level(), 0);
    CHECK(c.reverts() >= 3 && c.reverts() <= 6);
    CHECK(c.time_at_ms(0) > 0.94 * 1800000);
    CHECK(c.down_lockout_ms() >= 240000);
    CHECK(c.diag_fields().find(" reverts=" + std::to_string(c.reverts()) + " ") != std::string::npos);
    // A run that does help resets the back-off.
    con.cpu = 20;
    con.load = 1.85;
    play(c, con, quality_like(), 0.75, 700, &t);
    CHECK_EQ(c.level(), 3);
    CHECK_NEAR(c.down_lockout_ms(), 0, 1e-6);
    // While step-ups are blocked (MSAA pipelines not built) the undo waits.
    Stable30Controller b;
    b.set_available(stable30_available(quality_like(), 0.75));
    b.set_up_blocked(true);
    con.cpu = 45;
    con.load = 0.9;
    double u = 0;
    play(b, con, quality_like(), 0.75, 60, &u);
    CHECK(b.level() >= 1);
    CHECK_EQ(b.reverts(), 0);
    b.set_up_blocked(false);
    play(b, con, quality_like(), 0.75, 3, &u);
    CHECK_EQ(b.level(), 0);
    CHECK_EQ(b.reverts(), 1);
}

// rc11c helpers: one second of 30 fps frames with `late` of them at late_ms carrying gpu_late ms of GPU work; the rest at
// 33.3 ms with gpu_ok.
namespace {
bool feed_second(Stable30Controller& c, double* t, int late, double late_ms, double gpu_late, double gpu_ok, double cpu = 12) {
    bool changed = false;
    double used = 0;
    int i = 0;
    while (used < 1000.0) {
        Stable30Frame f;
        const bool l = i < late * 4 && i % 4 == 0;   // late frames spread out (never a judder pair: the next is 33.3 ms)
        f.frame_ms = l ? late_ms : 1000.0 / 30;
        f.gpu_ms = l ? gpu_late : gpu_ok;
        f.cpu_ms = cpu;
        ++i;
        used += f.frame_ms;
        *t += f.frame_ms;
        c.frame(f);
        changed = c.tick(*t) || changed;
    }
    return changed;
}
}  // namespace

TEST(rc11c_gpu_spikes_under_a_low_mean_pass_the_gate) {
    // diag-007: 11-14 ms of GPU per flip on average, late frames with 42-75 ms. The mean is under the gate; the late
    // frames' own GPU time is what says a renderer knob can help.
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int s = 0; s < 6 && c.level() == 0; ++s) feed_second(c, &t, 4, 66.7, 45, 10);
    CHECK_EQ(c.level(), 1);
    CHECK(c.spike_windows() >= 2);
    CHECK_EQ(c.cpu_bound_windows(), 0u);
    CHECK(c.diag_fields().find(" spike=") != std::string::npos);
    // The same frame times with the GPU idle in the late frames (guest code): CPU bound, no step.
    Stable30Controller g;
    g.set_available(0x3f);
    double u = 0;
    for (int s = 0; s < 30; ++s) feed_second(g, &u, 4, 66.7, 11, 11);
    CHECK_EQ(g.level(), 0);
    CHECK_EQ(g.spike_windows(), 0u);
    CHECK(g.cpu_bound_windows() >= 25);
    // late_gpu_ms = 0 is the rc11 gate: the mean only.
    Stable30Config cfg;
    cfg.late_gpu_ms = 0;
    Stable30Controller o(cfg);
    o.set_available(0x3f);
    double v = 0;
    for (int s = 0; s < 30; ++s) feed_second(o, &v, 4, 66.7, 45, 10);
    CHECK_EQ(o.level(), 0);
}

TEST(rc11c_a_level_that_stops_paying_is_given_back_one_step_at_a_time) {
    // NEXT.md item 1: the run passes its first check (the scene got lighter for a few seconds), then the same late share
    // is back for a reason no knob reaches. rc11: the level stays for the rest of the run. rc11c: every hold_windows
    // windows the test runs again and the mode climbs back, one level per failed check, with the down lockout.
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int s = 0; s < 4; ++s) feed_second(c, &t, 6, 66.7, 30, 22);   // GPU bound and late: two steps
    CHECK(c.level() >= 1);
    for (int s = 0; s < 7; ++s) feed_second(c, &t, 0, 66.7, 0, 16);    // clean: the first check passes
    const int held = c.level();
    CHECK(held >= 1);
    CHECK_EQ(c.reverts(), 0);
    int s = 0;
    for (; s < 200 && c.level() > 0; ++s) feed_second(c, &t, 6, 66.7, 10, 10);   // late again, the GPU idle
    CHECK_EQ(c.level(), 0);
    CHECK(s <= 11 * held + 2);   // one level per hold_windows windows
    CHECK_EQ(c.hold_reverts(), held);
    CHECK(c.down_lockout_ms() >= 60000);
    CHECK(c.diag_fields().find(" hold_reverts=" + std::to_string(held)) != std::string::npos);
    // hold_windows = 0 is rc11: once checked, the level stays.
    Stable30Config cfg;
    cfg.hold_windows = 0;
    Stable30Controller o(cfg);
    o.set_available(0x3f);
    double u = 0;
    for (int k = 0; k < 4; ++k) feed_second(o, &u, 6, 66.7, 30, 22);
    for (int k = 0; k < 7; ++k) feed_second(o, &u, 0, 66.7, 0, 16);
    const int oheld = o.level();
    for (int k = 0; k < 200; ++k) feed_second(o, &u, 6, 66.7, 10, 10);
    CHECK_EQ(o.level(), oheld);
    CHECK(oheld >= 1);
}

TEST(rc11c_a_level_that_keeps_paying_stays) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 1.85;
    double t = 0;
    play(c, con, quality_like(), 0.75, 600, &t);
    CHECK_EQ(c.level(), 3);
    CHECK_EQ(c.hold_reverts(), 0);
    CHECK_EQ(c.reverts(), 0);
}

TEST(rc11c_one_late_frame_in_a_window_does_not_block_the_step_up) {
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int s = 0; s < 4; ++s) feed_second(c, &t, 6, 66.7, 30, 22);
    // Light scene with the title's judder: one late frame a second (3.4 % of the window).
    feed_second(c, &t, 1, 50.0, 8, 8);   // the window that straddles the change of scene may still step
    const int low = c.level();
    CHECK(low >= 1);
    for (int s = 0; s < 40; ++s) feed_second(c, &t, 1, 50.0, 8, 8);
    CHECK(c.level() < low);
    CHECK(c.steps_up() >= 1);
    Stable30Config cfg;
    cfg.up_share = 0;
    cfg.hold_windows = 0;
    Stable30Controller o(cfg);
    o.set_available(0x3f);
    double u = 0;
    for (int s = 0; s < 4; ++s) feed_second(o, &u, 6, 66.7, 30, 22);
    feed_second(o, &u, 1, 50.0, 8, 8);
    const int olow = o.level();
    for (int s = 0; s < 40; ++s) feed_second(o, &u, 1, 50.0, 8, 8);
    CHECK_EQ(o.level(), olow);
    CHECK_EQ(o.steps_up(), 0);
}

TEST(a_hopeless_gpu_load_keeps_the_levels_because_frames_still_get_shorter) {
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    Console con;
    con.load = 3.0;   // 100 ms frames at the preset, 50 ms at level 5: still late, but twice the frame rate
    double t = 0;
    play(c, con, quality_like(), 0.75, 300, &t);
    CHECK_EQ(c.level(), 5);
    CHECK_EQ(c.reverts(), 0);
}

TEST(a_single_hitch_or_a_few_late_frames_do_not_step) {
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int i = 0; i < 30 * 600; ++i) {   // ten minutes at 30 fps: one 400 ms hitch every 20 s, 2 late frames every 5 s
        Stable30Frame f;
        f.cpu_ms = 20;
        f.gpu_ms = 28;   // no headroom either: nothing moves
        f.frame_ms = i % 600 == 599 ? 400 : (i % 150 < 2 ? 50 : 33.3);
        c.frame(f);
        t += f.frame_ms;
        CHECK(!c.tick(t));
    }
    CHECK_EQ(c.level(), 0);
    CHECK(c.late_frames() > 200);
}

TEST(judder_pairs_do_not_step) {
    // The game's own limiter under load: a frame a few ms past its vblank (3 vblanks) and the next one catching up (1),
    // a third of the time. Two frames in two slots: nothing a renderer knob changes, so nothing moves.
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int i = 0; i < 30 * 600; ++i) {
        Stable30Frame f;
        f.cpu_ms = 20;
        f.gpu_ms = 28;
        f.frame_ms = i % 6 == 0 ? 50.0 : i % 6 == 1 ? 16.7 : 33.3;
        c.frame(f);
        t += f.frame_ms;
        CHECK(!c.tick(t));
    }
    CHECK_EQ(c.level(), 0);
    CHECK_EQ(c.late_windows(), 0ull);
    CHECK(c.judder_pairs() == 3000 && c.late_frames() == 3000);
    CHECK(c.diag_fields().find(" judder=3000 ") != std::string::npos);
    // The same share of late frames without the catch-up frame is a real miss: it steps.
    Stable30Controller d;
    d.set_available(0x3f);
    double u = 0;
    for (int i = 0; i < 30 * 20; ++i) {
        Stable30Frame f;
        f.cpu_ms = 20;
        f.gpu_ms = 28;
        f.frame_ms = i % 6 == 0 ? 50.0 : 33.3;
        d.frame(f);
        u += f.frame_ms;
        d.tick(u);
    }
    CHECK(d.steps_down() >= 1);
}

TEST(one_very_bad_window_steps_at_once_and_the_cooldown_spaces_changes) {
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    std::vector<double> at;
    for (int i = 0; i < 280; ++i) {
        Stable30Frame f;
        f.frame_ms = 50;
        f.cpu_ms = 20;
        f.gpu_ms = 45;
        c.frame(f);
        t += 50;
        if (c.tick(t)) at.push_back(t);
    }
    CHECK_EQ(at.size(), 5u);
    CHECK(at[0] <= 1100);   // the first window
    for (std::size_t i = 1; i < at.size(); ++i) CHECK(at[i] - at[i - 1] >= c.config().cooldown_ms);
}

TEST(windows_outside_gameplay_decide_nothing_and_reset_keeps_the_counters) {
    Stable30Controller c;
    c.set_available(0x3f);
    double t = 0;
    for (int i = 0; i < 200; ++i) {   // a loading screen: two very late frames a second
        Stable30Frame f;
        f.frame_ms = 500;
        f.gpu_ms = 40;
        c.frame(f);
        t += 500;
        CHECK(!c.tick(t));
    }
    CHECK_EQ(c.level(), 0);
    CHECK_EQ(c.windows(), 0ull);
    Console con;
    con.load = 4.0;
    play(c, con, quality_like(), 0.75, 20, &t);
    CHECK(c.level() >= 3);
    const int downs = c.steps_down();
    const double at0 = c.time_at_ms(0);
    c.reset();
    CHECK_EQ(c.level(), 0);
    CHECK_EQ(c.steps_down(), downs);
    CHECK_NEAR(c.time_at_ms(0), at0, 1e-9);
    CHECK(c.level_times().rfind("0:", 0) == 0 && c.level_times().find(",5:") != std::string::npos);
    CHECK(c.diag_fields().rfind("level=0 time_s=0:", 0) == 0);
    CHECK(c.diag_fields().find(" down=" + std::to_string(downs) + " up=0 ") != std::string::npos);
    CHECK(std::string(c.level_name()) == "preset");
}

TEST(the_level_in_force_reaches_the_under30_lines) {
    CHECK_EQ(g_stable30_level.load(), -1);   // nobody published: UNDER30 prints level=-
    Stable30Controller c;
    c.set_available(stable30_available(quality_like(), 0.75));
    stable30_publish_level(true, c.level());
    CHECK_EQ(g_stable30_level.load(), 0);
    Console con;
    con.load = 1.85;
    double t = 0;
    while (t < 30000) {
        const Stable30Frame f = con.frame(stable30_apply(quality_like(), c.level(), 0.75));
        t += f.frame_ms;
        c.frame(f);
        if (c.tick(t)) {
            stable30_publish_level(true, c.level());
            CHECK_EQ(g_stable30_level.load(), c.level());
        }
    }
    CHECK_EQ(g_stable30_level.load(), 3);
    stable30_publish_level(false, c.level());   // the mode turned off
    CHECK_EQ(g_stable30_level.load(), -1);
    CHECK_EQ(stable30_published_level(true, 5), 5);
}

TEST_MAIN("stable30")
