// SPDX-License-Identifier: GPL-3.0-or-later
// GameSpeed (ADR 0040) against a synthetic title: a frame loop that runs the tick count it finds in "guest memory",
// costs a fixed wall time per frame, flips, and waits for the next vblank (two with interval two). Game speed = logic
// ticks per wall second / 60. No game data: three made-up variables at the configured addresses.
#include <cmath>
#include <cstdint>
#include <map>

#include "../platform/check.hpp"
#include "game_speed.hpp"

using namespace ngb::rt;

namespace {
// Made-up addresses for the synthetic title (the real ones live in the local annotation set only).
GameSpeedConfig cfg_for(GameSpeedMode m) {
    GameSpeedConfig c;
    c.mode = m;
    c.ticks_addr = 0x1000;
    c.ran_addr = 0x1004;
    c.present_addr = 0x2000;
    return c;
}

struct Title {
    std::map<uint32_t, uint32_t> mem;
    GameSpeedConfig cfg;
    static uint32_t rd(void* u, uint32_t va) { return static_cast<Title*>(u)->mem[va]; }
    static void wr(void* u, uint32_t va, uint32_t v) { static_cast<Title*>(u)->mem[va] = v; }
};

struct Result {
    double speed = 0;     // ticks / (60 * wall s)
    double fps = 0;       // frames per wall second
    uint32_t ticks_end = 0, present_end = 0;
    GameSpeedStats st;
};

// Runs `secs` of wall time. cost_ms(frame) is the wall time a frame takes. title_req: a tick count the title itself
// writes at frame `req_at` (0: never).
bool g_two = false;          // interval two in effect for the frame cost_ms is asked about (GPU-hidden model)
bool g_backoff = false;      // GameSpeedConfig::down_backoff for the next run
uint64_t g_one_bursts = 0;   // runs of interval-one frames after an interval-two stretch, in the last run
bool g_steady = false;       // GameSpeedConfig::steady for the next run (the tests above it pin the debt controller)
bool g_light = true;         // GameSpeedConfig::light_down for the next run (rc10.1 default)
int g_last_two = -1;         // last frame that ran under interval two, in the last run
uint64_t g_two_ticks_at_one = 0;  // frames presented at interval one that ran 2+ ticks with a light cost (fast forward)

template <class Cost>
Result run(GameSpeedMode mode, double secs, Cost cost_ms, uint32_t title_req = 0, int req_at = 0) {
    Title t;
    GameSpeedConfig c = cfg_for(mode);
    c.down_backoff = g_backoff;
    c.steady = g_steady;
    c.light_down = g_light;
    g_one_bursts = 0;
    g_last_two = -1;
    g_two_ticks_at_one = 0;
    bool prev_two = false;
    t.mem[c.ticks_addr] = 1;
    t.mem[c.present_addr] = 7;
    GameSpeed gs(c);
    const int64_t P = c.period_ns;
    int64_t wall = 0, next_vblank = P;
    uint64_t flips = 0, ticks = 0;
    int64_t waited = 0;
    gs.on_vblank(flips, 0, 0, &Title::rd, &Title::wr, &t);
    int frame = 0;
    while (wall < static_cast<int64_t>(secs * 1e9)) {
        if (req_at && frame == req_at) t.mem[c.ticks_addr] = title_req;
        const uint32_t n = t.mem[c.ticks_addr];
        t.mem[c.ran_addr] = n;
        ticks += n;
        const int64_t start = wall;
        g_two = t.mem[c.present_addr] == 5;
        if (g_two) g_last_two = frame;
        if (prev_two && !g_two) ++g_one_bursts;
        prev_two = g_two;
        const double cms = cost_ms(frame);
        if (!g_two && n >= 2 && cms < 16.0) ++g_two_ticks_at_one;
        wall += static_cast<int64_t>(cms * 1e6);
        const int64_t frame_end = wall;
        ++flips;
        ++frame;
        // Present then wait: interval two (5) holds at least two vblanks from the frame's start, "or immediate" if late.
        const bool two = t.mem[c.present_addr] == 5;
        int64_t resume = next_vblank;
        while (resume < wall) resume += P;
        if (two)
            while (resume < start + 2 * P - P / 2) resume += P;
        // The real-time anchor sleeps the idle guest from the frame's end to its next vblank (slack).
        waited += resume - frame_end;
        // Every vblank up to the resume point reaches the controller (the guest is busy or idle in between).
        while (next_vblank <= resume) {
            gs.on_vblank(flips, next_vblank, waited, &Title::rd, &Title::wr, &t);
            next_vblank += P;
        }
        wall = resume;
    }
    Result r;
    r.speed = static_cast<double>(ticks) / (60.0 * static_cast<double>(wall) / 1e9);
    r.fps = static_cast<double>(flips) / (static_cast<double>(wall) / 1e9);
    r.ticks_end = t.mem[c.ticks_addr];
    r.present_end = t.mem[c.present_addr];
    r.st = gs.stats();
    return r;
}
}  // namespace

TEST(slow_motion_without_it_full_speed_with_it) {
    // rc4's first mission: about 32 ms of wall time per frame.
    const Result off = run(GameSpeedMode::Off, 20, [](int) { return 31.0; });
    CHECK(off.speed > 0.45 && off.speed < 0.55);         // one tick per two vblanks: slow motion
    CHECK(off.st.writes == 0);
    const Result m = run(GameSpeedMode::Measure, 20, [](int) { return 31.0; });
    CHECK(m.st.writes == 0 && m.st.frames > 500);
    CHECK(std::fabs(static_cast<double>(m.st.ticks) / m.st.frames - 1.0) < 1e-9);
    const Result a = run(GameSpeedMode::Auto, 20, [](int) { return 31.0; });
    CHECK(a.speed > 0.98 && a.speed < 1.02);
    CHECK(a.fps > 29.5 && a.fps < 30.5);                 // exact 30: two vblanks per frame
    CHECK(a.ticks_end == 2);
    // 42 ms frames (2.5 periods; the harness throttle): every frame lands on the third vblank in this model, so 3 ticks
    // each, still real time (no overshoot).
    const Result h = run(GameSpeedMode::Auto, 20, [](int) { return 42.0; });
    CHECK(h.speed > 0.98 && h.speed < 1.02);
    CHECK(h.st.frames_by_ticks[2] > 300);
}

TEST(addresses_come_from_the_annotation_set) {
    GameSpeedConfig c;
    CHECK(c.down_backoff);         // rc7 default (NGB_GAME_SPEED_BACKOFF=0 turns it off)
    CHECK(!c.addresses_known());   // the repository holds none
    CHECK(cfg_for(GameSpeedMode::Auto).addresses_known());
}

TEST(steady_cadence_runs_a_steady_count_when_flips_are_seen_off_by_a_vblank) {
    // A 30 Hz cadence whose flips the controller sees alternately one vblank early and late (spans 1 and 3 periods):
    // still two ticks every frame, at real speed.
    Title t;
    GameSpeedConfig c = cfg_for(GameSpeedMode::Lock30);
    c.steady = false;   // the debt controller (NGB_GAME_SPEED_STEADY=0)
    t.mem[c.ticks_addr] = 1;
    GameSpeed gs(c);
    int64_t wall = 0;
    uint64_t flips = 0, ticks = 0;
    gs.on_vblank(0, 0, 0, &Title::rd, &Title::wr, &t);
    uint64_t twos = 0;
    for (int i = 0; i < 600; ++i) {
        const uint32_t n = t.mem[c.ticks_addr];
        t.mem[c.ran_addr] = n;
        ticks += n;
        if (i > 60 && n == 2) ++twos;
        wall += (i % 2 ? 3 : 1) * c.period_ns;
        gs.on_vblank(++flips, wall, 0, &Title::rd, &Title::wr, &t);
    }
    CHECK(twos >= 535);
    const double speed = static_cast<double>(ticks) / (60.0 * wall / 1e9);
    CHECK(speed > 0.98 && speed < 1.02);
}

TEST(sixty_stays_sixty) {
    const Result a = run(GameSpeedMode::Auto, 10, [](int) { return 12.0; });
    CHECK(a.speed > 0.99 && a.speed < 1.01 && a.fps > 59.5);
    CHECK(a.st.writes == 0 && a.ticks_end == 1);
    // An 18 ms frame now and then: the vblank it missed is caught up with one 2-tick frame; the cadence stays at 60
    // (interval one) and the speed at 100 %.
    const Result j = run(GameSpeedMode::Auto, 10, [](int f) { return f % 7 == 0 ? 18.0 : 12.0; });
    CHECK(j.speed > 0.98 && j.speed < 1.02);
    CHECK(j.present_end != 5);
}

TEST(frames_over_two_periods_stay_at_interval_one) {
    // 38 ms frames (the throttled harness): interval two would hold them to a third vblank; interval one presents them
    // when done, and the tick count keeps the speed.
    const Result a = run(GameSpeedMode::Auto, 20, [](int) { return 38.0; });
    CHECK(a.present_end != 5);
    CHECK(a.speed > 0.97 && a.speed < 1.03);
}

TEST(below_thirty_catches_up_and_caps) {
    const Result a = run(GameSpeedMode::Auto, 20, [](int) { return 48.0; });   // ~20 fps scene
    CHECK(a.speed > 0.97 && a.speed < 1.03);
    CHECK(a.ticks_end >= 2 && a.ticks_end <= 4 && a.present_end != 5);   // 48 ms frames: interval one
    const Result s = run(GameSpeedMode::Auto, 20, [](int) { return 190.0; });  // the rc4 5 fps scene
    CHECK(s.ticks_end == 4);                                                    // capped: no spiral
    CHECK(s.speed > 0.3 && s.speed < 0.4);                                      // slower, but 4x the old speed
}

TEST(steady_count_does_not_alternate) {
    // 42 ms frames (2.5 periods): the debt runs 2 and 3 in turn; steady holds one count.
    const Result a = run(GameSpeedMode::Auto, 20, [](int) { return 42.0; });
    CHECK(a.st.frames_by_ticks[1] > 0 && a.st.frames_by_ticks[2] > 0);
    g_steady = true;
    const Result s = run(GameSpeedMode::Auto, 20, [](int) { return 42.0; });
    g_steady = false;
    const uint64_t two = s.st.frames_by_ticks[1], three = s.st.frames_by_ticks[2];
    CHECK((two < 40) != (three < 40));   // after the first frames, one count only
    CHECK(s.speed > 0.7 && s.speed < 1.3);
}

TEST(steady_default_keeps_game_speed) {
    // The default (rc10): on the vblank grid frames take whole periods, so a steady count loses little game time.
    CHECK(GameSpeedConfig{}.steady);
    g_steady = true;
    for (double ms : {16.0, 20.0, 32.0, 42.0, 60.0}) {
        const Result r = run(GameSpeedMode::Auto, 30, [ms](int) { return ms; });
        CHECK(r.speed > 0.94 && r.speed < 1.02);
    }
    g_steady = false;
}

TEST(steps_back_down_after_the_heavy_part) {
    // 300 heavy frames, then light ones: back to 1 tick after the hysteresis.
    const Result a = run(GameSpeedMode::Auto, 30, [](int f) { return f < 300 ? 31.0 : 10.0; });
    CHECK(a.ticks_end == 1);
    CHECK(a.st.frames_by_ticks[0] > 0 && a.st.frames_by_ticks[1] > 250);
    CHECK(a.speed > 0.97 && a.speed < 1.03);
}

TEST(gpu_hidden_by_interval_two_cycles_without_backoff_and_settles_with_it) {
    // A GPU-bound scene: under interval two the GPU work hides behind the guest's lead and frames measure 13 ms (under
    // 0.85 of a period); at interval one the GPU cost shows (21 ms frames). Without the backoff the controller leaves
    // interval two every down_frames frames and comes back two frames later (the host gpu:19:23 limit cycle); with it
    // the step down is tried less and less often, and game time stays on real time either way.
    auto cost = [](int) { return g_two ? 13.0 : 21.0; };
    g_backoff = false;
    const Result a = run(GameSpeedMode::Auto, 60, cost);
    const uint64_t cycles = g_one_bursts;
    g_backoff = true;
    const Result b = run(GameSpeedMode::Auto, 60, cost);
    const uint64_t settled = g_one_bursts;
    g_backoff = false;
    CHECK(cycles >= 20);                 // about one every 47 frames over 1,800
    CHECK(settled <= 8);                 // 45, 90, 180, 360, 360 ... frames apart
    CHECK(settled * 3 <= cycles);
    CHECK(b.st.backoffs >= 3 && b.st.down_need == 360);
    CHECK(b.st.frames_at_need[3] > b.st.frames_at_need[0]);   // most of the run at the cap
    CHECK(a.st.frames_at_need[0] + a.st.frames_at_need[3] == 0);   // backoff off: not counted
    CHECK(a.speed > 0.97 && a.speed < 1.03);
    CHECK(b.speed > 0.97 && b.speed < 1.03);
    // The backoff resets once interval one holds: a scene that really is light again goes back to 60.
    g_backoff = true;
    const Result c = run(GameSpeedMode::Auto, 90, [](int f) { return f < 1500 ? (g_two ? 13.0 : 21.0) : 10.0; });
    g_backoff = false;
    CHECK(c.present_end != 5 && c.ticks_end == 1);
}

TEST(lock30_and_title_requests) {
    const Result l = run(GameSpeedMode::Lock30, 10, [](int) { return 10.0; });
    CHECK(l.ticks_end == 2 && l.speed > 0.98 && l.speed < 1.02 && l.fps < 30.5);
    // The title asks for two ticks itself (its own 30 fps scene) while the game could run at 60: kept.
    const Result t = run(GameSpeedMode::Auto, 10, [](int) { return 10.0; }, 2, 100);
    CHECK(t.ticks_end == 2);
    CHECK(t.st.title_requests == 1);
    // A count above 2 that the title puts back (one of ours it saved) is not a request: speed stays real time.
    const Result r = run(GameSpeedMode::Auto, 20, [](int) { return 10.0; }, 4, 100);
    CHECK(r.st.title_requests == 0 && r.speed > 0.97 && r.speed < 1.03);
}

TEST(mode_change_gives_the_title_its_count_back) {
    Title t;
    GameSpeedConfig c = cfg_for(GameSpeedMode::Lock30);
    c.steady = false;   // the debt controller (NGB_GAME_SPEED_STEADY=0)
    t.mem[c.ticks_addr] = 1;
    t.mem[c.present_addr] = 7;
    GameSpeed gs(c);
    uint64_t flips = 0;
    int64_t wall = 0;
    gs.on_vblank(flips, wall, 0, &Title::rd, &Title::wr, &t);
    for (int i = 0; i < 10; ++i) {
        t.mem[c.ran_addr] = t.mem[c.ticks_addr];
        wall += 2 * c.period_ns;
        gs.on_vblank(++flips, wall, 0, &Title::rd, &Title::wr, &t);
    }
    CHECK(t.mem[c.ticks_addr] == 2 && t.mem[c.present_addr] == 5);
    gs.set_mode(GameSpeedMode::Measure, &Title::wr, &t);
    CHECK(t.mem[c.ticks_addr] == 1 && t.mem[c.present_addr] == 4);
    const uint64_t w = gs.stats().writes;
    for (int i = 0; i < 10; ++i) {
        wall += 3 * c.period_ns;
        gs.on_vblank(++flips, wall, 0, &Title::rd, &Title::wr, &t);
    }
    CHECK(gs.stats().writes == w && t.mem[c.ticks_addr] == 1);   // measuring only
}

// ---- rc10.1: light scenes back to 60 quickly, without oscillation ------------------------------------------------------

TEST(rc10_1_light_scene_returns_to_sixty_quickly_after_a_maxed_backoff) {
    // 60 s of a GPU-bound scene that hides behind interval two (the backoff climbs to 360 frames), then a menu: 6 ms frames.
    constexpr int kHeavy = 1800;
    auto cost = [](int f) { return f < kHeavy ? (g_two ? 13.0 : 21.0) : 6.0; };
    g_backoff = true;
    g_light = false;
    const Result old = run(GameSpeedMode::Auto, 90, cost);
    const int old_wait = g_last_two;
    g_light = true;
    const Result now = run(GameSpeedMode::Auto, 90, cost);
    const int now_wait = g_last_two;
    g_backoff = false;
    CHECK(old.st.down_need >= 180 || old.st.backoffs >= 3);
    // The first heavy frame index is kHeavy; under interval two the menu needs about light_frames frames (2/3 s at 30).
    CHECK(old_wait - kHeavy >= 150);              // rc10: up to 360 frames (12 s) at 30 in the menu
    CHECK(now_wait - kHeavy <= 30);               // rc10.1: back to 60 within a second
    CHECK(now.present_end != 5 && now.ticks_end == 1);
    CHECK(now.st.light_downs >= 1);
    CHECK(now.speed > 0.97 && now.speed < 1.03);
}

TEST(rc10_1_hidden_gpu_scene_keeps_the_backoff_and_does_not_oscillate) {
    // 13 ms under interval two is above the light band (60 % = 10 ms): the light path never fires, the rc7 backoff rules.
    auto hidden = [](int) { return g_two ? 13.0 : 21.0; };
    g_backoff = true;
    const Result a = run(GameSpeedMode::Auto, 60, hidden);
    const uint64_t bursts = g_one_bursts;
    CHECK(a.st.light_downs == 0 && bursts <= 8);
    // A worse case: 8 ms under interval two (inside the light band) but 21 ms at interval one. The light step down bounces,
    // then rests 300, 600, 1200 ... frames: a handful of tries a minute, not one every second.
    auto deep = [](int) { return g_two ? 8.0 : 21.0; };
    const Result b = run(GameSpeedMode::Auto, 120, deep);
    const uint64_t deep_bursts = g_one_bursts;
    g_backoff = false;
    CHECK(b.st.light_bounces >= 1);
    CHECK(b.st.light_downs <= b.st.light_bounces + 1);
    CHECK(deep_bursts <= 16);                      // about 3,600 frames at 30: one try every 200+ frames on average
    CHECK(b.speed > 0.97 && b.speed < 1.03);
}

TEST(rc10_1_middle_band_is_hysteresis_not_a_quick_step) {
    // 12 ms under interval two (between 60 % and 85 % of a period): the normal rule, down_frames in a row, as before.
    g_backoff = true;
    const Result r = run(GameSpeedMode::Auto, 30, [](int f) { return f < 300 ? 31.0 : 12.0; });
    g_backoff = false;
    CHECK(r.st.light_downs == 0);
    CHECK(r.present_end != 5 && r.ticks_end == 1);
}

TEST(rc10_1_steady_count_follows_a_cadence_change_at_once) {
    // Steady default (#285): stepping back to 60 used to keep 2 ticks for ~35 frames (fast forward), stepping to 30 kept 1
    // (slow motion). The count now changes with the cadence.
    g_steady = true;
    g_backoff = true;
    const Result down = run(GameSpeedMode::Auto, 30, [](int f) { return f < 300 ? 31.0 : 6.0; });
    const uint64_t fast = g_two_ticks_at_one;
    const Result up = run(GameSpeedMode::Auto, 30, [](int f) { return f < 600 ? 6.0 : 31.0; });
    g_steady = false;
    g_backoff = false;
    CHECK(fast <= 2);
    CHECK(down.ticks_end == 1 && down.present_end != 5);
    CHECK(down.speed > 0.98 && down.speed < 1.02);
    CHECK(up.ticks_end == 2);
    CHECK(up.speed > 0.98 && up.speed < 1.02);
    CHECK(GameSpeedConfig{}.light_down && GameSpeedConfig{}.light_pct == 60);
}

TEST(rc11_wake_from_sleep_gap_is_not_caught_up_as_fast_forward) {
    // Sleep / HOME: the monotonic wall clock can jump by minutes between two flips. One frame owes max_ticks at most (the
    // debt already caps it); the smoothed period must not take the raw gap either, or the steady count would sit at the cap
    // for dozens of frames after the wake (fast forward at 4x).
    for (const double gap_s : {5.0, 40.0, 600.0, 7200.0}) {
        Title t;
        GameSpeedConfig c = cfg_for(GameSpeedMode::Auto);
        c.steady = true;
        c.down_backoff = true;
        t.mem[c.ticks_addr] = 1;
        GameSpeed gs(c);
        int64_t wall = 0;
        uint64_t flips = 0;
        gs.on_vblank(0, 0, 0, &Title::rd, &Title::wr, &t);
        uint32_t worst_after = 0;
        uint64_t extra_ticks = 0;
        for (int i = 0; i < 400; ++i) {
            const uint32_t n = t.mem[c.ticks_addr];
            t.mem[c.ran_addr] = n;
            if (i > 200) { worst_after = n > worst_after ? n : worst_after; extra_ticks += n - 1; }
            wall += (i == 200 ? static_cast<int64_t>(gap_s * 1e9) : c.period_ns);
            gs.on_vblank(++flips, wall, 0, &Title::rd, &Title::wr, &t);
        }
        CHECK(worst_after <= 1);        // 60 fps scene: one tick per frame right after the wake
        CHECK(extra_ticks == 0);
    }
}
