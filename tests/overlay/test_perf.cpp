// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_perf"
#include "../platform/check.hpp"

#include <cmath>
#include <string>

#include "../../src/gfx/frame_pacer.hpp"
#include "../../src/overlay/perf_overlay.hpp"
#include "../../src/overlay/raster.hpp"

using namespace ngb::overlay;

TEST(empty_overlay_says_no_data) {
    PerfOverlay p;
    CHECK(p.size() == 0 && p.fps() == 0 && p.cpu_avg() == 0);
    DrawList d;
    p.draw(d, 1280, 720, Lang::En, false);
    std::string tmp, all;
    for (const DrawCmd& c : d.cmds) if (c.type == CmdType::Text) all += d.string_of(c, &tmp);
    CHECK(all == "no data yet");
    DrawList e;
    p.draw(e, 1280, 720, Lang::Es, false);
    all.clear();
    for (const DrawCmd& c : e.cmds) if (c.type == CmdType::Text) all += e.string_of(c, &tmp);
    CHECK(all == "sin datos aún");
}

TEST(averages_and_fps_use_the_recent_window) {
    PerfOverlay p;
    for (int i = 0; i < 100; ++i) p.push(PerfSample{50.0, 40, 45});   // old slow frames
    for (int i = 0; i < 30; ++i) p.push(PerfSample{16.6667, 8, 12});
    CHECK(std::fabs(p.fps() - 60.0) < 0.1);
    CHECK(std::fabs(p.cpu_avg() - 8.0) < 1e-9 && std::fabs(p.gpu_avg() - 12.0) < 1e-9);
    CHECK(p.size() == PerfOverlay::kGraphSamples);
    ngb::gfx::FrameStats st = p.stats();
    CHECK(st.count == 130 && st.max == 50.0);
    p.clear();
    CHECK(p.size() == 0 && p.stats().count == 0);
}

TEST(percentiles_come_from_the_gfx_history) {
    PerfOverlay p;
    for (int i = 0; i < 99; ++i) p.push(PerfSample{16.7, 8, 8});
    p.push(PerfSample{80.0, 8, 8});
    ngb::gfx::FrameStats st = p.stats();
    CHECK(st.over_50 == 1 && st.over_33 == 1);
    CHECK(st.p95 == 16.7 && st.p99 == 16.7);   // nearest rank: the single 80 ms spike is the 100th percentile only
    CHECK(st.p50 == 16.7);
}

TEST(pacer_counters_and_rate_mode_are_shown) {
    ngb::gfx::PacerConfig cfg;
    cfg.rate = ngb::gfx::RateMode::PresentCap30;
    ngb::gfx::FramePacer pacer(cfg);
    PerfOverlay p;
    p.push(PerfSample{33.3, 14, 20});
    p.set_pacer(pacer);
    CHECK(p.late_frames() == pacer.late_frames());
    p.set_pacer_counters(7, 100, ngb::gfx::RateMode::FullSpeed30);
    CHECK(p.late_frames() == 7);
    DrawList d;
    p.draw(d, 1280, 720, Lang::En, false);
    std::string tmp, all;
    for (const DrawCmd& c : d.cmds) if (c.type == CmdType::Text) all += d.string_of(c, &tmp) + "|";
    CHECK(all.find("late 7") != std::string::npos);
    CHECK(all.find("mode 30 2-tick") != std::string::npos);
    CHECK(all.find("FPS 30.0") != std::string::npos);
    CHECK(all.find("CPU 14.0 ms") != std::string::npos && all.find("GPU 20.0 ms") != std::string::npos);
}

TEST(graph_has_one_bar_per_sample_with_threshold_colours) {
    PerfOverlay p;
    for (int i = 0; i < 10; ++i) p.push(PerfSample{16.7, 8, 8});
    p.push(PerfSample{33.3, 8, 8});
    p.push(PerfSample{70.0, 8, 8});
    DrawList d;
    p.draw(d, 1280, 720, Lang::En, false, 2);
    int green = 0, yellow = 0, red = 0;
    const int sw = 48 * 8 * 2 / 120;
    for (const DrawCmd& c : d.cmds) {
        if (c.type != CmdType::Rect || c.w != sw) continue;
        if (c.color == frame_time_color(16.7, false)) ++green;
        else if (c.color == frame_time_color(33.3, false)) ++yellow;
        else if (c.color == frame_time_color(70.0, false)) ++red;
    }
    CHECK(green >= 10 && yellow >= 1 && red >= 1);
    CHECK(frame_time_color(17.5, false) == frame_time_color(10, false));
    CHECK(frame_time_color(17.6, false) == frame_time_color(33.3, false));
    CHECK(frame_time_color(34.6, false) == frame_time_color(100, false));
    CHECK(!(frame_time_color(10, false) == frame_time_color(10, true)));
}

TEST(drawing_stays_inside_the_panel_and_does_not_grow) {
    PerfOverlay p;
    for (int i = 0; i < 1000; ++i) p.push(PerfSample{16.7 + (i % 9), 8.0, 9.0});
    CHECK(p.size() == PerfOverlay::kGraphSamples);
    DrawList d;
    p.draw(d, 1920, 1080, Lang::En, false);   // scale 2 picked automatically
    int maxx = 0, maxy = 0;
    for (const DrawCmd& c : d.cmds) {
        if (c.type != CmdType::Rect) continue;
        if (c.x + c.w > maxx) maxx = c.x + c.w;
        if (c.y + c.h > maxy) maxy = c.y + c.h;
    }
    CHECK(maxx < 800 && maxy < 400);
    Image img(1920, 1080);
    render(d, img);   // no crash on a large surface
    DrawList tiny;
    p.draw(tiny, 100, 60, Lang::En, true);
    Image small(100, 60);
    render(tiny, small);
}
