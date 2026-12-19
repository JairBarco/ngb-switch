// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-time readout and the Enhanced headroom gate over synthetic frames (ADR 0029), plus the reserved chord against any layout.
#define NGB_TEST_NAME "overlay_hud"
#include "helpers.hpp"

#include "../../src/overlay/frame_hud.hpp"
#include "../../src/overlay/overlay.hpp"
#include "../../src/platform/input_map.hpp"
#include "../../src/platform/settings_bridge.hpp"

using namespace ngb::overlay;
namespace st = ngb::settings;

static FrameHud steady(double ms, double work, int n = 600) {
    FrameHud h;
    for (int i = 0; i < n; ++i) h.push(FrameSample{ms, work});
    return h;
}

TEST(budgets_follow_the_fps_mode) {
    CHECK(frame_budget_ms(true) > 16.6 && frame_budget_ms(true) < 16.7);
    CHECK(frame_budget_ms(false) > 33.3 && frame_budget_ms(false) < 33.4);
}

TEST(verdict_over_budget_spikes_and_no_data) {
    const double b = frame_budget_ms(true);
    CHECK(steady(16.7, 0, 10).verdict(b) == HudVerdict::NoData);
    CHECK(steady(16.7, 0, 100).verdict(b) == HudVerdict::Ok);
    CHECK(steady(18.0, 0, 100).verdict(b) == HudVerdict::Over);       // 8 % over
    CHECK(steady(17.2, 0, 100).verdict(b) == HudVerdict::Ok);         // within 5 %
    FrameHud h = steady(16.7, 0, 100);
    for (int i = 0; i < 3; ++i) h.push(FrameSample{60.0, 0});
    for (int i = 0; i < 40; ++i) h.push(FrameSample{16.7, 0});      // the spikes left the 30-frame mean but not the 120 window
    CHECK(h.verdict(b) == HudVerdict::Spikes);
    CHECK(steady(33.4, 0, 100).verdict(frame_budget_ms(false)) == HudVerdict::Ok);
    CHECK(steady(33.4, 0, 100).verdict(b) == HudVerdict::Over);
}

TEST(game_rate_decides_the_verdict_not_the_presenter) {
    // rc4 console: the presenter held 16.7 ms while the game flipped 31 times a second; the readout said "within budget".
    const double b = frame_budget_ms(true);
    FrameHud h = steady(16.7, 10.0);
    CHECK(h.verdict(b) == HudVerdict::Ok && h.headroom_proven(b));
    h.set_game_fps(31.0);
    CHECK(h.verdict(b) == HudVerdict::Over);
    CHECK(!h.headroom_proven(b));
    CHECK(h.verdict(frame_budget_ms(false)) == HudVerdict::Ok);       // 32.3 ms against the 30 fps budget
    h.set_game_fps(0.0);                                               // the game stopped flipping (a 5 fps scene rounds down)
    CHECK(h.verdict(b) == HudVerdict::Over);
    h.set_game_fps(59.9);
    CHECK(h.verdict(b) == HudVerdict::Ok && h.headroom_proven(b));
    h.set_game_fps(-1);                                                // unknown: the presenter decides, as before
    CHECK(h.verdict(b) == HudVerdict::Ok);
    DrawList dl;
    h.set_game_fps(24.0);
    h.draw(dl, 1280, 720, Lang::En, false, b);
    CHECK(dl.text_pool.find("game 24.0 fps  41.7 ms") != std::string::npos);
    CHECK(dl.text_pool.find("display 16.7 ms  59.9 fps") != std::string::npos);
    // Game speed (ADR 0040): on the game line, and under 95 % it is Over even at the profile's rate.
    h.set_game_fps(30.0);
    h.set_game_speed(0.52);
    CHECK(h.verdict(frame_budget_ms(false)) == HudVerdict::Over);
    h.set_game_speed(1.0);
    CHECK(h.verdict(frame_budget_ms(false)) == HudVerdict::Ok);
    DrawList d2;
    h.draw(d2, 1280, 720, Lang::En, false, b);
    CHECK(d2.text_pool.find("game 30.0 fps  100% speed") != std::string::npos);
}

TEST(statistics_over_a_synthetic_sequence) {
    FrameHud h;
    for (int i = 1; i <= 100; ++i) h.push(FrameSample{static_cast<double>(i), 0});
    CHECK(h.size() == 100 && h.mean(100) == 50.5 && h.mean(10) == 95.5);
    CHECK(h.percentile(95, 100) == 95 && h.percentile(99, 100) == 99);
    for (int i = 0; i < 1000; ++i) h.push(FrameSample{5.0, 0});
    CHECK(h.size() == FrameHud::kWindow && h.mean(600) == 5.0);   // the ring forgets old samples
}

TEST(headroom_needs_a_full_window_measured_work_and_no_hitches) {
    const double b = frame_budget_ms(true);
    CHECK(steady(16.7, 10.0).headroom_proven(b));
    CHECK(!steady(16.7, 10.0, 599).headroom_proven(b));            // window not full
    CHECK(!steady(16.7, 0.0).headroom_proven(b));                   // work time unknown: cannot prove
    CHECK(!steady(16.7, 14.5).headroom_proven(b));                  // under 83 % but above the 80 % mean limit
    CHECK(!steady(18.5, 10.0).headroom_proven(b));                  // cadence lost
    FrameHud h = steady(16.7, 10.0);
    for (int i = 0; i < 8; ++i) h.push(FrameSample{25.0, 10.0});    // 8 hitches: P99 over 115 %
    CHECK(!h.headroom_proven(b));
    FrameHud w = steady(16.7, 10.0);
    for (int i = 0; i < 8; ++i) w.push(FrameSample{16.7, 17.5});    // work spikes
    CHECK(!w.headroom_proven(b));
    CHECK(steady(33.3, 20.0).headroom_proven(frame_budget_ms(false)));
}

TEST(draw_is_empty_without_data_and_has_a_warning_when_over) {
    DrawList a;
    FrameHud none;
    none.draw(a, 1280, 720, Lang::En, false, 16.7);
    CHECK(!a.cmds.empty());                                          // "no data yet"
    DrawList d;
    steady(24.0, 0, 120).draw(d, 1280, 720, Lang::En, false, frame_budget_ms(true), 2);
    std::string all, tmp;
    for (const DrawCmd& c : d.cmds) if (c.type == CmdType::Text) all += d.string_of(c, &tmp) + "\n";
    CHECK(all.find("avg 24.0 ms") != std::string::npos && all.find("! OVER BUDGET") != std::string::npos);
    DrawList e;
    steady(16.7, 0, 120).draw(e, 1280, 720, Lang::Es, false, frame_budget_ms(true), 2);
    all.clear();
    for (const DrawCmd& c : e.cmds) if (c.type == CmdType::Text) all += e.string_of(c, &tmp) + "\n";
    CHECK(all.find("dentro del") != std::string::npos && all.find("OVER") == std::string::npos);
}

TEST(controller_draws_the_hud_only_when_enabled_and_uses_the_profile_budget) {
    st::Settings s;
    OverlayController o(s, st::OperationMode::Docked);
    for (int i = 0; i < 60; ++i) o.push_frame(16.7);
    DrawList off;
    o.draw(off, 1280, 720);
    CHECK(off.cmds.empty());
    o.menu.open();
    o.menu.set_value(Field::FrameHud, 1);
    o.menu.close();
    DrawList on;
    o.draw(on, 1280, 720);
    CHECK(!on.cmds.empty());
    CHECK(o.budget_ms() < 16.7);
    o.menu.open();
    o.menu.set_value(Field::FpsMode, 1);   // 30 (present cap)
    CHECK(o.budget_ms() > 33.0);
}

TEST(enhanced_unlocks_in_the_menu_only_through_measured_headroom_and_never_by_itself) {
    st::Settings s;
    OverlayController o(s, st::OperationMode::Docked);
    o.menu.caps.two_tick = true;
    PadFrame p;
    o.chord_hold_ms = 0;                                          // the hold is covered in test_quit.cpp
    p.buttons = ngb::platform::kOverlayChord;
    o.update(16, p);                                              // opens
    CHECK(o.menu.is_open() && !o.menu.headroom());
    for (int i = 0; i < 600; ++i) o.push_frame(16.7, 9.0);
    p.buttons = 0;
    o.update(16, p);
    CHECK(o.menu.headroom());
    const st::Settings before = o.menu.working();
    for (int i = 0; i < 600; ++i) o.push_frame(16.7, 9.0);
    o.update(16, p);
    CHECK(o.menu.working().docked.msaa == before.docked.msaa);   // headroom alone changes nothing
    for (int i = 0; i < 20; ++i) o.push_frame(40.0, 9.0);        // hitches: the unlock goes away again
    o.update(16, p);
    CHECK(!o.menu.headroom());
}

TEST(enhanced_gate_uses_the_60_fps_budget_even_when_the_profile_runs_at_30) {
    st::Settings s;
    s.docked.fps_mode = st::FpsMode::TwoTick30;                  // Performance-style cadence: 33.3 ms budget for the readout
    OverlayController o(s, st::OperationMode::Docked);
    o.menu.caps.two_tick = true;
    PadFrame p;
    o.chord_hold_ms = 0;
    p.buttons = ngb::platform::kOverlayChord;
    o.update(16, p);
    p.buttons = 0;
    for (int i = 0; i < 600; ++i) o.push_frame(33.3, 20.0);       // proven at 33.3 ms, but 20 ms of work cannot hold 60 fps
    CHECK(o.hud.headroom_proven(frame_budget_ms(false)));
    o.update(16, p);
    CHECK(o.menu.is_open() && !o.menu.headroom());
    for (int i = 0; i < 600; ++i) o.push_frame(16.7, 0.0);       // console today: frame times but no work time
    o.update(16, p);
    CHECK(!o.menu.headroom());
}

TEST(reserved_chord_opens_the_menu_and_stays_hidden_for_every_layout) {
    using namespace ngb::platform;
    uint32_t r = 2024;
    for (int i = 0; i < 300; ++i) {
        st::Settings s;
        s.input.layout_preset = i % 4 == 3 ? st::ControllerPreset::Custom : static_cast<st::ControllerPreset>(i % 3);
        for (int k = 0; k < 8; ++k) {
            r = r * 1664525u + 1013904223u;
            st::assign_control(s.input.custom, static_cast<st::XboxInput>((r >> 8) % 12), static_cast<st::SwitchButton>((r >> 16) % 12));
        }
        OverlayController o(s, st::OperationMode::Docked);
        const InputConfig cfg = input_config_from(o.menu.applied().input);
        PadFrame p;
        p.buttons = kOverlayChord | SW_A | SW_ZL;
        OverlayOutput out;
        for (int k = 0; k < 40; ++k) out = o.update(16, p);   // held 640 ms: the menu opens
        CHECK(o.menu.is_open() && out.block_game_input && out.game_buttons == 0);
        SwitchPadState sp;
        sp.buttons = out.game_buttons;
        CHECK(map_pad(sp, cfg) == XboxPad());                    // neutral while the menu is open
        p.buttons = 0;
        o.update(16, p);
        p.buttons = kOverlayChord;
        out = o.update(16, p);                                   // closes with the same chord
        CHECK(!o.menu.is_open());
        sp.buttons = out.game_buttons;
        CHECK((out.game_buttons & (SW_MINUS | SW_R)) == 0);
        CHECK(map_pad(sp, cfg) == XboxPad());                    // the chord never reaches the game, whatever the map
    }
}

TEST(split_cpu_and_gpu_work_feed_the_gate_only_when_both_are_measured) {
    // ADR 0031: the presenter measures the busiest thread's CPU time and the GPU busy time separately.
    st::Settings s;
    OverlayController o(s, st::OperationMode::Docked);
    const double b = frame_budget_ms(true);
    for (int i = 0; i < 600; ++i) o.push_frame_split(16.7, 9.0, -1);   // GPU unmeasured: cannot prove headroom
    CHECK(!o.hud.headroom_proven(b));
    CHECK(o.hud.mean_cpu(30) == 9.0 && o.hud.mean_gpu(30) < 0);
    for (int i = 0; i < 600; ++i) o.push_frame_split(16.7, 9.0, 6.0);  // both measured: work = the busier (CPU 9)
    CHECK(o.hud.headroom_proven(b));
    for (int i = 0; i < 600; ++i) o.push_frame_split(16.7, 6.0, 15.0);  // GPU-bound: 15 ms is over 80 % of 16.7
    CHECK(!o.hud.headroom_proven(b));
    for (int i = 0; i < 600; ++i) o.push_frame_split(16.7, 0.0, 0.0);   // measured idle is still "measured"
    CHECK(o.hud.headroom_proven(b));
    // The readout shows both, with "-" for the one not measured.
    FrameHud h;
    for (int i = 0; i < 40; ++i) {
        FrameSample f;
        f.frame_ms = 16.7;
        f.cpu_ms = 7.25;
        h.push(f);
    }
    DrawList dl;
    h.draw(dl, 1280, 720, Lang::En, false, b, 1);
    std::string all, tmp;
    for (const DrawCmd& c : dl.cmds) if (c.type == CmdType::Text) all += dl.string_of(c, &tmp) + "\n";
    CHECK(all.find("CPU 7.2  GPU - ms") != std::string::npos || all.find("CPU 7.3  GPU - ms") != std::string::npos);
    DrawList none;
    steady(16.7, 0, 40).draw(none, 1280, 720, Lang::En, false, b, 1);   // nothing measured: no work line
    all.clear();
    for (const DrawCmd& c : none.cmds) if (c.type == CmdType::Text) all += none.string_of(c, &tmp) + "\n";
    CHECK(all.find("CPU") == std::string::npos);
    // rc7: the render scale in force (dynamic resolution) on the work line.
    h.set_render_scale(1.25);
    DrawList rs;
    h.draw(rs, 1280, 720, Lang::En, false, b, 1);
    all.clear();
    for (const DrawCmd& c : rs.cmds) if (c.type == CmdType::Text) all += rs.string_of(c, &tmp) + "\n";
    CHECK(all.find(" ms  1.25x") != std::string::npos);
}
