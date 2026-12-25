// SPDX-License-Identifier: GPL-3.0-or-later
// The game-ngb side of the seams the NRO front end declares in lex-core headers (ADR 0048): the one place that names
// Ninja Gaiden Black's skip-intro timings. A port of another title replaces this file.
#include "intro_skip.hpp"
#include "skip_intro.hpp"

namespace ngb::platform {

const IntroSkipSchedule* intro_skip_schedule() {
    static const IntroSkipSchedule s = {&SkipIntro::start_down, SkipIntro::kFirstMs, SkipIntro::kSecondMs};
    return &s;
}

}  // namespace ngb::platform
