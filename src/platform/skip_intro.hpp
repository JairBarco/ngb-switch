// SPDX-License-Identifier: GPL-3.0-or-later
// "Skip intro screens" (settings key skip_intro, default off; docs/perf/BOOT_TIME.md section 7, OPEN_QUESTIONS BOOT-SKIP).
// The game itself lets a player skip its notice screens and its intro movie with Start: a press during the notices is
// ignored for roughly the first 10 s of guest time and skips them afterwards, and a press during the movie skips it.
// This schedule presses Start twice at fixed guest times, exactly what a player would do, as ordinary controller input
// (XboxPadBridge::set_start_inject). Nothing in the game is patched or skipped by us; when the game does not react (a
// press outside what it accepts) it simply plays on. The two presses are the only ones: a third would land on the
// title screen's own "press Start" and open the menu for the player. Pure logic, guest time in, one bool out.
#pragma once
#include <cstdint>

namespace ngb::platform {

struct SkipIntro {
    // Guest times of the presses (ms since the guest's first instruction) and how long Start is held. The first is
    // just after the notices accept a skip (about 10 s measured on the host harness: a press at 9.0 s is ignored, one
    // at 10.0 s skips); the second is one second later, inside the movie that follows at once.
    static constexpr std::int64_t kFirstMs = 10500;
    static constexpr std::int64_t kSecondMs = 11500;
    static constexpr std::int64_t kHoldMs = 200;

    // Whether Start is held at guest time `guest_ms`.
    static bool start_down(std::int64_t guest_ms) {
        return (guest_ms >= kFirstMs && guest_ms < kFirstMs + kHoldMs) ||
               (guest_ms >= kSecondMs && guest_ms < kSecondMs + kHoldMs);
    }
};

}  // namespace ngb::platform
