// SPDX-License-Identifier: GPL-3.0-or-later
// Late input sampling (ADR 0031): the guest's vblank hook samples and publishes through the overlay's filter, the
// presenter polls only when the newest sample is stale, the guest side never blocks, and a new filter is applied to the
// newest sample at once. Synthetic pad states only.
#define NGB_TEST_NAME "input_pump"
#include "check.hpp"

#include <atomic>
#include <cstdint>
#include <thread>

#include "../../src/platform/input_pump.hpp"

using namespace ngb::platform;

namespace {
struct FakePad {
    SwitchPadState next;
    bool connected = true;
    int polls = 0;
};
FakePad g_pad;
std::int64_t g_now = 0;
}  // namespace

static InputPump make(XboxPadBridge& b) {
    return InputPump(
        b, [](SwitchPadState& s) { ++g_pad.polls; s = g_pad.next; return g_pad.connected; }, [] { return g_now; });
}

TEST(guest_vblank_samples_and_publishes_through_the_filter) {
    g_pad = FakePad();
    g_now = 1'000'000;
    XboxPadBridge b;
    InputPump p = make(b);
    g_pad.next.buttons = SW_B;   // Xbox layout: Switch B is Xbox A
    CHECK(p.on_guest_vblank());
    CHECK(g_pad.polls == 1 && p.stats().guest_polls == 1);
    CHECK(b.read(0).connected && b.read(0).pad.analog[XA_A] != 0);
    CHECK(p.last_sample_ns() == 1'000'000);
}

TEST(presenter_polls_only_when_the_guest_sample_is_stale) {
    g_pad = FakePad();
    g_now = 0;
    XboxPadBridge b;
    InputPump p = make(b);
    bool conn = false;
    p.latest(20'000'000, &conn);   // nothing sampled yet: the presenter polls
    CHECK(conn && g_pad.polls == 1 && p.stats().presenter_polls == 1);
    g_now = 16'666'667;
    CHECK(p.on_guest_vblank());    // guest vblank sample
    g_now = 30'000'000;            // 13 ms later: fresh enough, the presenter reuses it
    p.latest(20'000'000);
    CHECK(g_pad.polls == 2 && p.stats().presenter_polls == 1);
    g_now = 60'000'000;            // the guest stopped sampling (parked by the menu): the presenter polls itself
    p.latest(20'000'000);
    CHECK(g_pad.polls == 3 && p.stats().presenter_polls == 2);
}

TEST(filter_blocks_strips_the_chord_and_swallows) {
    InputPump::Filter f;
    CHECK(InputPump::game_buttons(f, SW_A | SW_B) == (SW_A | SW_B));
    CHECK(InputPump::game_buttons(f, SW_MINUS | SW_R | SW_A) == SW_A);   // whole chord held: stripped
    CHECK(InputPump::game_buttons(f, SW_R | SW_A) == (SW_R | SW_A));     // partial chord passes
    // RC13 cheats kill chord: unarmed it is ordinary input; armed and fully held the three buttons vanish (Back cannot skip a scene),
    // a partial hold passes, and a custom overlay chord that is a subset of it cannot be seen by the game either.
    CHECK(InputPump::game_buttons(f, kCheatKillChord | SW_A) == (kCheatKillChord | SW_A));
    f.kill_chord = kCheatKillChord;
    CHECK(InputPump::game_buttons(f, kCheatKillChord | SW_A) == SW_A);
    CHECK(InputPump::game_buttons(f, SW_ZL | SW_ZR | SW_A) == (SW_ZL | SW_ZR | SW_A));
    f.chord = SW_MINUS | SW_ZL;
    CHECK(InputPump::game_buttons(f, kCheatKillChord) == 0);
    f.kill_chord = 0;
    f.swallow = SW_B;
    CHECK(InputPump::game_buttons(f, SW_A | SW_B) == SW_A);
    f.block = true;
    CHECK(InputPump::game_buttons(f, SW_A | SW_B) == 0);
}

TEST(a_new_filter_applies_to_the_newest_sample_at_once) {
    g_pad = FakePad();
    g_now = 0;
    XboxPadBridge b;
    InputPump p = make(b);
    g_pad.next.buttons = SW_B;
    CHECK(p.on_guest_vblank());
    CHECK(b.read(0).pad.analog[XA_A] != 0);
    InputPump::Filter f;
    f.block = true;   // the menu opened this frame
    p.set_filter(f);
    CHECK(b.read(0).pad.analog[XA_A] == 0);   // re-published as neutral before the next vblank
    CHECK(g_pad.polls == 1);                          // without another pad read
    CHECK(p.on_guest_vblank());
    CHECK(b.read(0).pad.analog[XA_A] == 0);
}

TEST(guest_side_never_blocks_on_the_presenter) {
    g_pad = FakePad();
    XboxPadBridge b;
    // A poll that takes a while, on the presenter thread, while the guest's vblank hook fires: the hook skips.
    static std::atomic<bool> in_poll{false}, release{false};
    InputPump p(
        b,
        [](SwitchPadState& s) {
            in_poll.store(true);
            while (!release.load()) std::this_thread::yield();
            s = SwitchPadState();
            return true;
        },
        [] { return std::int64_t(0); });
    std::thread presenter([&] { p.latest(0); });
    while (!in_poll.load()) std::this_thread::yield();
    CHECK(!p.on_guest_vblank());   // returns at once instead of waiting
    release.store(true);
    presenter.join();
    CHECK(p.stats().guest_busy_skips == 1 && p.stats().guest_polls == 0);
}
