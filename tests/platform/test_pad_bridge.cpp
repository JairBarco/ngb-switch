// SPDX-License-Identifier: GPL-3.0-or-later
// Game input bridge (src/platform/xbox_pad_bridge.hpp, OVERLAY_MENU.md follow-up F5): Switch pad -> Xbox pad snapshot
// for the USB/XID model, neutral input while the menu is open, XID report packing, rumble back to the pad, and a
// concurrent reader that never sees a torn pad. Synthetic input only.
#define NGB_TEST_NAME "platform_pad_bridge"
#include "check.hpp"

#include <atomic>
#include <thread>

#include "../../src/platform/xbox_pad_bridge.hpp"
#include "../../src/platform/settings_bridge.hpp"

using namespace ngb::platform;

static SwitchPadState pad(uint64_t b, int lx = 0) { SwitchPadState s; s.buttons = b; s.lx = lx; return s; }

TEST(publish_maps_and_read_returns_it) {
    XboxPadBridge br;
    InputConfig c;
    CHECK(!br.read(0).connected);
    br.publish(0, pad(SW_B | SW_PLUS, 32767), true, false, c);
    const XboxPadSnapshot s = br.read(0);
    CHECK(s.connected);
    CHECK(s.pad == map_pad(pad(SW_B | SW_PLUS, 32767), c));
    CHECK(s.pad.analog[XA_A] == 255 && (s.pad.buttons & XB_START));
    CHECK(s.pad.lx > 30000);
    CHECK(s.seq == 1u);
    br.publish(0, pad(SW_B | SW_PLUS, 32767), true, false, c);  // unchanged: no new sequence
    CHECK(br.read(0).seq == 1u);
    CHECK(br.publishes() == 2u);
    CHECK(!br.read(1).connected && !br.read(-1).connected && !br.read(4).connected);
}

TEST(menu_open_feeds_neutral_input) {
    XboxPadBridge br;
    InputConfig c;
    br.publish(0, pad(SW_A | SW_ZR, -32767), true, true, c);
    const XboxPadSnapshot s = br.read(0);
    CHECK(s.connected);
    CHECK(s.pad == XboxPad());
    br.publish(0, pad(SW_A), false, false, c);  // disconnected: neutral and not connected
    CHECK(!br.read(0).connected && br.read(0).pad == XboxPad());
}

TEST(xid_reports) {
    XboxPad p;
    p.buttons = XB_START | XB_DPAD_UP;
    p.analog[XA_A] = 0x80;
    p.analog[XA_RT] = 0xFF;
    p.lx = -2;
    p.ry = 0x1234;
    uint8_t r[kXidInputReportSize];
    CHECK(xid_input_report(p, r) == 20u);
    CHECK(r[0] == 0 && r[1] == 20 && r[2] == 0x11 && r[3] == 0);
    CHECK(r[4] == 0x80 && r[11] == 0xFF);
    CHECK(r[12] == 0xFE && r[13] == 0xFF);   // lx = -2, little endian
    CHECK(r[18] == 0x34 && r[19] == 0x12);   // ry
    const uint8_t rum[6] = {0, 6, 0x00, 0x80, 0xFF, 0xFF};
    uint16_t l = 0, rr = 0;
    CHECK(xid_parse_rumble(rum, 6, l, rr) && l == 0x8000 && rr == 0xFFFF);
    const uint8_t bad[6] = {0, 5, 0, 0, 0, 0};
    CHECK(!xid_parse_rumble(bad, 6, l, rr) && !xid_parse_rumble(rum, 5, l, rr));
}

TEST(rumble_round_trip_and_global_source) {
    XboxPadBridge br;
    RumbleValue v;
    CHECK(!br.take_rumble(0, 100, v));
    br.rumble(0, 0xFFFF, 0);
    CHECK(br.take_rumble(0, 100, v));
    CHECK(v.amp_low > 0.9f && v.amp_high == 0.0f);
    CHECK(!br.take_rumble(0, 100, v));  // consumed
    br.rumble(0, 0xFFFF, 0xFFFF);
    CHECK(br.take_rumble(0, 0, v) && v.amp_low == 0.0f && v.amp_high == 0.0f);  // strength 0 = off
    CHECK(pad_source() == nullptr);
    set_pad_source(&br);
    CHECK(pad_source() == &br);
    set_pad_source(nullptr);
}

TEST(concurrent_reader_never_sees_a_torn_pad) {
    XboxPadBridge br;
    InputConfig c;
    std::atomic<bool> stop{false};
    std::atomic<int> torn{0}, reads{0};
    // Two alternating pads that differ in every packed word; a mix of the two would be neither.
    const XboxPad a = map_pad(pad(SW_B | SW_UP, 32767), c), b = map_pad(pad(SW_Y | SW_DOWN, -32767), c);
    std::thread reader([&] {
        while (!stop.load()) {
            const XboxPadSnapshot s = br.read(0);
            if (s.connected && !(s.pad == a) && !(s.pad == b)) torn.fetch_add(1);
            reads.fetch_add(1);
        }
    });
    for (int i = 0; i < 20000; ++i) br.publish(0, i & 1 ? pad(SW_Y | SW_DOWN, -32767) : pad(SW_B | SW_UP, 32767), true, false, c);
    stop.store(true);
    reader.join();
    CHECK(torn.load() == 0);
    CHECK(reads.load() > 0);
}

TEST(layout_change_applies_to_the_next_publish_without_restart) {
    using namespace ngb::platform;
    XboxPadBridge b;
    ngb::settings::Input in;
    SwitchPadState sp;
    sp.buttons = SW_A;
    b.publish(0, sp, true, false, input_config_from(in));                    // Xbox preset: Switch A = Xbox B
    CHECK(b.read(0).pad.analog[XA_B] == 255 && b.read(0).pad.analog[XA_A] == 0);
    in.layout_preset = ngb::settings::ControllerPreset::Switch;
    b.publish(0, sp, true, false, input_config_from(in));                    // same held button, new layout, next frame
    CHECK(b.read(0).pad.analog[XA_A] == 255 && b.read(0).pad.analog[XA_B] == 0);
}

// The generalised inject (the self-test chain's route): off by default, merged into the real pad when set, never while the menu
// is open or without a pad.
namespace {
XboxPad g_inj;
XboxPad inject_state(void*, int port) { return port == 0 ? g_inj : XboxPad(); }
}  // namespace

TEST(pad_inject_is_invisible_when_unset_and_merges_when_set) {
    InputConfig c;
    SwitchPadState neutral;
    XboxPadBridge plain, injected;
    injected.set_pad_inject(&inject_state, nullptr);
    g_inj = XboxPad();   // a neutral route changes nothing
    plain.publish(0, neutral, true, false, c);
    injected.publish(0, neutral, true, false, c);
    CHECK(plain.read(0).pad == injected.read(0).pad);
    g_inj.buttons = XB_START | XB_BACK;
    g_inj.analog[XA_RT] = 200;
    g_inj.ly = -20000;
    injected.publish(0, neutral, true, false, c);
    const XboxPad got = injected.read(0).pad;
    CHECK((got.buttons & (XB_START | XB_BACK)) == (XB_START | XB_BACK) && got.analog[XA_RT] == 200 && got.ly == -20000);
    injected.publish(1, neutral, true, false, c);   // another port: the route says nothing
    CHECK(injected.read(1).pad == XboxPad());
    injected.publish(0, neutral, true, true, c);    // menu open: neutral
    CHECK(injected.read(0).pad == XboxPad());
    injected.publish(0, neutral, false, false, c);  // no pad connected: neutral
    CHECK(injected.read(0).pad == XboxPad());
    // merging keeps the larger magnitude of what the player holds
    XboxPad a, b;
    a.lx = 12000; b.lx = -3000; a.analog[XA_LT] = 90; b.analog[XA_LT] = 40;
    merge_pad(a, b);
    CHECK(a.lx == 12000 && a.analog[XA_LT] == 90);
}
