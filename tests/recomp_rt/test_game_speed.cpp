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
template <class Cost>
Result run(GameSpeedMode mode, double secs, Cost cost_ms, uint32_t title_req = 0, int req_at = 0) {
    Title t;
    GameSpeedConfig c = cfg_for(mode);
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
        wall += static_cast<int64_t>(cost_ms(frame) * 1e6);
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
    CHECK(!c.addresses_known());   // the repository holds none
    CHECK(cfg_for(GameSpeedMode::Auto).addresses_known());
}

TEST(steady_cadence_runs_a_steady_count_when_flips_are_seen_off_by_a_vblank) {
    // A 30 Hz cadence whose flips the controller sees alternately one vblank early and late (spans 1 and 3 periods):
    // still two ticks every frame, at real speed.
    Title t;
    GameSpeedConfig c = cfg_for(GameSpeedMode::Lock30);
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

TEST(steps_back_down_after_the_heavy_part) {
    // 300 heavy frames, then light ones: back to 1 tick after the hysteresis.
    const Result a = run(GameSpeedMode::Auto, 30, [](int f) { return f < 300 ? 31.0 : 10.0; });
    CHECK(a.ticks_end == 1);
    CHECK(a.st.frames_by_ticks[0] > 0 && a.st.frames_by_ticks[1] > 250);
    CHECK(a.speed > 0.97 && a.speed < 1.03);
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
