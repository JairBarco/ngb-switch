// SPDX-License-Identifier: GPL-3.0-or-later
#include "perf_config.hpp"

#include <cstdio>

namespace ngb::platform {

namespace {
// https://switchbrew.org/wiki/PTM_services, PerformanceConfiguration (CPU / GPU / EMC in kHz).
constexpr PerfConfigInfo kTable[] = {
    {0x00010000u, 1020000u, 384000u, 1600000u}, {0x00010001u, 1020000u, 768000u, 1600000u},
    {0x00010002u, 1224000u, 691200u, 1600000u}, {0x00020000u, 1020000u, 230400u, 1600000u},
    {0x00020001u, 1020000u, 307200u, 1600000u}, {0x00020002u, 1224000u, 230400u, 1600000u},
    {0x00020003u, 1020000u, 307200u, 1331200u}, {0x00020004u, 1020000u, 384000u, 1331200u},
    {0x00020005u, 1020000u, 307200u, 1065600u}, {0x00020006u, 1020000u, 384000u, 1065600u},
    {0x92220007u, 1020000u, 460800u, 1600000u}, {0x92220008u, 1020000u, 460800u, 1331200u},
    {0x92220009u, 1785000u, 76800u, 1600000u},  {0x9222000Au, 1785000u, 76800u, 1331200u},
    {0x9222000Bu, 1020000u, 76800u, 1600000u},  {0x9222000Cu, 1020000u, 76800u, 1331200u},
};
constexpr uint32_t kHandheld[] = {0x92220007u, 0x92220008u, 0x00020004u, 0x00020003u};
constexpr uint32_t kDocked[] = {0x00010001u, 0x00010000u};

std::string mhz(uint32_t khz) {
    char b[24];
    if (khz % 1000u) std::snprintf(b, sizeof b, "%u.%u", khz / 1000u, (khz % 1000u) / 100u);
    else std::snprintf(b, sizeof b, "%u", khz / 1000u);
    return b;
}
}  // namespace

const PerfConfigInfo* perf_config_info(uint32_t id) {
    for (const PerfConfigInfo& e : kTable)
        if (e.id == id) return &e;
    return nullptr;
}

std::string perf_config_text(uint32_t id) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", id);
    const PerfConfigInfo* e = perf_config_info(id);
    if (!e) return std::string(b) + "(unknown)";
    return std::string(b) + "(cpu=" + mhz(e->cpu_khz) + " gpu=" + mhz(e->gpu_khz) + " emc=" + mhz(e->emc_khz) + ")";
}

PerfCandidates official_perf_candidates(OpMode m) {
    if (m == OpMode::Docked) return {kDocked, static_cast<int>(sizeof kDocked / sizeof kDocked[0])};
    return {kHandheld, static_cast<int>(sizeof kHandheld / sizeof kHandheld[0])};
}

const char* cpu_boost_name(CpuBoost b) { return b == CpuBoost::FastLoad ? "fastload" : "normal"; }

CpuBoost wanted_cpu_boost(const BoostInputs& in, const char** reason) {
    const char* why = "gameplay";
    CpuBoost want = CpuBoost::Normal;
    if (in.user_overclock) why = "user-overclock";
    else if (in.menu_open) why = "menu";
    else if (in.failed) why = "boot-ended";
    else if (in.official_cpu_khz >= kBoostCpuKhz) why = "official-config-faster";
    else if (in.booting) { want = CpuBoost::FastLoad; why = "boot"; }
    else if (in.ingame_load && in.allow_ingame) { want = CpuBoost::FastLoad; why = "ingame-load"; }
    if (reason) *reason = why;
    return want;
}

std::string perf_rc_text(uint32_t rc) {
    char b[48];
    std::snprintf(b, sizeof b, "0x%X(m%u,d%u)", rc, rc & 0x1FFu, (rc >> 9) & 0x1FFFu);
    return b;
}

uint32_t PerfController::apply_official(OpMode m, const char* why) {
    const PerfCandidates c = official_perf_candidates(m);
    const int apm_mode = apm_perf_mode(m);
    for (int i = 0; i < c.count; ++i) {
        const uint32_t rc = be_.set_config(apm_mode, c.ids[i]);
        log(std::string("PERF_CONFIG why=") + why + " mode=" + (m == OpMode::Docked ? "docked" : "handheld") + " api=apmSetPerformanceConfiguration apm_mode=" +
            std::to_string(apm_mode) + " try=" + std::to_string(i + 1) + "/" + std::to_string(c.count) + " conf=" + perf_config_text(c.ids[i]) +
            " rc=" + perf_rc_text(rc) + " ok=" + (rc == 0 ? "1" : "0"));
        if (rc == 0) {
            config_ = c.ids[i];
            return config_;
        }
    }
    config_ = 0;
    return 0;
}

uint32_t PerfController::official_cpu_khz() const {
    const PerfConfigInfo* e = perf_config_info(config_);
    return e ? e->cpu_khz : 0;
}

void PerfController::update_boost(const BoostInputs& in) {
    const char* why = "";
    const CpuBoost want = wanted_cpu_boost(in, &why);
    if (want == wanted_) return;
    wanted_ = want;
    const uint32_t rc = be_.set_cpu_boost(want);
    if (rc == 0) boost_ = want;
    log(std::string("PERF_BOOST api=appletSetCpuBoostMode mode=") + cpu_boost_name(want) + " reason=" + why + " rc=" + perf_rc_text(rc) +
        " ok=" + (rc == 0 ? "1" : "0") + " now=" + cpu_boost_name(boost_));
}

const char* spl_hardware_name(uint64_t hw) {
    static const char* const n[] = {"Icosa", "Copper", "Hoag", "Iowa", "Calcio", "Aula"};
    return hw < sizeof n / sizeof n[0] ? n[hw] : "unknown";
}

const char* spl_soc_name(uint64_t hw) {
    if (hw <= 1) return "erista";
    if (hw <= 5) return "mariko";
    return "unknown";
}

}  // namespace ngb::platform
