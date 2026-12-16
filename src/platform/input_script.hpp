// SPDX-License-Identifier: GPL-3.0-or-later
// Scripted gamepad input for runs without a person (the host boot harness, test runs): a list of timed presses,
// evaluated against the guest clock. Pure logic, no I/O beyond parsing a string.
//
// Format, one event per line ('#' starts a comment, blank lines ignored):
//   <at_ms> <hold_ms> <controls> [port]
// controls: '+'-joined names, case-insensitive: start back a b x y black white lt rt up down left right ls rs,
// and stick deflections lx-, lx+, ly-, ly+, rx-, rx+, ry-, ry+ (full travel; y+ is up). port 0..3, default 0.
// Example: "8000 150 start" presses Start at 8 s of guest time for 150 ms; "+" chains a chord: "20000 100 a+up".
// Partial values: "lx=-0.5" (sticks, -1..1) and "rt=0.25" (analog buttons a b x y black white lt rt, 0..1), e.g.
// "1000 500 lx=0.3+ly=1" walks slowly forward-right. A time written "+<ms>" is relative to the previous timed
// line's time (the first counts from 0), so a menu sequence reads "+800 100 a" / "+600 100 down" / "+600 100 a".
// A line may also be "repeat <every_ms> <hold_ms> <controls> [from_ms] [port]": a press every every_ms from
// from_ms (default 0), for menus that need several confirmations.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "input_map.hpp"

namespace ngb::platform {

struct ScriptedPress {
    int64_t at_ms = 0, hold_ms = 0, every_ms = 0;  // every_ms > 0: repeats from at_ms on
    unsigned port = 0;
    XboxPad pad;  // what is held during the press
};

class InputScript {
public:
    // Parses `text`; false with `err` naming the first bad line (nothing loaded then).
    bool parse(const std::string& text, std::string& err);
    // State of `port` at guest time t_ms: every press active at t combined (buttons OR, analog max, sticks last).
    XboxPad state(unsigned port, int64_t t_ms) const;
    bool connected(unsigned port) const { return port < 4 && (ports_ & (1u << port)); }
    size_t size() const { return presses_.size(); }

private:
    std::vector<ScriptedPress> presses_;
    unsigned ports_ = 1;  // port 0 always has a pad; others when a line names them
};

}  // namespace ngb::platform
