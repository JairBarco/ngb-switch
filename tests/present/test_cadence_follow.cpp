// SPDX-License-Identifier: GPL-3.0-or-later
// present::CadenceFollow: the presenter's swap interval follows the game's own 60 / 30 cadence, with hysteresis.
// Synthetic flip streams only.
#define NGB_TEST_NAME "cadence_follow"
#include "../platform/check.hpp"

#include <cstdint>

#include "../../src/present/cadence_follow.hpp"

using ngb::present::CadenceFollow;

namespace {
// Plays `seconds` of presenter cycles (one per display vblank at interval one, one per two at interval two) with the game
// flipping `fps` times a second. Returns the changes of interval.
int play(CadenceFollow& c, double* t, double seconds, double fps) {
    int changes = 0;
    double owed = 0;
    const double end = *t + seconds * 1000.0;
    while (*t < end) {
        const double step = c.interval() * (1000.0 / 60.0);
        *t += step;
        owed += fps * step / 1000.0;
        const std::uint64_t n = static_cast<std::uint64_t>(owed);
        owed -= static_cast<double>(n);
        if (c.update(*t, n)) ++changes;
    }
    return changes;
}
}  // namespace

TEST(off_by_default_never_changes) {
    CadenceFollow c;
    double t = 0;
    CHECK(play(c, &t, 30, 30) == 0);
    CHECK(c.interval() == 1 && !c.enabled());
}

TEST(follows_the_game_to_30_and_back_to_60) {
    CadenceFollow c;
    c.set_enabled(true);
    double t = 0;
    CHECK(play(c, &t, 5, 60) == 0);
    CHECK(c.interval() == 1);
    const double t0 = t;
    CHECK(play(c, &t, 10, 30) == 1);       // one change, about two windows in
    CHECK(c.interval() == 2);
    CHECK(play(c, &t, 60, 30) == 0);       // and it stays: an even 30
    (void)t0;
    CHECK(play(c, &t, 10, 60) == 1);       // the game is back at 60: one window, after the dwell
    CHECK(c.interval() == 1);
    CHECK(c.changes() == 2 && c.bounces() == 0);
}

TEST(the_step_to_30_needs_two_windows_in_a_row) {
    CadenceFollow c;
    c.set_enabled(true);
    double t = 0;
    play(c, &t, 5, 60);
    CHECK(play(c, &t, 1.5, 30) == 0);      // a short dip
    CHECK(play(c, &t, 5, 60) == 0);
    CHECK(c.interval() == 1);
}

TEST(loading_and_stalls_decide_nothing) {
    CadenceFollow c;
    c.set_enabled(true);
    double t = 0;
    play(c, &t, 5, 30);
    CHECK(c.interval() == 2);
    CHECK(play(c, &t, 20, 5) == 0);        // a loading screen at 5 flips a second: outside both bands
    CHECK(play(c, &t, 20, 0) == 0);        // a frozen image
    CHECK(play(c, &t, 20, 43) == 0);       // between the bands
    CHECK(c.interval() == 2);
    CadenceFollow d;
    d.set_enabled(true);
    double u = 0;
    CHECK(play(d, &u, 30, 12) == 0);
    CHECK(d.interval() == 1);
}

TEST(a_scene_at_the_edge_settles_at_30) {
    // The game returns to 60 for two seconds, then falls back to 30 for eight, over and over (the light probe of the
    // game-speed controller on a GPU-bound scene). Each bounce doubles the time at 60 the next step up needs.
    CadenceFollow c;
    c.set_enabled(true);
    double t = 0;
    play(c, &t, 5, 30);
    int changes = 0;
    for (int i = 0; i < 30; ++i) {
        changes += play(c, &t, 2, 60);
        changes += play(c, &t, 8, 30);
    }
    CHECK(c.interval() == 2);
    CHECK(changes <= 4);                   // 300 s of probing: one or two round trips, then none
    CHECK(c.bounces() >= 1 && c.need_one_windows() >= 4);
    // A scene that really is light again still gets back to 60.
    CHECK(play(c, &t, 30, 60) == 1);
    CHECK(c.interval() == 1);
}

TEST(changes_are_spaced_by_the_dwell_and_reset_goes_back_to_one) {
    CadenceFollow c;
    c.set_enabled(true);
    double t = 0;
    play(c, &t, 2.2, 30);
    CHECK(c.interval() == 2);
    CHECK(play(c, &t, 2.0, 60) == 0);      // inside the 3 s dwell
    CHECK(play(c, &t, 2.0, 60) == 1);
    c.reset();
    CHECK(c.interval() == 1);
    play(c, &t, 5, 30);
    CHECK(c.interval() == 2);
    c.reset();                             // the menu opened
    CHECK(c.interval() == 1);
}
