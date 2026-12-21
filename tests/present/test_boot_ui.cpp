// SPDX-License-Identifier: GPL-3.0-or-later
// The rc4 boot view state machine with mock time and input: black, then one small line after N s, then the full screen
// (stall, Y held, show_boot_details, failure, notice), and hidden for good on the first game frame. Synthetic only.
#define NGB_TEST_NAME "boot_ui"
#include "../platform/check.hpp"

#include <string>

#include "../../src/overlay/drawlist.hpp"
#include "../../src/present/boot_scene.hpp"

using namespace ngb::present;
using ngb::overlay::DrawList;

namespace {
BootUiInput at(std::uint64_t ms, SplashStage st = SplashStage::Files) {
    BootUiInput i;
    i.elapsed_ms = ms;
    i.stage = st;
    return i;
}
BootInfo info(SplashStage st, std::uint64_t ms) {
    BootInfo b;
    b.stage = st;
    b.elapsed_ms = ms;
    return b;
}
}  // namespace

TEST(black_then_line_after_n_seconds) {
    BootUi ui(false, 8000);
    CHECK(ui.update(at(0, SplashStage::Start)) == BootView::Black);
    CHECK(ui.update(at(7999)) == BootView::Black);
    CHECK(ui.update(at(8000)) == BootView::Line);
    CHECK(ui.update(at(30000)) == BootView::Line);
    BootUi slow(false, 20000);   // configurable
    CHECK(slow.update(at(19999)) == BootView::Black);
    CHECK(slow.update(at(20000)) == BootView::Line);
}

TEST(stall_goes_full_and_back_when_progress_resumes) {
    BootUi ui(false, 8000);
    BootUiInput i = at(3000);
    i.stalled = true;
    CHECK(ui.update(i) == BootView::Full);
    i.stalled = false;
    CHECK(ui.update(i) == BootView::Black);
}

TEST(y_held_is_full_and_stays_for_the_boot) {
    BootUi ui(false, 8000);
    BootUiInput i = at(100);
    i.y_held = true;
    CHECK(ui.update(i) == BootView::Full);
    i.y_held = false;
    i.elapsed_ms = 200;
    CHECK(ui.update(i) == BootView::Full);
}

TEST(setting_shows_full_from_the_first_frame) {
    BootUi ui(true, 8000);
    CHECK(ui.update(at(0, SplashStage::Start)) == BootView::Full);
}

TEST(failure_and_notice_are_full) {
    BootUi a(false, 8000);
    CHECK(a.update(at(100, SplashStage::Failed)) == BootView::Full);
    BootUi b(false, 8000);
    BootUiInput i = at(100);
    i.notice = true;
    CHECK(b.update(i) == BootView::Full);
}

TEST(first_game_frame_hides_for_good_from_every_view) {
    for (int mode = 0; mode < 3; ++mode) {
        BootUi ui(mode == 2, 8000);
        BootUiInput i = at(mode == 1 ? 9000 : 1000);
        CHECK(ui.update(i) == (mode == 0 ? BootView::Black : mode == 1 ? BootView::Line : BootView::Full));
        i.have_game_frame = true;
        CHECK(ui.update(i) == BootView::Hidden);
        i.have_game_frame = false;   // never comes back, not even with a stall or Y
        i.stalled = i.y_held = true;
        CHECK(ui.update(i) == BootView::Hidden);
    }
    BootUi t(true, 8000);   // the guest's own first draw also ends it
    CHECK(t.update(at(500, SplashStage::FirstDraw)) == BootView::Hidden);
}

TEST(draw_black_is_empty_line_is_one_text_full_is_the_screen) {
    const Extent e{1280, 720};
    for (BootView v : {BootView::Black, BootView::Hidden}) {
        DrawList dl;
        build_boot_view(dl, e, info(SplashStage::Files, 9000), v);
        CHECK(dl.cmds.empty());
    }
    DrawList line;
    build_boot_view(line, e, info(SplashStage::Files, 9500), BootView::Line);
    CHECK(line.cmds.size() == 1);
    std::string tmp;
    CHECK(line.string_of(line.cmds[0], &tmp) == "Loading game data... 9 s");
    CHECK(line.cmds[0].y > e.h * 3 / 4);   // at the bottom
    DrawList full;
    build_boot_view(full, e, info(SplashStage::Files, 9500), BootView::Full);
    CHECK(full.cmds.size() > 10);
    CHECK(kBootClear.r == 0 && kBootClear.g == 0 && kBootClear.b == 0);
}

TEST(restart_notice_shows_over_a_black_screen_and_over_a_hidden_one) {
    // The first-boot restart notice (relaunch.hpp) must be visible on the plain black boot screen, and also if the
    // state machine had already gone Hidden; it does not latch: with it off, the old state carries on.
    BootUi ui(false, 8000);
    BootUiInput in = at(100);
    CHECK(ui.update(in) == BootView::Black);
    in.banner = true;
    CHECK(ui.update(in) == BootView::Notice);
    in.banner = false;
    CHECK(ui.update(in) == BootView::Black);
    in.have_game_frame = true;
    CHECK(ui.update(in) == BootView::Hidden);
    in.banner = true;
    CHECK(ui.update(in) == BootView::Notice);
    in.banner = false;
    CHECK(ui.update(in) == BootView::Hidden);
    // Drawn: a band and the centred line, all code points have glyphs (em dash, ellipsis).
    const Extent e{1280, 720};
    BootInfo b = info(SplashStage::Files, 100);
    b.banner = "First-time setup complete \xE2\x80\x94 restarting\xE2\x80\xA6";
    DrawList dl;
    build_boot_view(dl, e, b, BootView::Notice);
    CHECK(dl.cmds.size() == 2);
    std::string tmp;
    CHECK(dl.string_of(dl.cmds[1], &tmp) == b.banner);
    CHECK(dl.cmds[1].y > e.h / 3 && dl.cmds[1].y < e.h * 2 / 3);
}

TEST(shader_progress_line_holds_then_hides) {
    ShaderProgress p;
    CHECK(!p.update(0, 0));                 // nothing compiling: no line
    CHECK(p.update(42, 100));
    CHECK(p.shown_left() == 42);
    CHECK(p.update(0, 100 + kShaderProgressHoldMs - 1));   // held: a lone compile does not flicker it
    CHECK(p.shown_left() == 42);
    CHECK(!p.update(0, 100 + kShaderProgressHoldMs));
    CHECK(p.update(3, 5000) && p.shown_left() == 3);
    CHECK(shader_progress_text(7) == "Preparing shaders... 7");
    const Extent e{1280, 720};
    DrawList dl;
    build_shader_progress(dl, e, 7);
    CHECK(dl.cmds.size() == 2);
    std::string tmp;
    CHECK(dl.string_of(dl.cmds[1], &tmp) == "Preparing shaders... 7");
    CHECK(dl.cmds[1].x > e.w / 2 && dl.cmds[1].y > e.h / 2);   // bottom-right corner
}

TEST(shader_prewarm_screen_shows_count_bar_time_left_and_skip_hint) {
    CHECK(shader_prewarm_title(12, 345) == "Preparing shaders 12 / 345");
    CHECK(shader_prewarm_title(400, 345) == "Preparing shaders 345 / 345");
    CHECK(shader_prewarm_eta_text(65'000, true) == "About 1 min 05 s left");
    CHECK(shader_prewarm_eta_text(9'100, false) == "10 s left");
    CHECK(shader_prewarm_eta_text(0, false) == "1 s left");
    const Extent e{1280, 720};
    ShaderPrewarmView v;
    v.done = 50;
    v.total = 200;
    v.eta_ms = 30'000;
    DrawList dl;
    build_shader_prewarm(dl, e, v);
    std::string tmp;
    bool title = false, hint = false, note = false, eta = false;
    int bar_track_w = 0, bar_fill_w = 0;
    for (const auto& c : dl.cmds) {
        const bool is_rect = c.type == ngb::overlay::CmdType::Rect;
        const std::string t = is_rect ? std::string() : dl.string_of(c, &tmp);
        title |= t == "Preparing shaders 50 / 200";
        hint |= t == kShaderPrewarmHint;
        note |= t == kShaderPrewarmNote;
        eta |= t == "30 s left";
        if (is_rect && c.w == e.w / 2) bar_track_w = c.w;
        if (is_rect && c.w == e.w / 8) bar_fill_w = c.w;
    }
    CHECK(title && hint && note && eta);
    CHECK(bar_track_w == e.w / 2 && bar_fill_w == e.w / 8);   // a quarter done
}
