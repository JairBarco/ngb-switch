// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbox_devices.hpp"

namespace ngb::dev {

bool XboxDevices::attach(mem::MmioBus& bus) {
    // Check every window first so a failure leaves the bus unchanged (MmioBus has no remove()).
    if (bus.devices() + 3 > mem::MmioBus::kMaxDevices) return false;
    for (const DeviceWindow& w : kWindows)
        if (bus.find(w.base, 1) >= 0 || bus.find(w.base + w.size - 1, 1) >= 0) return false;
    for (unsigned i = 0; i < bus.devices(); ++i) {
        const uint32_t b = bus.base(i);
        for (const DeviceWindow& w : kWindows)
            if (b >= w.base && b - w.base < w.size) return false;  // an existing device starts inside our window
    }
    return bus.add(kWindows[0].name, kWindows[0].base, kWindows[0].size, nv2a.ops()) &&
           bus.add(kWindows[1].name, kWindows[1].base, kWindows[1].size, apu.ops()) &&
           bus.add(kWindows[2].name, kWindows[2].base, kWindows[2].size, ac97.ops());
}

void XboxDevices::reset() {
    nv2a.reset();
    apu.reset();
    ac97.reset();
}

}  // namespace ngb::dev
