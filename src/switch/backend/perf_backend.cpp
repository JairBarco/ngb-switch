// SPDX-License-Identifier: GPL-3.0-or-later
#include "perf_backend.hpp"

#include <cstdio>

namespace ngb::sw {

LibnxPerfBackend::LibnxPerfBackend() {
    rc_apm_ = apmInitialize();
    apm_ok_ = R_SUCCEEDED(rc_apm_);
}

LibnxPerfBackend::~LibnxPerfBackend() {
    if (apm_ok_) apmExit();
}

uint32_t LibnxPerfBackend::set_config(int apm_mode, uint32_t id) {
    if (!apm_ok_) return static_cast<uint32_t>(rc_apm_);
    return static_cast<uint32_t>(apmSetPerformanceConfiguration(static_cast<ApmPerformanceMode>(apm_mode), id));
}

uint32_t LibnxPerfBackend::set_cpu_boost(platform::CpuBoost b) {
    // libnx puts the mode back to Normal in appletExit, so a crash or exit never leaves the boost on.
    return static_cast<uint32_t>(appletSetCpuBoostMode(b == platform::CpuBoost::FastLoad ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal));
}

namespace {
std::string rates_line(const char* module, const char* api, Result rc, PcvClockRatesListType type, const u32* rates, s32 n) {
    std::string s = std::string("OC_RATES module=") + module + " api=" + api + " type=" +
                    (type == PcvClockRatesListType_Discrete ? "discrete" : type == PcvClockRatesListType_Range ? "range" : "invalid") +
                    " rc=" + platform::perf_rc_text(static_cast<uint32_t>(rc)) + " count=" + std::to_string(n) + " mhz=";
    for (s32 i = 0; i < n; ++i) {
        char b[24];
        const u32 khz = rates[i] / 1000u;
        if (khz % 1000u) std::snprintf(b, sizeof b, "%s%u.%u", i ? "," : "", khz / 1000u, (khz % 1000u) / 100u);
        else std::snprintf(b, sizeof b, "%s%u", i ? "," : "", khz / 1000u);
        s += b;
    }
    return s;
}
}  // namespace

void log_clock_platform(const std::function<void(const std::string&)>& log, bool probe) {
    if (!log) return;
    struct Mod { const char* name; PcvModuleId id; PcvModule old; };
    const Mod mods[] = {{"cpu", PcvModuleId_CpuBus, PcvModule_CpuBus}, {"gpu", PcvModuleId_GPU, PcvModule_GPU}, {"emc", PcvModuleId_EMC, PcvModule_EMC}};
    static u32 rates[64];
    if (hosversionAtLeast(8, 0, 0)) {
        const Result ri = clkrstInitialize();
        if (R_FAILED(ri)) {
            log("OC_RATES api=clkrst init_rc=" + platform::perf_rc_text(static_cast<uint32_t>(ri)));
        } else {
            for (const Mod& m : mods) {
                ClkrstSession s{};
                Result rc = clkrstOpenSession(&s, m.id, 3);
                PcvClockRatesListType type = PcvClockRatesListType_Invalid;
                s32 n = 0;
                if (R_SUCCEEDED(rc)) {
                    rc = clkrstGetPossibleClockRates(&s, rates, 64, &type, &n);
                    if (R_FAILED(rc)) n = 0;
                    if (n > 64) n = 64;
                    log(rates_line(m.name, "clkrst", rc, type, rates, n));
                    // NGB_OC_PROBE=1 only (never by default): one shot, each listed CPU rate above the official 1785 MHz is
                    // requested and read back, then the CPU goes back to the rate it had.
                    if (probe && m.id == PcvModuleId_CpuBus && type == PcvClockRatesListType_Discrete) {
                        u32 orig = 0;
                        if (R_SUCCEEDED(clkrstGetClockRate(&s, &orig)) && orig) {
                            std::string p = "OC_PROBE module=cpu orig_mhz=" + std::to_string(orig / 1000000u);
                            for (s32 i = 0; i < n; ++i) {
                                if (rates[i] <= 1785000000u) continue;
                                const Result sr = clkrstSetClockRate(&s, rates[i]);
                                u32 back = 0;
                                clkrstGetClockRate(&s, &back);
                                p += " req=" + std::to_string(rates[i] / 1000000u) + ":got=" + std::to_string(back / 1000000u) +
                                     ":rc=" + platform::perf_rc_text(static_cast<uint32_t>(sr)) + ":accepted=" + (back == rates[i] ? "1" : "0");
                            }
                            clkrstSetClockRate(&s, orig);
                            u32 after = 0;
                            clkrstGetClockRate(&s, &after);
                            log(p + " restored_mhz=" + std::to_string(after / 1000000u));
                        }
                    }
                    clkrstCloseSession(&s);
                } else {
                    log(rates_line(m.name, "clkrst", rc, type, rates, 0));
                }
            }
            clkrstExit();
        }
    } else {
        const Result ri = pcvInitialize();
        if (R_FAILED(ri)) {
            log("OC_RATES api=pcv init_rc=" + platform::perf_rc_text(static_cast<uint32_t>(ri)));
        } else {
            for (const Mod& m : mods) {
                PcvClockRatesListType type = PcvClockRatesListType_Invalid;
                s32 n = 0;
                const Result rc = pcvGetPossibleClockRates(m.old, rates, 64, &type, &n);
                log(rates_line(m.name, "pcv", rc, type, rates, R_FAILED(rc) ? 0 : (n > 64 ? 64 : n)));
            }
            pcvExit();
        }
    }
    u64 hw = ~0ull;
    Result rs = splInitialize();
    if (R_SUCCEEDED(rs)) {
        rs = splGetConfig(SplConfigItem_HardwareType, &hw);
        splExit();
    }
    log(std::string("OC_SOC hw=") + (R_SUCCEEDED(rs) ? std::to_string(hw) : std::string("?")) + " name=" +
        (R_SUCCEEDED(rs) ? platform::spl_hardware_name(hw) : "unknown") + " soc=" + (R_SUCCEEDED(rs) ? platform::spl_soc_name(hw) : "unknown") +
        " rc=" + platform::perf_rc_text(static_cast<uint32_t>(rs)) + " api=spl");
}

}  // namespace ngb::sw
