// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/under30.hpp: the UNDER30 diag numbers (docs/perf/UNDER30.md). The synthetic sequence and its expected lines
// are the same as in tools/tests/test_under30.py (scripts/under30-from-fliplog), so the two stay one definition.
#include "../../src/gfx/under30.hpp"

#include <cstring>
#include <utility>
#include <vector>

#include "test_util.hpp"

using ngb::gfx::Under30;

namespace {
struct Seg {
    int cls, n;
    std::int64_t base, jit;
    int judder_every;
};
// loading 3 s at 10 fps; gameplay 25 s at 30 fps with a 3+1 vblank pair every 40 frames; gameplay 12 s at 25 fps; menu
// 12 s at 60 fps; one 5 s gap; gameplay 15 s at 30 fps; movie 11 s.
const Seg kSegs[] = {{Under30::kLoading, 30, 100000, 0, 0}, {Under30::kGameplay, 750, 33333, 400, 40},
                     {Under30::kGameplay, 300, 40000, 400, 0}, {Under30::kMenu, 720, 16667, 200, 0},
                     {Under30::kGameplay, 1, 5000000, 0, 0}, {Under30::kGameplay, 450, 33333, 300, 0},
                     {Under30::kMovie, 330, 33367, 100, 0}};

std::vector<std::pair<std::int64_t, int>> synthetic() {
    std::int64_t t = 1000000;
    std::uint64_t x = 12345;
    std::vector<std::pair<std::int64_t, int>> out{{t, kSegs[0].cls}};
    for (const Seg& s : kSegs) {
        for (int k = 0; k < s.n; ++k) {
            std::int64_t dt;
            if (s.judder_every && k % s.judder_every == s.judder_every - 2) dt = 50000;
            else if (s.judder_every && k % s.judder_every == s.judder_every - 1) dt = 16667;
            else if (s.jit) {
                x = x * 6364136223846793005ull + 1442695040888963407ull;
                dt = s.base + static_cast<std::int64_t>((x >> 33) % static_cast<std::uint64_t>(2 * s.jit + 1)) - s.jit;
            } else dt = s.base;
            t += dt;
            out.push_back({t, s.cls});
        }
    }
    return out;
}

// scripts/under30-from-fliplog's driver: a run of rows of one class is one profiler scene.
void drive(Under30& u, bool classes) {
    int open = -1;
    for (const auto& r : synthetic()) {
        if (classes && open >= 0 && r.second != open) u.close_scene(open);
        open = r.second;
        u.flip(r.first, classes);
    }
    if (classes && open >= 0) u.close_scene(open);
}

const char* const kExpected =
    "under30: cls=gameplay frames=1500 m1_pct=40.5 m1j_pct=78.8 p95_ms=40.7 p99_ms=50.0 win_under=1 win=2 judder_pm=20.77 judder=18 min=0.87 gaps=1 level=-\n"
    "under30: cls=fight frames=0 class=n/a why=no_signal\n"
    "under30: cls=menu frames=720 m1_pct=100.0 m1j_pct=100.0 p95_ms=16.8 p99_ms=16.8 win_under=0 win=1 judder_pm=0.00 judder=0 min=0.20 gaps=0 level=-\n"
    "under30: cls=movie frames=330 m1_pct=35.5 m1j_pct=100.0 p95_ms=33.1 p99_ms=33.1 win_under=0 win=0 judder_pm=0.00 judder=0 min=0.18 gaps=0 level=-\n"
    "under30: cls=loading frames=30 m1_pct=0.0 m1j_pct=0.0 p95_ms=98.8 p99_ms=98.8 win_under=0 win=0 judder_pm=0.00 judder=0 min=0.05 gaps=0 level=-\n"
    "under30: cls=all frames=2580 m1_pct=56.0 m1j_pct=86.5 p95_ms=40.7 p99_ms=98.8 win_under=3 win=7 judder_pm=13.84 judder=18 min=1.30 gaps=1 win_mixed=4 level=-\n";
}  // namespace

TEST(synthetic_sequence_matches_the_offline_script) {
    ngb::gfx::set_stable30_level(-1);
    Under30 u;
    drive(u, true);
    const std::string got = u.lines("under30: ", true);
    CHECK_MSG(got == kExpected, "\n" + got);
}

TEST(without_profiler_only_all_has_numbers) {
    Under30 u;
    drive(u, false);
    const std::string got = u.lines("UNDER30 ", false);
    CHECK(got.find("UNDER30 cls=gameplay frames=0 class=n/a why=profiler_off\n") == 0);
    CHECK(got.find("UNDER30 cls=all frames=2580 m1_pct=56.0 m1j_pct=86.5 p95_ms=40.7 p99_ms=98.8 win_under=3 win=7 judder_pm=13.84 "
                   "judder=18 min=1.30 gaps=1 win_mixed=0 level=-\n") != std::string::npos);
}

TEST(fight_route_reports_gameplay_frames_as_fight) {
    Under30 u;
    drive(u, true);
    const std::string got = u.lines("under30: ", true, true);
    CHECK(got.find("under30: cls=gameplay frames=0 class=n/a why=fight_route\n") == 0);
    CHECK(got.find("under30: cls=fight frames=1500 m1_pct=40.5 m1j_pct=78.8 p95_ms=40.7 ") != std::string::npos);
    Under30 v;   // no profiler: the fight line takes the all class
    drive(v, false);
    CHECK(v.lines("under30: ", false, true).find("under30: cls=fight frames=2580 m1_pct=56.0 m1j_pct=86.5 ") != std::string::npos);
}

TEST(steady_30_fps_is_all_within_budget) {
    Under30 u;
    std::int64_t t = 0;
    for (int i = 0; i <= 900; ++i, t += 33333) u.flip(t, false);   // 900 intervals = 30 s
    const Under30::Stats s = u.stats(Under30::kAll);
    CHECK_EQ(s.frames, 900u);
    CHECK_EQ(s.ok, 900u);
    CHECK_EQ(s.ok_strict, 900u);
    CHECK_EQ(s.win, 2u);         // a window closes at >= 10 s of frame time: 301 frames (30.0 fps), so 900 make two
    CHECK_EQ(s.win_under, 0u);
    CHECK_EQ(s.judder, 0u);
    CHECK_NEAR(s.percentile(95), 33.3, 0.6);
}

TEST(judder_pairs_do_not_overlap) {
    Under30 u;
    const std::int64_t dts[] = {50000, 16667, 50000, 16667, 33333, 16667, 50000, 50000};
    std::int64_t t = 0;
    u.flip(t, false);
    for (std::int64_t d : dts) u.flip(t += d, false);
    // (3,1) (3,1) then 2, (1,3), 3: three pairs
    CHECK_EQ(u.stats(Under30::kAll).judder, 3u);
}

TEST(window_under_29_5_fps) {
    Under30 u;
    std::int64_t t = 0;
    u.flip(t, false);
    for (int i = 0; i < 291; ++i) u.flip(t += 34400, false);   // 29.07 fps; 291 * 34.4 ms = 10.01 s
    CHECK_EQ(u.stats(Under30::kAll).win, 1u);
    CHECK_EQ(u.stats(Under30::kAll).win_under, 1u);
    CHECK_EQ(u.stats(Under30::kAll).ok, 0u);
}

TEST(gaps_and_note_gap_are_not_frames) {
    Under30 u;
    u.flip(0, false);
    u.flip(33333, false);
    u.flip(33333 + 3000000, false);   // 3 s: a gap
    u.note_gap();
    u.flip(33333 + 3000000 + 60000000, false);   // the menu was open for a minute
    u.flip(33333 + 3000000 + 60000000 + 33333, false);
    const Under30::Stats s = u.stats(Under30::kAll);
    CHECK_EQ(s.frames, 2u);
    CHECK_EQ(s.gaps, 2u);
    CHECK_EQ(s.time_us, 66666u);
}

TEST(mixed_window_counts_for_no_class) {
    Under30 u;
    std::int64_t t = 0;
    u.flip(t, true);
    for (int i = 0; i < 150; ++i) u.flip(t += 33333, true);   // 5 s gameplay
    u.close_scene(Under30::kGameplay);
    for (int i = 0; i < 151; ++i) u.flip(t += 33333, true);   // 5 s loading: the 10 s window ends here
    u.close_scene(Under30::kLoading);
    CHECK_EQ(u.stats(Under30::kGameplay).win, 0u);
    CHECK_EQ(u.stats(Under30::kLoading).win, 0u);
    CHECK_EQ(u.stats(Under30::kAll).win, 1u);
    CHECK_EQ(u.mixed_windows(), 1u);
    CHECK_EQ(u.stats(Under30::kGameplay).frames, 150u);
    CHECK_EQ(u.stats(Under30::kLoading).frames, 151u);
}

TEST(stable30_level_time) {
    Under30 u;
    std::int64_t t = 0;
    u.flip(t, false);
    ngb::gfx::set_stable30_level(2);
    for (int i = 0; i < 60; ++i) u.flip(t += 33333, false);
    ngb::gfx::set_stable30_level(0);
    for (int i = 0; i < 30; ++i) u.flip(t += 33333, false);
    const std::string l = u.lines("", false);
    CHECK(l.find(" level=0:1.0,2:2.0\n") != std::string::npos);
    ngb::gfx::set_stable30_level(-1);
    Under30 v;
    CHECK(v.lines("", false).find("cls=all frames=0 m1_pct=0.0 m1j_pct=0.0 p95_ms=0.0 p99_ms=0.0 win_under=0 win=0 judder_pm=0.00 "
                                  "judder=0 min=0.00 gaps=0 win_mixed=0 level=-\n") != std::string::npos);
}

TEST(histogram_bins) {
    CHECK_EQ(Under30::bin(1.0), 0);
    CHECK_EQ(Under30::bin(1e9), Under30::kBins - 1);
    const int b = Under30::bin(33.333);
    CHECK(Under30::mid(b) > 32.5 && Under30::mid(b) < 34.2);
    CHECK_EQ(Under30::vblanks(33333), 2);
    CHECK_EQ(Under30::vblanks(41666), 2);
    CHECK_EQ(Under30::vblanks(41668), 3);
}

TEST_MAIN("under30")
