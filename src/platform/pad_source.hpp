// SPDX-License-Identifier: GPL-3.0-or-later
// The gamepad seam between the boot code (lex-core: recomp_rt/rt_boot) and whoever feeds it (the Xbox gamepad bridge, the
// platform layer). Interface only: the boot code reads pads through IXboxPadSource and never names the bridge (ADR 0048,
// include direction lex-core -> lex-core). set_pad_source/pad_source are defined in xbox_pad_bridge.cpp.
#pragma once
#include <cstdint>

#include "input_map.hpp"

namespace ngb::platform {

struct XboxPadSnapshot {
    XboxPad pad;               // neutral when not connected
    bool connected = false;
    std::uint64_t seq = 0;     // increments on every publish that changed the pad or the connection
};

// What the USB/XID device model consumes. Ports 0..3 (the four controller ports).
class IXboxPadSource {
public:
    static constexpr int kPorts = 4;
    virtual ~IXboxPadSource() = default;
    virtual XboxPadSnapshot read(int port) const = 0;
    // From an XID output report (SET_REPORT): motor speeds 0..65535, left = low frequency, right = high frequency.
    virtual void rumble(int port, std::uint16_t left, std::uint16_t right) = 0;
};

// Process-wide source for the device model: set by the game NRO before the boot starts, null otherwise.
void set_pad_source(IXboxPadSource* s);
IXboxPadSource* pad_source();

}  // namespace ngb::platform
