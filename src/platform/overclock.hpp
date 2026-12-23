// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in overclock (ADR2-Q6 as decided by the founder, 2026-12-16; OC-1 2026-12-17): profiles Off / Mild / Boosted, applied when
// the user selects one in the menu (or at launch if remembered), and always put back to the stock values on exit, crash and sleep.
// Pure logic behind a small clock interface: the libnx backend (src/switch/backend/clock_backend.cpp, pcv / clkrst) and the
// FakeClockBackend used by the host tests are the two implementations. Design: docs/architecture/SETTINGS.md section 10.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "applet_state.hpp"
#include "../settings/settings.hpp"

namespace ngb::platform {

using ngb::settings::OverclockProfile;

enum class ClockDomain : uint8_t { Cpu, Gpu, Emc };
constexpr int kClockDomains = 3;

// What the controller needs from the console. Frequencies are in Hz. Both calls return false on any failure.
class IClockBackend {
public:
    virtual ~IClockBackend() = default;
    virtual bool get_hz(ClockDomain d, uint32_t* hz) = 0;
    virtual bool set_hz(ClockDomain d, uint32_t hz) = 0;
    virtual const char* name() const = 0;
    // Text for the last failed call (libnx result code), empty when none or unknown. Shown as "failed rc=..." in the overlay.
    virtual std::string last_error() const { return std::string(); }
    // Optional sensors for the guards and the revert diagnosis (psm battery, tc/ts skin temperature, apm mode and configuration).
    // Returns false when this backend cannot read any of them; individual fields are -1 when unknown.
    virtual bool read_sensors(struct ClockSensors*) { return false; }
    // rc11b console (Mariko OLED, founder 2026-12-23): another clock manager can own the clocks. sys-clk re-sets its own target
    // on every poll and caps the GPU at 614.4 MHz in handheld on battery on Mariko (GetMaxAllowedHz in its clock_manager.cpp),
    // so a profile above that is undone within a second. Detection only: the game reports the cap, it never overrides it.
    virtual bool ext_manager(struct ExtClockManager*) { return false; }   // false: none found or cannot tell
    // Separate opt-in (Overclock settings, pause_sysclk, off by default): pause / resume the other manager. False = failed.
    virtual bool ext_manager_pause(bool /*pause*/) { return false; }
    // The platform's possible rates for a domain (clkrst / pcv GetPossibleClockRates), ascending Hz. False when unknown: the
    // controller then uses the static table (CPU and GPU only, EMC untouched).
    virtual bool get_rates(ClockDomain, std::vector<uint32_t>*) { return false; }
    // SoC / hardware type (spl). hw_type -1 = unknown.
    virtual bool hardware(struct ClockHardware*) { return false; }
};

struct ClockHardware {
    int hw_type = -1;        // spl HardwareType: 0 Icosa, 1 Copper (Erista), 2 Hoag (Lite), 3 Iowa, 4 Calcio, 5 Aula (OLED) (Mariko)
    bool mariko = false;
    std::string name;        // "icosa", "aula", ... for the log
};

struct ClockSensors {
    int skin_mc = -1;        // skin temperature in milli-degrees C
    int battery_pct = -1;    // 0-100
    bool charging = false;   // a charger is connected
    int apm_mode = -1;       // apm performance mode (0 handheld, 1 docked), for diagnosing a revert
    int apm_conf = -1;       // apm performance configuration id
};

struct ExtClockManager {
    std::string name;        // "sys-clk"
    int api = -1;            // its IPC API version, -1 unknown
};

// In-memory clocks for host tests: starts at a configurable "stock", records every set call, can be told to fail.
class FakeClockBackend : public IClockBackend {
public:
    uint32_t cpu_hz = 1020000000u;
    uint32_t gpu_hz = 768000000u;
    uint32_t emc_hz = 1331200000u;
    std::vector<uint32_t> rates[kClockDomains];   // possible rates per domain (ascending); empty = get_rates() fails
    uint32_t max_cpu_hz = 0, max_gpu_hz = 0, max_emc_hz = 0;   // 0 = none. The OS snaps a request above this down to it (rc9: 1963 -> 1785)
    ClockHardware hw;
    bool has_hw = false;
    bool fail_get = false;
    ClockSensors sensors;     // returned by read_sensors() when has_sensors
    bool has_sensors = false;
    std::string error_text;   // returned by last_error() after a refused set call (tests)
    bool fail_set_cpu = false, fail_set_gpu = false, fail_set_emc = false;
    struct Call { ClockDomain d; uint32_t hz; };
    std::vector<Call> calls;

    uint32_t& slot(ClockDomain d) { return d == ClockDomain::Cpu ? cpu_hz : d == ClockDomain::Gpu ? gpu_hz : emc_hz; }
    bool get_hz(ClockDomain d, uint32_t* hz) override {
        if (fail_get) return false;
        *hz = slot(d);
        return true;
    }
    bool set_hz(ClockDomain d, uint32_t hz) override {
        if (d == ClockDomain::Cpu ? fail_set_cpu : d == ClockDomain::Gpu ? fail_set_gpu : fail_set_emc) { error_text = "rc=0xFAKE"; return false; }
        calls.push_back({d, hz});
        const uint32_t cap = d == ClockDomain::Cpu ? max_cpu_hz : d == ClockDomain::Gpu ? max_gpu_hz : max_emc_hz;
        slot(d) = (cap != 0 && hz > cap) ? cap : hz;   // accepted, but the rate that sticks is the OS's own limit
        return true;
    }
    bool get_rates(ClockDomain d, std::vector<uint32_t>* r) override {
        const auto& v = rates[static_cast<int>(d)];
        if (v.empty()) return false;
        *r = v;
        return true;
    }
    bool hardware(ClockHardware* h) override { if (!has_hw) return false; *h = hw; return true; }
    const char* name() const override { return "fake"; }
    std::string last_error() const override { return error_text; }
    bool read_sensors(ClockSensors* s) override { if (!has_sensors) return false; *s = sensors; return true; }
    // What the OS does behind the app's back (apm performance mode change, resume): moves the clocks without a call from us.
    void os_sets(uint32_t cpu, uint32_t gpu) { cpu_hz = cpu; gpu_hz = gpu; }
    // A sys-clk stand-in: while present, ext_tick() puts its own GPU rate back (what its poll does).
    bool ext_present = false;
    uint32_t ext_gpu_hz = 614400000u;
    bool ext_paused = false, fail_ext_pause = false;
    int ext_pause_calls = 0;
    bool ext_manager(ExtClockManager* m) override { if (!ext_present) return false; m->name = "sys-clk"; m->api = 4; return true; }
    bool ext_manager_pause(bool pause) override {
        if (!ext_present || fail_ext_pause) return false;
        ++ext_pause_calls;
        ext_paused = pause;
        return true;
    }
    void ext_tick() { if (ext_present && !ext_paused) gpu_hz = ext_gpu_hz; }
};

// ---- the profile table -------------------------------------------------------------------------------------
// Absolute targets. The controller never lowers a clock below what the system runs at when the profile is selected, so a
// target at or under the stock value changes nothing. Memory (EMC) is left alone.
struct ClockTarget { uint32_t cpu_hz, gpu_hz, emc_hz = 0; };   // emc_hz 0 = leave memory alone (the static table never sets it)

struct OverclockEntry {
    OverclockProfile profile;
    const char* name;        // "Off", "Mild", "Boosted"
    ClockTarget docked;
    ClockTarget handheld;    // always at or below docked
};

constexpr int kOverclockProfiles = 4;
extern const OverclockEntry kOverclockTable[kOverclockProfiles];

// Hard ceilings the controller enforces whatever the table says (a table typo must not exceed them). They sit inside the
// documented Switch ranges: CPU steps up to 1785 MHz (official boost mode) and GPU steps up to 921.6 MHz
// (https://switchbrew.org/wiki/PCV, unverified here; the values are not read from the console). Handheld GPU stops at the
// official docked maximum, 768 MHz. EMC (memory) is never set.
constexpr ClockTarget kSafeMaxDocked = {2295000000u, 921600000u};
constexpr ClockTarget kSafeMaxHandheld = {2091000000u, 921600000u};
// EMC ceilings for the data-driven ladder: Mariko LPDDR4X up to 2131.2 MHz, anything else (Erista, unknown) stays at the stock 1600 MHz top.
constexpr uint32_t kEmcMaxMarikoHz = 2131200000u, kEmcMaxOtherHz = 1600000000u;
constexpr uint32_t kDocumentedCpuMaxHz = 2295000000u;   // hard max of any profile (official boost is 1785; above it is overclocking)
constexpr uint32_t kDocumentedGpuMaxHz = 921600000u;    // the GPU's top documented step
constexpr uint32_t kOfficialCpuBoostHz = 1785000000u;

// Guards (OC-3). Skin temperature at or above kTempBackOffMc, or handheld on battery under kBatteryMinPct, puts the stock clocks back
// and refuses a new selection until the condition clears. Thresholds are conservative guesses, console-owed.
constexpr int kTempBackOffMc = 48000;
constexpr int kBatteryMinPct = 20;
// Verify cadence: fast right after a set or a revert, then doubling up to kVerifyMaxMs; with kPersistentReverts reverts inside
// kPersistentWindowMs the OS is clearly fighting and the cadence stays at kVerifyStuckMs (no hammering).
constexpr uint32_t kVerifyFastMs = 1000, kVerifyMaxMs = 5000, kVerifyStuckMs = 10000;
constexpr uint32_t kPersistentWindowMs = 60000;
constexpr int kPersistentReverts = 8;

// The ladder (OC-4): picks a rung of the platform's own rate list. `rates` ascending; only rates above `stock` and at or below `cap`
// count; `num`/`den` of them up (1/3, 2/3, 3/3 = the top rung). Returns 0 when no rung qualifies (leave the clock alone).
uint32_t ladder_pick(const std::vector<uint32_t>& rates, uint32_t stock, uint32_t cap, int num, int den);

// One line for the menu: what a profile does ("Mild: CPU 1963 / GPU 691 MHz"); technical text, not localised.
std::string overclock_description(OverclockProfile p, bool docked);

const OverclockEntry& overclock_entry(OverclockProfile p);
// The table entry for a mode, clamped to the safe ceilings of that mode. Off gives {0, 0} (leave the clocks alone).
ClockTarget overclock_target(OverclockProfile p, OpMode mode);

// What the overlay shows: the profile, what was asked, what the system reports now (read-back) and the stock it will go back to.
struct OverclockStatus {
    OverclockProfile profile = OverclockProfile::Off;
    uint32_t target_cpu = 0, target_gpu = 0;   // what we asked for
    uint32_t eff_cpu = 0, eff_gpu = 0;         // read back at the last select / verify (0 = unknown)
    uint32_t stock_cpu = 0, stock_gpu = 0;     // the system's own rates when the profile was selected (or last moved by the OS)
    uint32_t target_emc = 0, eff_emc = 0, stock_emc = 0;   // memory; target 0 = not touched
    uint32_t clamp_cpu = 0, clamp_gpu = 0, clamp_emc = 0;  // the highest rate the OS honoured when we asked for more (0 = no clamp seen)
    uint32_t reasserts = 0;                    // times verify() found the OS had moved a clock and put the target back
    std::string error;                         // last failure ("rc=..."), empty when none
    std::string note;                          // why a guard put stock back ("temperature 49 C"), empty when none
    bool os_fights = false;                    // many reverts in the last minute: the OS keeps undoing the clocks
    // OC_SAMPLE: the last set call per domain (requested, accepted, read back right after) and the external clock manager.
    uint32_t last_req[kClockDomains] = {0, 0, 0}, last_after[kClockDomains] = {0, 0, 0};
    int last_set_ok[kClockDomains] = {-1, -1, -1};   // -1 no call yet, 0 refused, 1 accepted
    std::string ext_name;                      // another clock manager found (sys-clk), "" = none detected
    int ext_api = -1;
    bool charging = false;                     // at the last sensor read (sys-clk's handheld cap depends on it)
    bool handheld = false;                     // the mode of the last select
    bool ext_paused = false;                   // we paused it for the active profile (opt-in pause_sysclk)
    uint32_t ext_held_gpu = 0;                 // the GPU rate found in place of ours at the last revert, with a manager present
    // Another clock manager holds the GPU under the target (sys-clk's cap): the rate it puts back, 0 = not capped by it.
    uint32_t ext_cap_gpu() const { return !ext_name.empty() && profile != OverclockProfile::Off && ext_held_gpu != 0 && ext_held_gpu < target_gpu ? ext_held_gpu : 0; }
    bool holds() const { return eff_cpu >= target_cpu && eff_gpu >= target_gpu && eff_cpu != 0; }
};
// One line for the Info page: "overclock active: CPU 1428 MHz, GPU 614 MHz", "... requested ..., system holds ..." or
// "overclock failed rc=...". Technical text, not localised. Empty for Off with no error.
std::string overclock_status_text(const OverclockStatus& s);
// "GPU capped at 614 MHz by sys-clk (handheld on battery): use the official charger or change the sys-clk settings".
std::string overclock_ext_cap_text(const std::string& who, uint32_t gpu_hz, bool handheld, bool charging);

// rc11b: OC_SAMPLE, one diag line a minute while the game runs (always on, overclock or not), so a console log shows whether
// something outside the game (the OS, another clock tool) moves the clocks during play.
constexpr uint64_t kOcSampleIntervalMs = 60000;
class OcSampleTimer {
public:
    explicit OcSampleTimer(uint64_t interval_ms = kOcSampleIntervalMs) : interval_ms_(interval_ms) {}
    // The first call starts the clock and is never due; then true once per interval. A late call (suspend, a long hitch)
    // fires once and restarts the interval from now: no burst of catch-up samples.
    bool due(uint64_t now_ms);
private:
    uint64_t interval_ms_;
    uint64_t next_ms_ = 0;
    bool started_ = false;
};
// One sample as read now. `hz` 0 = unreadable ("?"). `st`: the requested profile and its targets (targets 0 = none).
// `sn`/`have_sn`: apm mode and configuration, temperature, battery (unknown fields "?").
// "OC_SAMPLE t_s=120 profile=high cpu_mhz=1785.0 gpu_mhz=921.6 emc_mhz=1600.0 target_cpu_mhz=1785.0 target_gpu_mhz=921.6
//  apm_mode=0 apm_conf=0x92220007 temp_c=37 battery_pct=70 charging=0 reasserts=3"
std::string oc_sample_line(uint64_t t_ms, const OverclockStatus& st, const uint32_t hz[3], const ClockSensors& sn, bool have_sn);

// ---- stock baseline (rc10.1) ---------------------------------------------------------------------------------
// Console finding rc10 (2026-12-21): clkrst rates set by one run survive the process (run 1 ended on High, run 2 booted at CPU 1785 /
// GPU 614 with apm still on its default configuration), so a read-back can be our own leftover. The stock the controller returns
// to is therefore the official performance configuration's documented rates (perf_config.hpp), not a read-back after a set.
struct ClockBaseline {
    uint32_t hz[kClockDomains] = {0, 0, 0};   // cpu, gpu, emc (0 = unknown: that domain is not restored)
    uint32_t conf = 0;                        // apm configuration id it comes from (0 = a read-back)
    const char* source = "none";              // "official" / "readback" / "boot-config", for OC_RESTORE
    bool valid() const { return hz[0] != 0 && hz[1] != 0; }
};
// The documented rates of an apm configuration (perf_config_info); invalid when the id is unknown.
ClockBaseline official_baseline(uint32_t conf_id);

// Boot check: the clocks read before this process changed anything, against the documented rates of the apm configuration in
// force at that moment. A domain more than 1 MHz above them is a leak of an earlier run (ours or another homebrew).
struct ClockLeak {
    bool leaked = false;
    bool dom[kClockDomains] = {false, false, false};
    uint32_t boot_hz[kClockDomains] = {0, 0, 0};
    uint32_t expect_hz[kClockDomains] = {0, 0, 0};
};
ClockLeak check_boot_leak(const uint32_t boot_hz[kClockDomains], const ClockBaseline& expected_at_boot);
// "OC_LEAK_DETECTED cpu_mhz=1785>1020 gpu_mhz=614>307 emc_mhz=1600>1331 boot_conf=0x00020003".
std::string clock_leak_line(const ClockLeak& l, uint32_t boot_conf);
// The stock to use for this process: the official configuration when apm accepted one; else the boot read-back when it was not a
// leak; else the documented rates of the configuration in force at boot. Never a read-back taken after our own sets.
ClockBaseline choose_baseline(uint32_t accepted_conf, const uint32_t boot_hz[kClockDomains], const ClockLeak& leak, uint32_t boot_conf);
// Writes `to` to every domain that is more than 1 MHz ABOVE it (a leftover; below is the system's own) (all of them when `only` is null, else those with only[i]),
// reading each back. One "OC_RESTORE where=<where> dom=<d> from_mhz=<a> to_mhz=<b> after_mhz=<c> rc=ok|fail source=<s>" line per
// domain written, into *log when given. Returns false when a set call failed.
bool restore_clocks(IClockBackend& be, const ClockBaseline& to, const char* where, const bool* only, std::vector<std::string>* log);

// ---- controller --------------------------------------------------------------------------------------------
class OverclockController {
public:
    explicit OverclockController(IClockBackend& backend) : be_(backend) {}
    ~OverclockController() { restore("destructor", true); }
    OverclockController(const OverclockController&) = delete;
    OverclockController& operator=(const OverclockController&) = delete;

    // Applies a profile for `mode` (Off restores stock). The targets come from the platform's possible-rate lists when the backend
    // has them (the ladder, OC-4) and from the static table otherwise. A request the OS snaps down is capped at what it honours
    // (OC_CLAMP, logged once per domain per selection). Changing from one profile to another keeps the first stock reading. On any
    // backend failure everything already changed is put back, the profile stays Off and false is returned with the reason in *err.
    bool select(OverclockProfile p, OpMode mode, std::string* err = nullptr);
    // Puts the stock values back (idempotent; nothing is touched when nothing was changed). Safe from exit, suspend and
    // the crash path. Returns false if a set call failed (a retry is possible). `where` names the path in the OC_RESTORE line
    // (no line when null: the crash path). `full` (exit, profile Off): with a baseline, every domain above it is written back,
    // changed by us or not (a leftover of an earlier run included); otherwise only the domains this controller changed.
    bool restore(const char* where = nullptr, bool full = false);
    // rc10.1: the official configuration's rates for the current mode (choose_baseline). With one, the stock of every
    // selection and restore is this baseline, never a read-back; verify() no longer takes an OS-moved rate as the new stock.
    // Called at boot, after each docked/handheld change and after the focus comes back.
    void set_baseline(const ClockBaseline& b) { base_ = b; }
    const ClockBaseline& baseline() const { return base_; }
    // The official CPU boost (FastLoad, 1785 MHz) is on: a CPU up to that rate is the system's own, not a leftover.
    void set_cpu_boost(bool on) { boost_ = on; }
    // Dock or undock: the system moves its own clocks, so restore, then apply the same profile with the new mode's values.
    // Returns false (profile Off) if re-applying failed.
    bool on_mode_change(OpMode m);
    // Cheap periodic check while a profile is active (the caller runs it when `verify_due()`): reads the clocks back; if the OS moved
    // one (apm performance mode change, resume, dock), its new value is the new stock and the profile's target is applied again
    // (never below what the system holds). Returns true when it had to re-assert. Does nothing with the profile Off.
    bool verify(OpMode mode);
    // Time and cadence: the caller adds the elapsed time every frame and runs verify() when `verify_due()`.
    void advance(uint32_t dt_ms) { now_ms_ += dt_ms; since_verify_ms_ += dt_ms; }
    bool verify_due() const { return active_ != OverclockProfile::Off && since_verify_ms_ >= interval_ms_; }
    uint32_t verify_interval_ms() const { return interval_ms_; }
    // Log lines produced since the last call (OC_PLAN / OC_CLAMP / OC_REVERT ...), for the diag log.
    std::vector<std::string> drain_events() { std::vector<std::string> e; e.swap(events_); return e; }
    OverclockStatus status() const;
    void on_suspend(const char* where = "suspend") { restore(where); }   // HOME menu or sleep: back to stock; the user selects the profile again
    void on_exit(const char* where = "exit") { restore(where, true); }

    OverclockProfile active() const { return active_; }
    bool changed() const { return d_[0].changed || d_[1].changed || d_[2].changed; }
    // Clock values the stock reading holds (0 when none), for the Info page and tests.
    uint32_t stock_cpu_hz() const { return d_[0].stock; }
    uint32_t stock_gpu_hz() const { return d_[1].stock; }
    uint32_t stock_emc_hz() const { return d_[2].stock; }
    // Looks for another clock manager once (cached; also done by the first select). Its name shows in status() / OC_SAMPLE.
    void probe_ext_manager() { ext_detect(); }
    // Opt-in (settings pause_sysclk): the next profile choice pauses the other manager until stock is back. Off by default.
    void set_ext_pause_allowed(bool on) { ext_pause_allowed_ = on; }
    // A previous run paused it and ended without resuming (HOME close, crash): resume it now. Logs OC_EXTMGR action=resume.
    void resume_stale_ext_pause(const char* where);

private:
    struct Dom {
        uint32_t stock = 0;       // what the system runs without us
        uint32_t applied = 0;     // what we left the clock at (compared by verify)
        uint32_t eff = 0;         // last read-back
        uint32_t target = 0;      // the profile's target (0 = untouched)
        uint32_t clamp = 0;       // highest rate the OS honoured when we asked for more
        bool changed = false;
        bool clamp_logged = false;
    };
    IClockBackend& be_;
    ClockBaseline base_;
    bool boost_ = false;
    OverclockProfile active_ = OverclockProfile::Off;
    bool have_stock_ = false;
    Dom d_[kClockDomains];
    ClockHardware hw_;
    bool have_hw_ = false;
    std::string error_, note_;
    uint32_t now_ms_ = 0, since_verify_ms_ = 0, last_set_ms_ = 0, interval_ms_ = kVerifyFastMs;
    uint32_t reverts_ = 0, reasserts_ = 0;
    std::vector<uint32_t> revert_at_;     // times of recent reverts (ms), pruned to the persistent window
    ClockSensors set_sensors_;            // sensors when the profile was applied, to tell why a revert happened
    bool have_set_sensors_ = false;
    std::vector<std::string> events_;
    uint32_t last_req_[kClockDomains] = {0, 0, 0}, last_after_[kClockDomains] = {0, 0, 0};
    int last_set_ok_[kClockDomains] = {-1, -1, -1};
    ExtClockManager ext_;
    bool ext_checked_ = false, ext_found_ = false;
    bool charging_ = false, handheld_ = false;
    uint32_t ext_held_gpu_ = 0;
    bool ext_pause_allowed_ = false, ext_paused_ = false;
    void ext_pause(const char* where);
    void ext_resume(const char* where);
    void ext_detect();                    // once per controller; logs OC_EXTMGR
    bool os_fights() const;
    std::string guard(OpMode mode, ClockSensors* out);   // non-empty = a guard says no
    void note_revert(const char* dom, uint32_t expected, uint32_t found, const ClockSensors& now, bool have_now);
    void plan(OverclockProfile p, OpMode mode, uint32_t out[kClockDomains]);
    // Sets a domain, reads it back, and caps it at what the OS honours when it snapped the request down. False = the call failed.
    bool apply(int i, uint32_t want);
    void read_back();
};

// True for the applet Actions after which the console may sleep, show HOME or end the process: clocks go back to stock.
// The user selects the profile again when the game is back in focus (nothing is re-applied behind their back).
bool overclock_must_restore(const Actions& a);

// Last-resort hook for paths that have no access to the Session: a plain function that restores the controller registered
// last (atexit, the libnx exception handler). Registering null unregisters. Best effort, not thread safe.
void overclock_set_emergency(OverclockController* c);
// `where`: "crash", "abort", "applet-exit", "focus-lost"; with a log sink set, the OC_RESTORE lines go there (the diag log).
void overclock_emergency_restore(const char* where = "crash");
void overclock_set_restore_log(void (*sink)(const std::string&));
// Called by overclock_emergency_restore on the crash paths ("crash", "abort"; not "applet-exit" / "focus-lost") before the
// restore: the Session marks its overclock marker so the next launch counts a crash, not a HOME close. Null unregisters.
void overclock_set_crash_note(void (*note)());

}  // namespace ngb::platform
