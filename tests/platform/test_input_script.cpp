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
