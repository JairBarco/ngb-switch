// SPDX-License-Identifier: GPL-3.0-or-later
// skip_intro (src/platform/skip_intro.hpp): the two Start presses at fixed guest times, their injection into the Xbox
// pad bridge (port 0, connected, menu closed only) and the default-off setting. Synthetic input only.
#define NGB_TEST_NAME "platform_skip_intro"
#include "check.hpp"

#include "../../src/platform/skip_intro.hpp"
#include "../../src/platform/xbox_pad_bridge.hpp"
#include "../../src/settings/settings.hpp"

using namespace ngb::platform;

TEST(exactly_two_short_presses_and_nothing_else) {
    int down = 0, edges = 0;
    bool prev = false;
    for (std::int64_t t = 0; t < 120000; ++t) {
        const bool d = SkipIntro::start_down(t);
        down += d;
        edges += d && !prev;
        prev = d;
    }
    CHECK(edges == 2);                       // never a third press: it would open the title's menu
    CHECK(down == 2 * SkipIntro::kHoldMs);
    CHECK(!SkipIntro::start_down(0) && !SkipIntro::start_down(9000));   // the notices ignore Start before about 10 s
    CHECK(SkipIntro::start_down(SkipIntro::kFirstMs) && !SkipIntro::start_down(SkipIntro::kFirstMs + SkipIntro::kHoldMs));
    CHECK(SkipIntro::start_down(SkipIntro::kSecondMs) && !SkipIntro::start_down(SkipIntro::kSecondMs + SkipIntro::kHoldMs));
    CHECK(SkipIntro::kFirstMs >= 10000 && SkipIntro::kSecondMs > SkipIntro::kFirstMs + SkipIntro::kHoldMs);
    CHECK(!SkipIntro::start_down(-5));
}

namespace {
std::int64_t g_ms = 0;
bool clock_says_down(void*) { return SkipIntro::start_down(g_ms); }
}  // namespace

TEST(bridge_holds_start_on_port0_while_the_schedule_says_so) {
    XboxPadBridge br;
    InputConfig c;
    SwitchPadState neutral;
    g_ms = 0;
    br.set_start_inject(&clock_says_down, nullptr);
    br.publish(0, neutral, true, false, c);
    CHECK(!(br.read(0).pad.buttons & XB_START));
    g_ms = SkipIntro::kFirstMs + 10;
    br.publish(0, neutral, true, false, c);
    CHECK(br.read(0).pad.buttons & XB_START);
    br.publish(1, neutral, true, false, c);           // another port: untouched
    CHECK(!(br.read(1).pad.buttons & XB_START));
    br.publish(0, neutral, true, true, c);            // menu open: neutral
    CHECK(br.read(0).pad.buttons == 0);
    br.publish(0, neutral, false, false, c);          // no pad connected: nothing is injected
    CHECK(!br.read(0).connected && br.read(0).pad.buttons == 0);
    g_ms = SkipIntro::kFirstMs + SkipIntro::kHoldMs + 1;
    br.publish(0, neutral, true, false, c);
    CHECK(!(br.read(0).pad.buttons & XB_START));
    SwitchPadState plus;
    plus.buttons = SW_PLUS;                           // the player's own Start still works while the schedule is idle
    br.publish(0, plus, true, false, c);
    CHECK(br.read(0).pad.buttons & XB_START);
}

TEST(no_injector_means_the_bridge_is_unchanged) {
    XboxPadBridge br;
    InputConfig c;
    SwitchPadState neutral;
    br.publish(0, neutral, true, false, c);
    CHECK(br.read(0).pad.buttons == 0);
}

TEST(setting_is_off_by_default) {
    CHECK(!ngb::settings::Settings().general.skip_intro);
}
