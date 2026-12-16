// SPDX-License-Identifier: GPL-3.0-or-later
#include "clock_backend.hpp"

namespace ngb::sw {

using platform::ClockDomain;

LibnxClockBackend::LibnxClockBackend() {
    use_clkrst_ = hosversionAtLeast(8, 0, 0);
    if (use_clkrst_) {
        if (R_FAILED(clkrstInitialize())) return;
        cpu_open_ = R_SUCCEEDED(clkrstOpenSession(&cpu_, PcvModuleId_CpuBus, 3));
        gpu_open_ = R_SUCCEEDED(clkrstOpenSession(&gpu_, PcvModuleId_GPU, 3));
        ok_ = cpu_open_ && gpu_open_;
    } else {
        ok_ = R_SUCCEEDED(pcvInitialize());
    }
}

LibnxClockBackend::~LibnxClockBackend() {
    if (use_clkrst_) {
        if (cpu_open_) clkrstCloseSession(&cpu_);
        if (gpu_open_) clkrstCloseSession(&gpu_);
        clkrstExit();
    } else if (ok_) {
        pcvExit();
    }
}

bool LibnxClockBackend::get_hz(ClockDomain d, uint32_t* hz) {
    if (!ok_ || !hz) return false;
    u32 v = 0;
    if (use_clkrst_) {
        if (R_FAILED(clkrstGetClockRate(d == ClockDomain::Cpu ? &cpu_ : &gpu_, &v))) return false;
    } else {
        if (R_FAILED(pcvGetClockRate(d == ClockDomain::Cpu ? PcvModule_CpuBus : PcvModule_GPU, &v))) return false;
    }
    *hz = v;
    return true;
}

bool LibnxClockBackend::set_hz(ClockDomain d, uint32_t hz) {
    if (!ok_) return false;
    if (use_clkrst_) return R_SUCCEEDED(clkrstSetClockRate(d == ClockDomain::Cpu ? &cpu_ : &gpu_, hz));
    return R_SUCCEEDED(pcvSetClockRate(d == ClockDomain::Cpu ? PcvModule_CpuBus : PcvModule_GPU, hz));
}

ClockFocusGuard::ClockFocusGuard() { appletHook(&cookie_, &ClockFocusGuard::hook_cb, this); }
ClockFocusGuard::~ClockFocusGuard() { appletUnhook(&cookie_); }

void ClockFocusGuard::hook_cb(AppletHookType type, void*) {
    if (type == AppletHookType_OnExitRequest ||
        (type == AppletHookType_OnFocusState && appletGetFocusState() != AppletFocusState_InFocus))
        platform::overclock_emergency_restore();
}

}  // namespace ngb::sw
