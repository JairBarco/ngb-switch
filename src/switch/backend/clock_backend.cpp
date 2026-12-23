// SPDX-License-Identifier: GPL-3.0-or-later
#include "clock_backend.hpp"

#include <algorithm>
#include <cstdio>

#include "perf_config.hpp"

namespace ngb::sw {

using platform::ClockDomain;

namespace {
std::string rc_str(Result rc) {
    char b[48];
    std::snprintf(b, sizeof b, "0x%X(m%u,d%u)", static_cast<unsigned>(rc), static_cast<unsigned>(R_MODULE(rc)),
                  static_cast<unsigned>(R_DESCRIPTION(rc)));
    return b;
}
}  // namespace

LibnxClockBackend::LibnxClockBackend() {
    use_clkrst_ = hosversionAtLeast(8, 0, 0);
    const u32 hv = hosversionGet();
    char fw[40];
    std::snprintf(fw, sizeof fw, "fw=%u.%u.%u", (unsigned)HOSVER_MAJOR(hv), (unsigned)HOSVER_MINOR(hv), (unsigned)HOSVER_MICRO(hv));
    if (use_clkrst_) {
        rc_init_ = clkrstInitialize();
        if (R_FAILED(rc_init_)) {
            init_report_ = std::string("OC_INIT ") + fw + " api=clkrst init_rc=" + rc_str(rc_init_);
            return;
        }
        rc_cpu_ = clkrstOpenSession(&cpu_, PcvModuleId_CpuBus, 3);
        rc_gpu_ = clkrstOpenSession(&gpu_, PcvModuleId_GPU, 3);
        cpu_open_ = R_SUCCEEDED(rc_cpu_);
        gpu_open_ = R_SUCCEEDED(rc_gpu_);
        ok_ = cpu_open_ && gpu_open_;
        // Read-only EMC (memory) session for the read-back; nothing is ever set on it.
        rc_emc_ = clkrstOpenSession(&emc_, PcvModuleId_EMC, 3);
        emc_open_ = R_SUCCEEDED(rc_emc_);
    } else {
        rc_init_ = pcvInitialize();
        ok_ = R_SUCCEEDED(rc_init_);
    }
    psm_ok_ = R_SUCCEEDED(psmInitialize());
    tc_ok_ = R_SUCCEEDED(tcInitialize());
    if (ok_) load_rates();   // OC-4: possible rates + SoC for the data-driven ladder (read once)
    rc_apm_ = apmInitialize();
    apm_ok_ = R_SUCCEEDED(rc_apm_);
    init_report_ = std::string("OC_INIT ") + fw + " api=" + (use_clkrst_ ? "clkrst" : "pcv") + " init_rc=" + rc_str(rc_init_) +
                   " cpu_session_rc=" + rc_str(rc_cpu_) + " gpu_session_rc=" + rc_str(rc_gpu_) + " emc_session_rc=" + rc_str(rc_emc_) +
                   " apm_init_rc=" + rc_str(rc_apm_) + " usable=" + (ok_ ? "1" : "0");
}

LibnxClockBackend::~LibnxClockBackend() {
    if (apm_ok_) apmExit();
    if (tc_ok_) tcExit();
    if (psm_ok_) psmExit();
    if (use_clkrst_) {
        if (emc_open_) clkrstCloseSession(&emc_);
        if (cpu_open_) clkrstCloseSession(&cpu_);
        if (gpu_open_) clkrstCloseSession(&gpu_);
        clkrstExit();
    } else if (ok_) {
        pcvExit();
    }
}

static PcvModule pcv_module(ClockDomain d) { return d == ClockDomain::Cpu ? PcvModule_CpuBus : d == ClockDomain::Gpu ? PcvModule_GPU : PcvModule_EMC; }

ClkrstSession* LibnxClockBackend::session_of(ClockDomain d) { return d == ClockDomain::Cpu ? &cpu_ : d == ClockDomain::Gpu ? &gpu_ : &emc_; }
bool LibnxClockBackend::domain_usable(ClockDomain d) const { return d == ClockDomain::Emc ? (use_clkrst_ ? emc_open_ : ok_) : ok_; }

Result LibnxClockBackend::rate(ClkrstSession* s, ClockDomain d, u32* hz) {
    *hz = 0;
    if (use_clkrst_) return clkrstGetClockRate(s, hz);
    return pcvGetClockRate(pcv_module(d), hz);
}

Result LibnxClockBackend::emc_rate(u32* hz) {
    *hz = 0;
    if (use_clkrst_) return emc_open_ ? clkrstGetClockRate(&emc_, hz) : rc_emc_;
    return pcvGetClockRate(PcvModule_EMC, hz);
}

bool LibnxClockBackend::get_emc_hz(uint32_t* hz) {
    u32 v = 0;
    if (R_FAILED(emc_rate(&v)) || !hz) return false;
    *hz = v;
    return true;
}

// Possible rates, ascending, zeros dropped. A discrete list is used as is; a range list gives its two ends (no steps are invented).
void LibnxClockBackend::load_rates() {
    static u32 buf[64];
    for (int i = 0; i < platform::kClockDomains; ++i) {
        const ClockDomain d = static_cast<ClockDomain>(i);
        if (!domain_usable(d)) continue;
        PcvClockRatesListType type = PcvClockRatesListType_Invalid;
        s32 n = 0;
        Result rc;
        if (use_clkrst_) rc = clkrstGetPossibleClockRates(session_of(d), buf, 64, &type, &n);
        else rc = pcvGetPossibleClockRates(pcv_module(d), buf, 64, &type, &n);
        if (R_FAILED(rc) || n <= 0) continue;
        if (n > 64) n = 64;
        std::vector<uint32_t>& out = rates_[i];
        if (type == PcvClockRatesListType_Range) {
            if (n >= 2) { out.push_back(buf[0]); out.push_back(buf[n - 1]); }
        } else if (type == PcvClockRatesListType_Discrete) {
            for (s32 k = 0; k < n; ++k) if (buf[k]) out.push_back(buf[k]);
        }
        std::sort(out.begin(), out.end());
    }
    u64 hw = ~0ull;
    if (R_SUCCEEDED(splInitialize())) {
        if (R_SUCCEEDED(splGetConfig(SplConfigItem_HardwareType, &hw))) {
            have_hw_ = true;
            hw_.hw_type = static_cast<int>(hw);
            hw_.mariko = std::string(platform::spl_soc_name(hw)) == "mariko";
            hw_.name = platform::spl_hardware_name(hw);
        }
        splExit();
    }
}

bool LibnxClockBackend::get_rates(ClockDomain d, std::vector<uint32_t>* rates) {
    const std::vector<uint32_t>& v = rates_[static_cast<int>(d)];
    if (v.empty() || !rates) return false;
    *rates = v;
    return true;
}

bool LibnxClockBackend::hardware(platform::ClockHardware* h) {
    if (!have_hw_ || !h) return false;
    *h = hw_;
    return true;
}

// rc11b: sys-clk (github.com/retronx-team/sys-clk) re-sets its own clock targets on every poll and caps the GPU at 614.4 MHz in
// handheld on battery on Mariko. Found through Atmosphere's sm extension HasService (command 65100, the same call libstratosphere's
// smAtmosphereHasService makes: tipc from 12.0.0) so that a missing service is never waited for; then its IPC API version
// (sys-clk command 0, GetApiVersion). Read-only: nothing is changed in sys-clk.
bool LibnxClockBackend::ext_manager(platform::ExtClockManager* m) {
    const SmServiceName name = smEncodeName("sys:clk");
    u8 has = 0;
    const Result rc = hosversionAtLeast(12, 0, 0) ? tipcDispatchInOut(smGetServiceSessionTipc(), 65100, name, has)
                                                  : serviceDispatchInOut(smGetServiceSession(), 65100, name, has);
    if (R_FAILED(rc) || !(has & 1)) return false;   // not Atmosphere (command unknown) or no sys-clk running
    m->name = "sys-clk";
    m->api = -1;
    Service srv;
    if (R_SUCCEEDED(smGetService(&srv, "sys:clk"))) {
        u32 ver = 0;
        if (R_SUCCEEDED(serviceDispatchOut(&srv, 0, ver))) m->api = static_cast<int>(ver);
        serviceClose(&srv);
    }
    return true;
}

// sys-clk IPC SetEnabled (command 7, one u8): 0 stops it applying its targets (its next poll resets the clocks to stock once,
// RefreshContext), 1 gives it back. In memory only: a reboot also re-enables it. Opt-in pause_sysclk only; never by default.
bool LibnxClockBackend::ext_manager_pause(bool pause) {
    Service srv;
    if (R_FAILED(smGetService(&srv, "sys:clk"))) return false;
    const u8 enabled = pause ? 0 : 1;
    const Result rc = serviceDispatchIn(&srv, 7, enabled);
    serviceClose(&srv);
    if (R_FAILED(rc)) { last_error_ = "sys-clk SetEnabled rc=" + rc_str(rc); return false; }
    return true;
}

bool LibnxClockBackend::read_sensors(platform::ClockSensors* s) {
    if (!s) return false;
    bool any = false;
    if (psm_ok_) {
        u32 pct = 0;
        if (R_SUCCEEDED(psmGetBatteryChargePercentage(&pct))) { s->battery_pct = static_cast<int>(pct); any = true; }
        PsmChargerType ch = PsmChargerType_Unconnected;
        if (R_SUCCEEDED(psmGetChargerType(&ch))) s->charging = ch != PsmChargerType_Unconnected;
    }
    if (tc_ok_) {
        s32 mc = 0;
        if (R_SUCCEEDED(tcGetSkinTemperatureMilliC(&mc))) { s->skin_mc = static_cast<int>(mc); any = true; }
    }
    if (apm_ok_) {
        ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
        u32 conf = 0;
        if (R_SUCCEEDED(apmGetPerformanceMode(&mode))) {
            s->apm_mode = static_cast<int>(mode);
            if (R_SUCCEEDED(apmGetPerformanceConfiguration(mode, &conf))) s->apm_conf = static_cast<int>(conf);
            any = true;
        }
    }
    return any;
}

void LibnxClockBackend::set_log(LogFn f) {
    log_ = std::move(f);
    if (!init_report_.empty()) log(init_report_);
}

bool LibnxClockBackend::get_hz(ClockDomain d, uint32_t* hz) {
    if (!hz || !domain_usable(d)) return false;
    u32 v = 0;
    const Result rc = rate(session_of(d), d, &v);
    if (R_FAILED(rc)) {
        log(std::string("OC_GET dom=") + (d == ClockDomain::Cpu ? "cpu" : d == ClockDomain::Gpu ? "gpu" : "emc") + " rc=" + rc_str(rc));
        return false;
    }
    *hz = v;
    return true;
}

bool LibnxClockBackend::set_hz(ClockDomain d, uint32_t hz) {
    if (!domain_usable(d)) return false;
    ClkrstSession* s = session_of(d);
    u32 before = 0, after = 0;
    const Result rb = rate(s, d, &before);   // read-back before the set ...
    const Result rs = use_clkrst_ ? clkrstSetClockRate(s, hz)
                                  : pcvSetClockRate(pcv_module(d), hz);
    const Result ra = rate(s, d, &after);    // ... and right after it: did the rate actually move?
    char b[256];
    std::snprintf(b, sizeof b, "OC_SET dom=%s api=%s requested_hz=%u before_hz=%u before_rc=%s set_rc=%s after_hz=%u after_rc=%s moved=%d",
                  d == ClockDomain::Cpu ? "cpu" : d == ClockDomain::Gpu ? "gpu" : "emc", use_clkrst_ ? "clkrst" : "pcv", (unsigned)hz, (unsigned)before,
                  rc_str(rb).c_str(), rc_str(rs).c_str(), (unsigned)after, rc_str(ra).c_str(), after != before ? 1 : 0);
    log(b);
    if (R_FAILED(rs)) last_error_ = "rc=" + rc_str(rs); else last_error_.clear();
    return R_SUCCEEDED(rs);
}

void LibnxClockBackend::diag_snapshot(const char* tag) {
    u32 c = 0, g = 0, e = 0;
    const Result rc_c = ok_ ? rate(&cpu_, ClockDomain::Cpu, &c) : rc_cpu_;
    const Result rc_g = ok_ ? rate(&gpu_, ClockDomain::Gpu, &g) : rc_gpu_;
    const Result rc_e = emc_rate(&e);
    ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
    u32 conf = 0;
    Result rc_m = rc_apm_, rc_f = rc_apm_;
    if (apm_ok_) {
        rc_m = apmGetPerformanceMode(&mode);
        if (R_SUCCEEDED(rc_m)) rc_f = apmGetPerformanceConfiguration(mode, &conf);
    }
    char b[512];
    std::snprintf(b, sizeof b,
                  "OC_CLOCKS tag=%s cpu_hz=%u(%s) gpu_hz=%u(%s) emc_hz=%u(%s) apm_mode=%d(%s) apm_conf=0x%08X(%s) op_mode=%s",
                  tag, (unsigned)c, rc_str(rc_c).c_str(), (unsigned)g, rc_str(rc_g).c_str(), (unsigned)e, rc_str(rc_e).c_str(),
                  static_cast<int>(mode), rc_str(rc_m).c_str(), (unsigned)conf, rc_str(rc_f).c_str(),
                  appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
    log(b);
}

ClockFocusGuard::ClockFocusGuard() { appletHook(&cookie_, &ClockFocusGuard::hook_cb, this); }
ClockFocusGuard::~ClockFocusGuard() { appletUnhook(&cookie_); }

void ClockFocusGuard::hook_cb(AppletHookType type, void*) {
    // rc10.1: an exit request (HOME close) ends the process: everything back to the official stock; losing the focus (HOME,
    // sleep) only undoes what the overclock changed (the CPU boost of the boot may be on legitimately).
    if (type == AppletHookType_OnExitRequest) platform::overclock_emergency_restore("applet-exit");
    else if (type == AppletHookType_OnFocusState && appletGetFocusState() != AppletFocusState_InFocus)
        platform::overclock_emergency_restore("focus-lost");
}

}  // namespace ngb::sw
