// SPDX-License-Identifier: GPL-3.0-or-later
// Quit policy through the overlay session, driven by input scripts (rc4 founder bug: '+' is the game's Start and must never
// exit in play). A short or held '+' after the first game frame never quits; the hold-to-quit combo does, with a countdown that
// a release cancels; the menu's Exit entry needs a confirm; the boot abort needs a stalled or detailed boot with no game frame
// yet and a 2 s hold. Also the chord audit: no single button or pair of buttons quits, and Minus+R needs a 0.5 s hold.
#define NGB_TEST_NAME "overlay_quit"
#include "helpers.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <memory>

#include "../../src/overlay/session.hpp"
#include "../../src/platform/input_map.hpp"
#include "../../src/platform/quit_policy.hpp"

using namespace ovt;
using namespace ngb::platform;

namespace {

struct Rig {
    std::string path;
    std::unique_ptr<ngb::overlay::Session> s;
    BootContext ctx;
    std::uint64_t game_seen = 0;
    explicit Rig(const char* tag, bool allow_exit = true) {
        mkdir("../../src/overlay/build", 0755);
        const std::string d = std::string("../../src/overlay/build/quit-") + tag + "-" + std::to_string(::getpid());
        mkdir(d.c_str(), 0755);
        path = d + "/settings.toml";
        std::remove(path.c_str());
        ngb::overlay::SessionConfig c;
        c.settings_path = path;
        c.allow_exit = allow_exit;
        s = std::make_unique<ngb::overlay::Session>(c);
    }
    ngb::overlay::OverlayOutput frame(std::uint64_t b, int dt = 16) {
        s->set_boot_context(ctx);
        PadFrame p;
        p.buttons = b;
        ngb::overlay::OverlayOutput o = s->update(dt, p);
        game_seen |= o.game_buttons;
        return o;
    }
    void hold(int ms, std::uint64_t b) { for (int t = 0; t < ms; t += 16) frame(b); }
    void tap(std::uint64_t b) { frame(b); frame(0); }
    QuitReason reason() const { return s->quit_reason(); }
    bool has_text(const char* needle) const {
        DrawList dl;
        s->draw(dl);
        return dl.text_pool.find(needle) != std::string::npos;
    }
};

}  // namespace

TEST(plus_never_quits_in_gameplay_or_after_the_first_frame) {
    Rig r("play");
    r.ctx.have_game_frame = true;
    r.tap(SW_PLUS);
    r.hold(200, SW_PLUS);
    CHECK(r.reason() == QuitReason::None);
    CHECK(r.game_seen & SW_PLUS);                      // Start goes to the game
    r.hold(20000, SW_PLUS);                            // even held forever, also with a stalled/detailed boot state
    r.ctx.stalled = r.ctx.details_on = true;
    r.hold(20000, SW_PLUS);
    CHECK(r.reason() == QuitReason::None);
    CHECK(!r.has_text("Hold +"));                      // and no countdown is drawn
}

TEST(plus_during_a_plain_boot_does_not_quit_either) {
    Rig r("plainboot");                                // no game frame yet, not stalled, details off: the black screen
    r.tap(SW_PLUS);
    r.hold(10000, SW_PLUS);
    CHECK(r.reason() == QuitReason::None);
}

TEST(hold_plus_minus_quits_after_three_seconds_with_a_countdown) {
    Rig r("combo");
    r.ctx.have_game_frame = true;
    r.hold(300, SW_PLUS | SW_MINUS);
    CHECK(!r.has_text("Hold + and -"));                // a brief press shows nothing
    r.hold(500, SW_PLUS | SW_MINUS);
    CHECK(r.has_text("Hold + and - to exit: 3") || r.has_text("Hold + and - to exit: 2"));
    r.hold(1600, SW_PLUS | SW_MINUS);                  // about 2.4 s in
    CHECK(r.reason() == QuitReason::None);
    CHECK(r.has_text("Hold + and - to exit: 1"));
    r.hold(800, SW_PLUS | SW_MINUS);
    CHECK(r.reason() == QuitReason::HoldCombo);
    CHECK(!r.has_text("Hold + and -"));                // no countdown once the quit has started
}

TEST(releasing_cancels_the_countdown_and_the_next_hold_starts_over) {
    Rig r("cancel");
    r.ctx.have_game_frame = true;
    r.hold(2000, SW_PLUS | SW_MINUS);
    CHECK(r.has_text("Hold + and -") && r.reason() == QuitReason::None);
    r.frame(SW_PLUS);                                  // one button let go
    CHECK(!r.has_text("Hold + and -"));
    r.hold(2800, SW_PLUS | SW_MINUS);                  // a fresh hold: 2.8 s is still short of 3 s
    CHECK(r.reason() == QuitReason::None);
    r.frame(0);
    r.hold(3100, SW_PLUS | SW_MINUS);
    CHECK(r.reason() == QuitReason::HoldCombo);
}

TEST(menu_exit_entry_needs_a_confirm) {
    Rig r("menu");
    r.ctx.have_game_frame = true;
    r.hold(600, SW_MINUS | SW_R);
    r.frame(0);
    Menu& m = r.s->menu();
    CHECK(m.is_open());
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActExit));
    r.tap(SW_A);                                       // first A: asks again
    CHECK(r.reason() == QuitReason::None);
    const std::vector<ItemView> items = m.items();
    const ItemView* it = find_item(items, Field::ActExit);
    CHECK(it && it->label.find("Press A again") != std::string::npos);
    r.tap(SW_DOWN);                                    // anything else cancels
    CHECK(focus_field(m, Field::ActExit));
    r.tap(SW_A);
    CHECK(r.reason() == QuitReason::None);
    r.tap(SW_A);                                       // confirmed
    CHECK(r.reason() == QuitReason::MenuExit);
}

TEST(no_exit_entry_when_the_front_end_cannot_quit) {
    Rig r("noexit", false);
    r.hold(600, SW_MINUS | SW_R);
    r.s->menu().set_page(Page::Save);
    CHECK(find_item(r.s->menu().items(), Field::ActExit) == nullptr);
    r.hold(4000, SW_PLUS | SW_MINUS);
    CHECK(r.reason() == QuitReason::None);
}

TEST(boot_abort_needs_stall_or_details_no_game_frame_and_a_two_second_hold) {
    struct Case { bool frame, stalled, details; bool quits; } cases[] = {
        {false, true, false, true}, {false, false, true, true}, {false, true, true, true},
        {false, false, false, false}, {true, true, false, false}, {true, false, true, false}, {true, true, true, false}};
    for (const Case& c : cases) {
        Rig r("abort");
        r.ctx.have_game_frame = c.frame;
        r.ctx.stalled = c.stalled;
        r.ctx.details_on = c.details;
        r.hold(1800, SW_PLUS);
        CHECK(r.reason() == QuitReason::None);         // not yet at 1.8 s
        r.hold(400, SW_PLUS);
        CHECK((r.reason() == QuitReason::BootAbort) == c.quits);
        CHECK(r.reason() == QuitReason::None || r.reason() == QuitReason::BootAbort);
    }
    {   // a release before 2 s starts over
        Rig r("abort-release");
        r.ctx.stalled = true;
        r.hold(1800, SW_PLUS);
        CHECK(r.has_text("Keep holding + to stop the boot"));
        r.frame(0);
        r.hold(1800, SW_PLUS);
        CHECK(r.reason() == QuitReason::None);
    }
    {   // the first game frame arrives mid-hold: the hold is dead
        Rig r("abort-frame");
        r.ctx.stalled = true;
        r.hold(1500, SW_PLUS);
        r.ctx.have_game_frame = true;
        r.hold(5000, SW_PLUS);
        CHECK(r.reason() == QuitReason::None);
    }
}

TEST(minus_r_needs_a_half_second_hold_and_a_brief_press_reaches_the_game) {
    Rig r("chordhold");
    r.hold(400, SW_MINUS | SW_R);                      // Back+White (Black/White on L/R layouts): brief
    CHECK(!r.s->menu().is_open());
    CHECK((r.game_seen & (SW_MINUS | SW_R)) == (SW_MINUS | SW_R));   // the game saw it: nothing was hijacked
    r.frame(0);
    r.hold(600, SW_MINUS | SW_R);
    CHECK(r.s->menu().is_open());
    r.frame(0);
    // Closing is immediate.
    r.frame(SW_MINUS | SW_R);
    CHECK(!r.s->menu().is_open());
}

TEST(the_overlay_chord_can_never_be_set_to_the_quit_combo) {
    CHECK(overlay_chord_mask("plus+minus") == kOverlayChord);
    CHECK(overlay_chord_mask("plus+minus+l") == kOverlayChord);
    CHECK(overlay_chord_mask("plus+l") == (SW_PLUS | SW_L));   // allowed: no quit on it
}

// The audit: every single button and every pair held for 10 s, in every boot state: only the pair Plus+Minus (3 s) and a lone
// Plus on a stalled/detailed boot without a game frame (2 s) may ever ask to quit.
TEST(chord_audit_no_other_button_or_pair_quits) {
    static const std::uint64_t all[] = {SW_A, SW_B, SW_X, SW_Y, SW_STICK_L, SW_STICK_R, SW_L, SW_R, SW_ZL, SW_ZR, SW_PLUS, SW_MINUS,
                                        SW_LEFT, SW_UP, SW_RIGHT, SW_DOWN};
    const int n = static_cast<int>(sizeof all / sizeof all[0]);
    for (int stateBits = 0; stateBits < 8; ++stateBits) {
        for (int i = 0; i < n; ++i) {
            for (int j = i; j < n; ++j) {
                const std::uint64_t b = all[i] | all[j];
                QuitPolicy q;
                BootContext c;
                c.have_game_frame = stateBits & 1;
                c.stalled = stateBits & 2;
                c.details_on = stateBits & 4;
                QuitReason got = QuitReason::None;
                for (int t = 0; t < 10000; t += 16) {
                    const QuitReason x = q.update(b, 16, c);
                    if (x != QuitReason::None) got = x;
                }
                const bool combo = (b & (SW_PLUS | SW_MINUS)) == (SW_PLUS | SW_MINUS);
                const bool boot = (b & SW_PLUS) && !c.have_game_frame && (c.stalled || c.details_on);
                const QuitReason want = combo && boot ? QuitReason::BootAbort : combo ? QuitReason::HoldCombo : boot ? QuitReason::BootAbort : QuitReason::None;
                CHECK(got == want);
            }
        }
    }
}
