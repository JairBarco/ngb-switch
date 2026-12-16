// SPDX-License-Identifier: GPL-3.0-or-later
// libnx clock access for the opt-in overclock (platform::IClockBackend). Compiled by ./Makefile only; the host tests use
// platform::FakeClockBackend. Not built or run on a console yet: written from the libnx headers (switch/services/clkrst.h,
// pcv.h) and https://switchbrew.org/wiki/PCV, unverified on hardware.
#pragma once
#include <switch.h>

#include "overclock.hpp"

namespace ngb::sw {

// Firmware 8.0.0 and later: clkrst sessions on the CPU bus and the GPU. Older firmware: pcv. Sessions stay open for the life of
// the process so the crash path can still write the stock values back.
class LibnxClockBackend final : public platform::IClockBackend {
public:
    LibnxClockBackend();
    ~LibnxClockBackend() override;
    bool ok() const { return ok_; }   // false: the services could not be opened; every call then fails and nothing changes
    bool get_hz(platform::ClockDomain d, uint32_t* hz) override;
    bool set_hz(platform::ClockDomain d, uint32_t hz) override;
    const char* name() const override { return use_clkrst_ ? "libnx-clkrst" : "libnx-pcv"; }

private:
    bool ok_ = false;
    bool use_clkrst_ = false;
    ClkrstSession cpu_{}, gpu_{};
    bool cpu_open_ = false, gpu_open_ = false;
};

// Sleep / HOME / exit request: clocks go back to stock through platform::overclock_emergency_restore (the Session registers its
// controller there). The Session notices on its next update and the menu shows Off again. Register after the Session exists.
class ClockFocusGuard {
public:
    ClockFocusGuard();
    ~ClockFocusGuard();
    ClockFocusGuard(const ClockFocusGuard&) = delete;
    ClockFocusGuard& operator=(const ClockFocusGuard&) = delete;

private:
    static void hook_cb(AppletHookType type, void* param);
    AppletHookCookie cookie_{};
};

}  // namespace ngb::sw
