// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/movie_cap.hpp: the render scale is capped at the panel's size while a movie plays, with hysteresis.
#include "../../src/gfx/movie_cap.hpp"
#include "test_util.hpp"

using namespace ngb::gfx;

TEST(gameplay_never_caps) {
    MovieCap c;
    for (int i = 0; i < 200; ++i) CHECK(!c.update(0, 15));
    for (int i = 0; i < 200; ++i) CHECK(!c.update(2, 30));   // an in-game screen showing a clip now and then
    CHECK(!c.active());
    CHECK_NEAR(c.apply(2.25, 720), 2.25, 1e-9);
}

TEST(a_movie_caps_after_two_windows_and_lifts_after_two) {
    MovieCap c;
    CHECK(!c.update(15, 28));          // 30 fps movie, 55 flips a second: half a second
    CHECK(c.update(15, 28));
    CHECK(c.active());
    CHECK_NEAR(c.apply(2.25, 720), 1.5, 1e-9);     // handheld: the panel's 720 lines
    CHECK_NEAR(c.apply(2.25, 1080), 2.25, 1e-9);   // docked: already the panel's size
    CHECK_NEAR(c.apply(1.0, 720), 1.0, 1e-9);      // never raises a scale
    CHECK_NEAR(c.apply(0.75, 720), 0.75, 1e-9);
    for (int i = 0; i < 100; ++i) CHECK(!c.update(15, 30));
    CHECK(!c.update(0, 30));           // one window without (a cut, a fade)
    CHECK(!c.update(15, 30));
    CHECK(c.active());
    CHECK(!c.update(0, 30));
    CHECK(c.update(0, 30));
    CHECK(!c.active());
    CHECK_EQ(c.changes(), 2u);
    CHECK_NEAR(c.apply(2.25, 720), 2.25, 1e-9);
}

TEST(off_and_unknown_panel_change_nothing) {
    MovieCap c;
    c.set_enabled(false);
    for (int i = 0; i < 10; ++i) CHECK(!c.update(15, 30));
    CHECK(!c.active());
    MovieCap d;
    d.update(15, 30);
    d.update(15, 30);
    CHECK(d.active());
    CHECK_NEAR(d.apply(2.25, 0), 2.25, 1e-9);
    d.set_enabled(false);
    CHECK(!d.active());
}

TEST_MAIN("movie_cap")
