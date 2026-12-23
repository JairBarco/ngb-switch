// SPDX-License-Identifier: GPL-3.0-or-later
// libnx clock access for the opt-in overclock (platform::IClockBackend). Compiled by ./Makefile only; the host tests use
// platform::FakeClockBackend. Not built or run on a console yet: written from the libnx headers (switch/services/clkrst.h,
// pcv.h) and https://switchbrew.org/wiki/PCV, unverified on hardware.
#pragma once
#include <switch.h>

#include <functional>
#include <string>
#include <vector>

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
    std::string last_error() const override { return last_error_; }
    // OC-3: psm battery and charger, tc skin temperature, apm mode and configuration. Each field stays -1 when its service is unavailable.
    bool read_sensors(platform::ClockSensors* s) override;
    bool ext_manager(platform::ExtClockManager* m) override;   // sys-clk ("sys:clk") via Atmosphere's sm HasService
    bool ext_manager_pause(bool pause) override;               // sys-clk SetEnabled (opt-in pause_sysclk only)
    // OC-4: the platform's possible rates per domain (read once at start) and the SoC (spl), for the data-driven ladder.
    bool get_rates(platform::ClockDomain d, std::vector<uint32_t>* rates) override;
    bool hardware(platform::ClockHardware* h) override;   // "rc=0x...(m<module>,d<description>)" of the last refused call

    // ---- Diagnostics only (rc4: the overclock option "changed nothing"). They log and read; they never change how or whether a
    // clock is set. The sink receives lines like "OC_INIT ..." / "OC_SET ..." / "OC_CLOCKS ...": libnx result codes (module 0x...,
    // description) and the READ-BACK of the real CPU, GPU and EMC rates. Setting the sink also flushes what the constructor saw.
    using LogFn = std::function<void(const std::string&)>;
    void set_log(LogFn f);
    // Reads CPU/GPU/EMC rates (clkrst/pcv get-rate, read-only) and the apm performance mode and configuration, and logs them under `tag`.
    void diag_snapshot(const char* tag);
    // Read-only EMC (memory) rate for the Info page; false when the session or call failed.
    bool get_emc_hz(uint32_t* hz);

private:
    Result rate(ClkrstSession* s, platform::ClockDomain d, u32* hz);
    Result emc_rate(u32* hz);
    void log(const std::string& s) { if (log_) log_(s); }
    LogFn log_;
    std::vector<uint32_t> rates_[platform::kClockDomains];
    platform::ClockHardware hw_;
    bool have_hw_ = false;
    void load_rates();
    ClkrstSession* session_of(platform::ClockDomain d);
    bool domain_usable(platform::ClockDomain d) const;
    std::string last_error_;
    std::string init_report_;
    Result rc_init_ = 0, rc_cpu_ = 0, rc_gpu_ = 0, rc_emc_ = 0, rc_apm_ = 0;
    ClkrstSession emc_{};
    bool emc_open_ = false, apm_ok_ = false, psm_ok_ = false, tc_ok_ = false;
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
