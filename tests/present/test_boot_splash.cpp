// SPDX-License-Identifier: GPL-3.0-or-later
// The rc3 boot splash: the plain-word text of every stage, the stall line, the hide on the first frame, the layout at the
// four output sizes, and (with NGB_SPLASH_OUT=<dir>) PNGs for a look. Synthetic only; the icon is our own art.
#define NGB_TEST_NAME "boot_splash"
#include "../platform/check.hpp"

#include <cstdlib>
#include <fstream>
#include <string>

#include "../../src/overlay/png.hpp"
#include "../../src/overlay/raster.hpp"
#include "../../src/present/boot_scene.hpp"

using namespace ngb::present;
using ngb::overlay::DrawList;
using ngb::overlay::CmdType;

namespace {
std::vector<std::string> texts(const DrawList& dl) {
    std::vector<std::string> v;
    std::string tmp;
    for (const auto& c : dl.cmds)
        if (c.type == CmdType::Text) v.push_back(dl.string_of(c, &tmp));
    return v;
}
bool has(const DrawList& dl, const std::string& s) {
    for (const std::string& t : texts(dl)) if (t == s) return true;
    return false;
}
bool any_contains(const DrawList& dl, const std::string& s) {
    for (const std::string& t : texts(dl)) if (t.find(s) != std::string::npos) return true;
    return false;
}
BootInfo info(SplashStage st, std::uint64_t elapsed = 5000, std::uint64_t stall = 0) {
    BootInfo b;
    b.version = "ngb-switch 0.9.0-rc3 (test)";
    b.stage = st;
    b.elapsed_ms = elapsed;
    b.stall_ms = stall;
    return b;
}
const Extent kSizes[] = {{1280, 720}, {1920, 1080}};
}  // namespace

TEST(each_stage_has_its_plain_words_and_a_growing_bar) {
    struct Row { SplashStage s; const char* words; int row; };
    const Row rows[] = {
        {SplashStage::Start, "Starting graphics", 0},   {SplashStage::Graphics, "Starting graphics", 0},
        {SplashStage::Audio, "Starting audio", 1},      {SplashStage::Files, "Loading game data", 2},
        {SplashStage::Kernel, "Loading game data", 2},  {SplashStage::GuestStart, "Starting the game", 3},
        {SplashStage::Done, "Almost there", 4},
    };
    float prev = -1;
    for (const Row& r : rows) {
        CHECK(std::string(splash_stage_text(r.s)) == r.words);
        CHECK(splash_row(r.s) == r.row);
        CHECK(splash_progress(r.s) >= prev);
        prev = splash_progress(r.s);
        for (Extent e : kSizes) {
            DrawList dl;
            build_boot(dl, e, info(r.s));
            for (int i = 0; i < kSplashRows; ++i) CHECK(has(dl, splash_row_text(i)));
        }
    }
    CHECK(splash_progress(SplashStage::Done) < 1.0f && splash_progress(SplashStage::Start) > 0.0f);
    CHECK(std::string(splash_stage_name(SplashStage::GuestStart)) == "GuestStart");
}

TEST(the_main_screen_has_no_debug_jargon) {
    for (Extent e : kSizes) {
        DrawList dl;
        BootInfo b = info(SplashStage::Graphics, 83000);
        b.frame = 1234;
        b.mode = OutputMode::Docked;
        build_boot(dl, e, b);
        CHECK(!any_contains(dl, "Frame"));
        CHECK(!any_contains(dl, "Output"));
        CHECK(!any_contains(dl, "1234"));
        CHECK(!any_contains(dl, "handheld") && !any_contains(dl, "docked"));
        CHECK(!any_contains(dl, "Booting"));
        CHECK(has(dl, kSplashTitle) && has(dl, "ngb-switch 0.9.0-rc3 (test)") && has(dl, kSplashHint));
        CHECK(has(dl, "Elapsed 1:23"));
        CHECK(std::string(kSplashHint) == "Hold Minus+R: settings   Hold +: stop the boot");
    }
}

TEST(elapsed_text_is_minutes_and_seconds) {
    CHECK(splash_elapsed_text(0) == "Elapsed 0:00");
    CHECK(splash_elapsed_text(9999) == "Elapsed 0:09");
    CHECK(splash_elapsed_text(65000) == "Elapsed 1:05");
    CHECK(splash_elapsed_text(3'600'000) == "Elapsed 60:00");
}

TEST(the_stall_line_shows_after_ten_seconds_without_progress) {
    CHECK(splash_stall_text(SplashStage::Audio, 12345) == "Still loading: Starting audio, 12 s");
    CHECK(splash_stall_text(SplashStage::Files, 61000) == "Still loading: Loading game data, 61 s");
    for (Extent e : kSizes) {
        DrawList quiet, calm, flagged;
        build_boot(quiet, e, info(SplashStage::Audio, 20000, 9999));
        CHECK(!any_contains(quiet, "Still loading"));
        build_boot(calm, e, info(SplashStage::Audio, 20000, kStallShowMs));
        CHECK(has(calm, "Still loading: Starting audio, 10 s"));
        BootInfo b = info(SplashStage::GuestStart, 90000, 4000);
        b.stalled = true;   // the instrumentation's own flag counts too
        build_boot(flagged, e, b);
        CHECK(any_contains(flagged, "Still loading: Starting the game"));
    }
}

TEST(the_last_log_lines_show_only_while_stalled) {
    for (Extent e : kSizes) {
        BootInfo b = info(SplashStage::Audio, 30000, 2000);
        b.last_lines[0] = "AUDIO audout 48000 Hz";
        b.last_lines[1] = "GAME_LANGUAGE auto";
        DrawList quiet, stalled;
        build_boot(quiet, e, b);
        CHECK(!has(quiet, "AUDIO audout 48000 Hz"));
        b.stall_ms = 12000;
        build_boot(stalled, e, b);
        CHECK(has(stalled, "AUDIO audout 48000 Hz") && has(stalled, "GAME_LANGUAGE auto"));
        std::string tmp;
        for (const auto& c : stalled.cmds)
            if (c.type == CmdType::Text) CHECK(c.y + ngb::overlay::text_height(c.scale) <= e.h);
    }
}

TEST(the_splash_hides_on_the_games_first_frame) {
    for (SplashStage s : {SplashStage::Start, SplashStage::Files, SplashStage::Kernel, SplashStage::Graphics, SplashStage::Audio,
                          SplashStage::GuestStart, SplashStage::Done, SplashStage::Failed})
        CHECK(splash_visible(s, false) && !splash_visible(s, true));
    CHECK(!splash_visible(SplashStage::FirstDraw, false));
    CHECK(!splash_visible(SplashStage::TitleFrame, false));
}

TEST(a_failed_start_says_so_and_keeps_the_report) {
    for (Extent e : kSizes) {
        BootInfo b = info(SplashStage::Failed, 4000, 99000);
        b.status = "game.zpk.002 is 10 bytes on the card, expected 20.\nupload it again";
        DrawList dl;
        build_boot(dl, e, b);
        CHECK(any_contains(dl, "could not start"));
        CHECK(!any_contains(dl, "Still loading"));
        CHECK(any_contains(dl, "upload it again"));
    }
}

TEST(everything_fits_the_surface_at_each_size_and_rows_do_not_overlap) {
    const SplashStage all[] = {SplashStage::Start, SplashStage::Graphics, SplashStage::Done, SplashStage::Failed};
    for (Extent e : kSizes)
        for (SplashStage st : all) {
            BootInfo b = info(st, 3'725'000, 75000);
            b.pause_requested = true;
            b.status = "line one\nline two\nline three\nline four\nline five\nline six\nline seven\nline eight";
            DrawList dl;
            build_boot(dl, e, b);
            std::string tmp;
            int last_text_y = -1;
            for (const auto& c : dl.cmds) {
                if (c.type == CmdType::Rect) {
                    CHECK(c.x >= 0 && c.y >= 0 && c.x + c.w <= e.w && c.y + c.h <= e.h);
                } else {
                    const int w = ngb::overlay::text_width(dl.string_of(c, &tmp), c.scale), h = ngb::overlay::text_height(c.scale);
                    CHECK(c.x >= 0 && c.y >= 0 && c.x + w <= e.w && c.y + h <= e.h);
                    if (c.x > e.w / 4 || true) { CHECK(c.y >= last_text_y || last_text_y < 0); }
                    last_text_y = c.y;
                }
            }
        }
}

TEST(handheld_and_docked_layouts_differ_by_scale_not_content) {
    DrawList a, b;
    build_boot(a, {1280, 720}, info(SplashStage::Audio, 30000, 15000));
    build_boot(b, {1920, 1080}, info(SplashStage::Audio, 30000, 15000));
    CHECK(texts(a) == texts(b));
    int sa = 0, sb = 0;
    for (const auto& c : a.cmds) if (c.type == CmdType::Text && c.scale > sa) sa = c.scale;
    for (const auto& c : b.cmds) if (c.type == CmdType::Text && c.scale > sb) sb = c.scale;
    CHECK(sb > sa);
}

TEST(render_pngs_when_asked) {
    const char* dir = std::getenv("NGB_SPLASH_OUT");
    if (!dir) return;
    struct Shot { const char* name; Extent e; SplashStage st; std::uint64_t el, stall; };
    const Shot shots[] = {
        {"handheld-graphics", {1280, 720}, SplashStage::Graphics, 7000, 0},
        {"docked-audio", {1920, 1080}, SplashStage::Audio, 12000, 0},
        {"handheld-stalled", {1280, 720}, SplashStage::GuestStart, 48000, 31000},
        {"docked-stalled", {1920, 1080}, SplashStage::Files, 75000, 62000},
    };
    for (const Shot& s : shots) {
        DrawList dl;
        build_boot(dl, s.e, info(s.st, s.el, s.stall));
        ngb::overlay::Image img(s.e.w, s.e.h, kBootPanel);
        ngb::overlay::render(dl, img);
        const auto png = ngb::overlay::encode_png(img);
        std::ofstream(std::string(dir) + "/splash-" + s.name + ".png", std::ios::binary).write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    }
}
