// SPDX-License-Identifier: GPL-3.0-or-later
// Seam for "skip intro screens": the NRO front end (lex-platform-switch) asks for the Start-press schedule here and never
// names the game's timings. The game layer (src/switch/boot/game_ngb.cpp, game-ngb) defines intro_skip_schedule();
// a port of another title returns its own times, or null for "no schedule". Pure data, no includes beyond <cstdint>.
#pragma once
#include <cstdint>

namespace ngb::platform {

struct IntroSkipSchedule {
    bool (*start_down)(std::int64_t guest_ms);   // whether Start is held at that guest time
    std::int64_t first_ms;                       // first and second press (log only)
    std::int64_t second_ms;
};

// The schedule of the game this build runs, or null when the game has none. Defined by the game layer.
const IntroSkipSchedule* intro_skip_schedule();

}  // namespace ngb::platform
