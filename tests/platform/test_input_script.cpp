// SPDX-License-Identifier: GPL-3.0-or-later
// Scripted gamepad input (src/platform/input_script.*): parsing, timing, chords, repeats, ports. Synthetic scripts.
#include "input_script.hpp"

#include <cstdint>
#include <string>

#include "check.hpp"

using namespace ngb::platform;

TEST(presses_hold_and_release) {
    InputScript s;
    std::string err;
    CHECK(s.parse("# title\n8000 150 start\n\n9000 100 a+up   # confirm\n9050 100 lx- 1\n", err));
    CHECK(s.size() == 3 && s.connected(0) && s.connected(1) && !s.connected(2));
    CHECK(s.state(0, 7999).buttons == 0);
    CHECK(s.state(0, 8000).buttons == XB_START && s.state(0, 8149).buttons == XB_START);
    CHECK(s.state(0, 8150).buttons == 0);
    const XboxPad p = s.state(0, 9050);
    CHECK(p.buttons == XB_DPAD_UP && p.analog[XA_A] == 0xFF && p.lx == 0);
    CHECK(s.state(1, 9060).lx == -32768 && s.state(1, 9060).buttons == 0);
}

TEST(repeat_lines) {
    InputScript s;
    std::string err;
    CHECK(s.parse("repeat 1000 50 a 5000\nrepeat 500 20 rx+ 0 2", err));
    CHECK(s.state(0, 4999).analog[XA_A] == 0 && s.state(0, 5000).analog[XA_A] == 0xFF);
    CHECK(s.state(0, 5050).analog[XA_A] == 0 && s.state(0, 6010).analog[XA_A] == 0xFF);
    CHECK(s.state(2, 510).rx == 32767 && s.state(2, 530).rx == 0);
}

TEST(bad_lines_are_rejected) {
    InputScript s;
    std::string err;
    CHECK(s.parse("100 10 start", err) && s.size() == 1);
    CHECK(!s.parse("100 10 jump", err) && err.find("line 1") != std::string::npos);
    CHECK(!s.parse("100 start", err));
    CHECK(!s.parse("100 10 a 7", err));       // port out of range
    CHECK(!s.parse("repeat 0 10 a", err));    // repeat period must be positive
    CHECK(s.size() == 1);                     // a failed parse keeps the previous script
}

TEST(malformed_input_never_crashes) {
    // Garbage, truncated lines, huge numbers and binary bytes: parse either loads or reports a line, never crashes.
    InputScript s;
    std::string err;
    const char* bad[] = {"repeat", "repeat 10", "repeat 10 5 a 1 2 3", "1 2 a+", "1 2 +a", "1 2 lx", "1 2 lx++",
                         "1 2 a 99999999999999999999999", "-1 2 a", "1 -2 a", "1 2 a -1", "1 2 \xff\xfe",
                         "repeat -5 1 a", "1 2 a 4"};
    for (const char* b : bad) {
        s.parse(b, err);
        (void)s.state(0, 1000);
    }
    CHECK(s.parse("99999999999999999999 99999999999999999999 a", err));  // saturates, no overflow in state()
    (void)s.state(0, INT64_MAX);
    CHECK(s.parse("repeat 1 9223372036854775807 a 0 3", err) && s.state(3, INT64_MAX).analog[XA_A] == 0xFF);
    s.parse(std::string("1 2 a\0b", 7), err);
    std::string noise;
    for (int i = 0; i < 4096; ++i) noise += static_cast<char>((i * 131 + 7) & 0xFF);
    s.parse(noise, err);
    CHECK(true);
}

TEST(partial_values) {
    InputScript s;
    std::string err;
    CHECK(s.parse("100 50 lx=0.5+ly=-1\n200 50 rt=0.25+a=1+rx=-0.5\n300 50 ry=1+lt=0\n", err));
    const XboxPad p = s.state(0, 120);
    CHECK(p.lx == 16384 && p.ly == -32768 && p.buttons == 0);
    const XboxPad q = s.state(0, 220);
    CHECK(q.analog[XA_RT] == 64 && q.analog[XA_A] == 0xFF && q.rx == -16384 && q.lx == 0);
    CHECK(s.state(0, 320).ry == 32767 && s.state(0, 320).analog[XA_LT] == 0);
    const char* bad[] = {"1 2 lx=2", "1 2 lx=-1.5", "1 2 rt=-0.1", "1 2 lx=", "1 2 lx=abc", "1 2 start=1",
                         "1 2 lx=+0.5", "1 2 lx=1e0", "1 2 lx=nan", "1 2 q=0.5", "1 2 lx=0.5.5"};
    for (const char* b : bad) CHECK(!s.parse(b, err));
}

TEST(relative_times) {
    InputScript s;
    std::string err;
    // +ms counts from the previous timed line; repeat lines keep their own from_ms and do not move the cursor.
    CHECK(s.parse("+500 100 a\n+300 100 b\nrepeat 1000 10 x 50\n+200 100 start\n5000 10 y\n+1 10 down\n", err));
    CHECK(s.state(0, 500).analog[XA_A] == 0xFF && s.state(0, 799).analog[XA_B] == 0);
    CHECK(s.state(0, 800).analog[XA_B] == 0xFF);
    CHECK(s.state(0, 1000).buttons == XB_START && s.state(0, 999).buttons == 0);
    CHECK(s.state(0, 5001).buttons == XB_DPAD_DOWN);
    CHECK(!s.parse("+ 10 a", err) && !s.parse("+-5 10 a", err));
    CHECK(!s.parse("9223372036854775000 1 a\n+9223372036854775000 1 b", err));  // relative overflow rejected
}
