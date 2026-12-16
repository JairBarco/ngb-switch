// SPDX-License-Identifier: GPL-3.0-or-later
// The game NRO's screen until the renderer delivers frames (ROADMAP M4/M5): the boot status as a draw list, under the
// settings overlay. Portable so the host goldens show what the console draws. Synthetic text only; no game content.
#pragma once
#include <string>
#include <vector>

#include "presenter.hpp"

namespace ngb::present {

struct BootInfo {
    std::string version;
    bool running = true;                // the boot thread has not finished
    bool paused = false;                // the guest is parked by the overlay (PauseGate::parked)
    bool pause_requested = false;
    std::string status;                 // the shareable boot report (several lines), empty while booting
    OutputMode mode = OutputMode::Handheld;
    std::uint64_t frame = 0;
};

constexpr Color kBootClear{12, 16, 28, 255};
void build_boot(DrawList& dl, Extent e, const BootInfo& info);

}  // namespace ngb::present
