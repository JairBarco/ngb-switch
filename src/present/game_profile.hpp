// SPDX-License-Identifier: GPL-3.0-or-later
// The game profile of this build, in C++: the few strings the front end shows that name the title (ADR 0048 step 2, audit R07).
// A port of another title replaces this one file; nothing else in src/present or src/switch/boot spells the title. Text only:
// no hashes, addresses or other game data (those stay local, ADR 0048 rule R1).
#pragma once

namespace ngb::profile {

constexpr const char* kSplashTitle = "Ninja Gaiden Black (ngb-switch)";   // the boot screen's heading
constexpr const char* kSetupDoneMessage = "First-time setup finished: start Ninja Gaiden Black again";   // after the first-run restart

}  // namespace ngb::profile
