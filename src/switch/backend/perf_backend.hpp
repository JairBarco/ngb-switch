// SPDX-License-Identifier: GPL-3.0-or-later
// libnx side of the official performance configuration and CPU boost (platform/perf_config.hpp): apm
// SetPerformanceConfiguration and applet SetCpuBoostMode, the calls commercial games make. Plus read-only platform
// diagnostics for the overclock investigation: the possible clock rates per module (OC_RATES) and the SoC (OC_SOC).
// Services: "apm" (apmInitialize is ref-counted; libnx's appletInitialize already holds it for an Application) and appletOE
// (the application's ICommonStateGetter, cmd 66, [7.0.0+]). Our NPDM (tools/ngbtool/titlensp.py, from hbloader's) grants
// every service, so an installed title under Atmosphere needs nothing more; an NRO runs under hbloader's NPDM.
#pragma once
#include <switch.h>

#include <functional>
#include <string>

#include "perf_config.hpp"

namespace ngb::sw {

class LibnxPerfBackend final : public platform::IPerfBackend {
public:
    LibnxPerfBackend();
    ~LibnxPerfBackend() override;
    uint32_t set_config(int apm_mode, uint32_t id) override;
    uint32_t set_cpu_boost(platform::CpuBoost b) override;
    uint32_t init_rc() const { return rc_apm_; }

private:
    Result rc_apm_ = 0;
    bool apm_ok_ = false;
};

// Read-only: logs "OC_RATES module=cpu|gpu|emc api=clkrst|pcv type=discrete|range rc=... count=N mhz=a,b,..." (clkrst on
// [8.0.0+], pcv before) and "OC_SOC hw=<n> name=<Icosa..Aula> soc=<erista|mariko> rc=..." (spl HardwareType). Nothing is set,
// except with `probe` (NGB_OC_PROBE=1, off by default): one "OC_PROBE" line requesting each listed CPU rate above 1785 MHz with its
// read-back, then the CPU's previous rate back.
void log_clock_platform(const std::function<void(const std::string&)>& log, bool probe = false);

}  // namespace ngb::sw
