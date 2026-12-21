// SPDX-License-Identifier: GPL-3.0-or-later
// Official performance configuration and CPU boost mode (rc10): what commercial games do through apm and applet, never an
// overclock. At boot the title asks apm for the highest OFFICIAL configuration of the current operation mode (handheld
// 0x92220007 = CPU 1020 / GPU 460.8 / EMC 1600 MHz, docked 0x00010001 = CPU 1020 / GPU 768 / EMC 1600 MHz) and asks again after
// each docked/handheld change; while the game boots (splash, guest setup, pipeline prewarm) it asks for the official CPU boost
// mode (FastLoad: CPU 1785 MHz, GPU held at 76.8 MHz) and goes back to Normal before the first game frame.
// The opt-in overclock (overclock.hpp) stays on top: no boost while a user profile is active or the menu is open, and the
// remembered profile is applied after the boost has ended, so its "stock" reading is the official configuration.
// Pure logic: the libnx calls are behind IPerfBackend (src/switch/backend/perf_backend.cpp); the host tests use a fake.
// Values: https://switchbrew.org/wiki/PTM_services (PerformanceConfiguration table), libnx apm.h / applet.h.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "applet_state.hpp"

namespace ngb::platform {

// One row of the documented apm PerformanceConfiguration table (clocks in kHz).
struct PerfConfigInfo {
    uint32_t id;
    uint32_t cpu_khz, gpu_khz, emc_khz;
};
const PerfConfigInfo* perf_config_info(uint32_t id);   // nullptr when the id is not in the table
// "0x92220007(cpu=1020 gpu=460.8 emc=1600)" or "0x12345678(unknown)".
std::string perf_config_text(uint32_t id);

// apm PerformanceMode for an operation mode: 0 Normal (handheld), 1 Boost (docked).
constexpr int apm_perf_mode(OpMode m) { return m == OpMode::Docked ? 1 : 0; }

// The official configurations to request for a mode, best first; the controller takes the first one apm accepts.
// Handheld: 0x92220007 (GPU 460.8, EMC 1600), 0x92220008 (GPU 460.8, EMC 1331.2), 0x00020004 (GPU 384), 0x00020003 (the
// default). Docked: 0x00010001 (GPU 768, only while docked), 0x00010000 (GPU 384). SDEV-only 0x00010002 / 0x00020002 and the
// boost rows 0x92220009..0x9222000C (selected by the CPU boost mode, not by us) are never requested.
struct PerfCandidates {
    const uint32_t* ids;
    int count;
};
PerfCandidates official_perf_candidates(OpMode m);

// libnx ApmCpuBoostMode values (appletSetCpuBoostMode takes 0 or 1 only).
enum class CpuBoost : uint8_t { Normal = 0, FastLoad = 1 };
const char* cpu_boost_name(CpuBoost b);   // "normal" / "fastload"

struct BoostInputs {
    bool booting = false;          // no game frame yet (splash, guest setup, pipeline prewarm before the title)
    bool ingame_load = false;      // in game: loading or prewarming (only honoured with allow_ingame)
    bool allow_ingame = false;     // NGB_BOOST_INGAME=1: boost on in-game loads too (off by default: the GPU drops to 76.8 MHz)
    bool user_overclock = false;   // an opt-in overclock profile is active: it wins, no boost
    bool menu_open = false;        // the overlay is open: the player may pick a profile, whose stock reading must not be the boost
    bool failed = false;           // the boot failed or the setup restart is showing its message: nothing to speed up
    uint32_t official_cpu_khz = 0; // CPU of the official configuration in force (0 unknown): no boost when it is already faster
};
constexpr uint32_t kBoostCpuKhz = 1785000u;
// Wanted boost mode and a short reason for the log ("boot", "ingame-load", "user-overclock", "menu", "gameplay", ...).
CpuBoost wanted_cpu_boost(const BoostInputs& in, const char** reason = nullptr);

// Edge detector for the applet focus: true once when the title is back in focus after HOME, a library applet or sleep. The
// system may reset the performance configuration while the title is away, so the main loop asks for the official one again.
class FocusRegain {
public:
    bool update(bool in_focus) {
        const bool regained = in_focus && !in_focus_;
        in_focus_ = in_focus;
        return regained;
    }

private:
    bool in_focus_ = true;   // a title starts in focus
};

// libnx Result formatting without libnx: "0x0(m0,d0)".
std::string perf_rc_text(uint32_t rc);

class IPerfBackend {
public:
    virtual ~IPerfBackend() = default;
    // libnx Result (0 = success) of apmSetPerformanceConfiguration(apm_mode, id).
    virtual uint32_t set_config(int apm_mode, uint32_t id) = 0;
    // libnx Result of appletSetCpuBoostMode(b).
    virtual uint32_t set_cpu_boost(CpuBoost b) = 0;
};

class PerfController {
public:
    using LogFn = std::function<void(const std::string&)>;
    PerfController(IPerfBackend& be, LogFn log) : be_(be), log_(std::move(log)) {}
    // Requests the best official configuration apm accepts for `m`; one PERF_CONFIG line per attempt. `why`: "boot", "mode-change".
    // Returns the accepted id, 0 when every candidate was refused.
    uint32_t apply_official(OpMode m, const char* why);
    // Calls the backend only when the wanted mode changes (and logs PERF_BOOST with its Result). A refused request is not retried
    // until the wanted mode changes again.
    void update_boost(const BoostInputs& in);
    uint32_t config() const { return config_; }
    uint32_t official_cpu_khz() const;
    CpuBoost boost() const { return boost_; }
    CpuBoost wanted() const { return wanted_; }

private:
    void log(const std::string& s) { if (log_) log_(s); }
    IPerfBackend& be_;
    LogFn log_;
    uint32_t config_ = 0;
    CpuBoost boost_ = CpuBoost::Normal;    // what the system was last told (successfully)
    CpuBoost wanted_ = CpuBoost::Normal;   // what was last asked for
};

// spl HardwareType (SplConfigItem_HardwareType) name: 0 Icosa, 1 Copper (Erista), 2 Hoag, 3 Iowa, 4 Calcio, 5 Aula (Mariko).
const char* spl_hardware_name(uint64_t hw);
const char* spl_soc_name(uint64_t hw);   // "erista" / "mariko" / "unknown"

}  // namespace ngb::platform
