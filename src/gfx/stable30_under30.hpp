// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: Stable 30 tells the UNDER30 diag lines which level is in force (docs/perf/UNDER30.md "level"), so they
// print the frame time spent at each level per scene class. -1 while the mode is off: UNDER30 then prints level=-.
#pragma once
#include "stable30.hpp"
#include "under30.hpp"

namespace ngb::gfx {

static_assert(kStable30Levels <= Under30::kLevels, "UNDER30 keeps a time slot for every Stable 30 level");

inline int stable30_published_level(bool mode_on, int level) { return mode_on ? level : -1; }
inline void stable30_publish_level(bool mode_on, int level) { set_stable30_level(stable30_published_level(mode_on, level)); }

}  // namespace ngb::gfx
