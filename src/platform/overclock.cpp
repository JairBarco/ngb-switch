// SPDX-License-Identifier: GPL-3.0-or-later
#include "overclock.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "perf_config.hpp"

namespace ngb::platform {

// Console finding 2026-12-19 (rc6, firmware 23.5.0 handheld): the system already runs the CPU at 1785 MHz (its boost clock) and the
// GPU at 614.4 MHz, so a CPU target of 1428 or 1785 does nothing and only the GPU moved. Every profile now raises BOTH above those
// rates: CPU steps 1963 / 2091 / 2295 MHz, GPU steps 691.2 ... 921.6 MHz (documented pcv steps, https://switchbrew.org/wiki/PCV,
// unverified here; community tools list CPU up to 2397 and GPU up to 1075 MHz, we stay well under). Handheld rows are lower than
// docked (the per-mode ceilings in the header clamp them: handheld CPU 2091 / GPU 844.8, docked CPU 2295 / GPU 921.6). High is the
// top step and is marked as such in the menu. EMC (memory) is not touched.
const OverclockEntry kOverclockTable[kOverclockProfiles] = {
    {OverclockProfile::Off, "Off", {0, 0}, {0, 0}},
    {OverclockProfile::Mild, "Mild", {1963000000u, 844800000u}, {1963000000u, 691200000u}},
    {OverclockProfile::Boosted, "Boosted", {2091000000u, 921600000u}, {2091000000u, 844800000u}},
    {OverclockProfile::High, "Max", {2295000000u, 921600000u}, {2091000000u, 921600000u}},
};

std::string overclock_description(OverclockProfile p, bool docked) {
    if (p == OverclockProfile::Off) return "Off: the console's own clocks";
    const OverclockEntry& e = overclock_entry(p);
    const ClockTarget t = overclock_target(p, docked ? OpMode::Docked : OpMode::Handheld);
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    std::string d = std::string(e.name) + ": CPU " + mhz(t.cpu_hz) + " / GPU " + mhz(t.gpu_hz) + " MHz";
    if (p == OverclockProfile::High) d += ", highest rates, hottest, may crash";
    d += " (the console's rate list may lower it)";
    return d;
}

const OverclockEntry& overclock_entry(OverclockProfile p) {
    for (const OverclockEntry& e : kOverclockTable)
        if (e.profile == p) return e;
    return kOverclockTable[0];
}

ClockTarget overclock_target(OverclockProfile p, OpMode mode) {
    const OverclockEntry& e = overclock_entry(p);
    const bool docked = mode == OpMode::Docked;
    ClockTarget t = docked ? e.docked : e.handheld;
    const ClockTarget cap = docked ? kSafeMaxDocked : kSafeMaxHandheld;
    t.cpu_hz = std::min(t.cpu_hz, std::min(cap.cpu_hz, kDocumentedCpuMaxHz));
    t.gpu_hz = std::min(t.gpu_hz, std::min(cap.gpu_hz, kDocumentedGpuMaxHz));
    return t;
}

uint32_t ladder_pick(const std::vector<uint32_t>& rates, uint32_t stock, uint32_t cap, int num, int den) {
    std::vector<uint32_t> up;
    for (uint32_t r : rates)
        if (r > stock && r <= cap) up.push_back(r);
    if (up.empty() || den <= 0 || num <= 0) return 0;
    std::sort(up.begin(), up.end());
    const int n = static_cast<int>(up.size());
    int idx = (n * num + den - 1) / den - 1;   // ceil(n * num / den) - 1
    idx = std::max(0, std::min(n - 1, idx));
    return up[static_cast<std::size_t>(idx)];
}


static const ClockDomain kDoms[kClockDomains] = {ClockDomain::Cpu, ClockDomain::Gpu, ClockDomain::Emc};
static const char* const kDomName[kClockDomains] = {"cpu", "gpu", "emc"};

static std::string mhz_str(uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); }

// Per-domain targets for a profile (0 = leave alone). With the platform's rate list the target is a rung of it; without, the static
// table (CPU and GPU only). Logs one OC_PLAN line per domain so the console log shows where each number came from.
void OverclockController::plan(OverclockProfile p, OpMode mode, uint32_t out[kClockDomains]) {
    const OverclockEntry& e = overclock_entry(p);
    const ClockTarget tab = overclock_target(p, mode);
    const ClockTarget cap = mode == OpMode::Docked ? kSafeMaxDocked : kSafeMaxHandheld;
    int num = 0, den = 3;
    if (p == OverclockProfile::Mild) num = 1;
    else if (p == OverclockProfile::Boosted) num = 2;
    else if (p == OverclockProfile::High) num = 3;
    const uint32_t tab_hz[kClockDomains] = {tab.cpu_hz, tab.gpu_hz, 0};
    const uint32_t cap_hz[kClockDomains] = {std::min(cap.cpu_hz, kDocumentedCpuMaxHz), std::min(cap.gpu_hz, kDocumentedGpuMaxHz),
                                            have_hw_ && hw_.mariko ? kEmcMaxMarikoHz : kEmcMaxOtherHz};
    for (int i = 0; i < kClockDomains; ++i) {
        std::vector<uint32_t> rates;
        const bool have_list = be_.get_rates(kDoms[i], &rates) && !rates.empty();
        uint32_t t = 0;
        int n_num = num, n_den = den;
        if (i == 2) { n_den = 2; n_num = p == OverclockProfile::Mild ? 0 : p == OverclockProfile::Boosted ? 1 : 2; }   // memory: none / half / top
        const uint32_t floor_hz = std::max(d_[i].stock, d_[i].ext_floor);   // RC15: never plan under what a manager holds
        if (have_list) t = ladder_pick(rates, floor_hz, cap_hz[i], n_num, n_den);
        else t = tab_hz[i];
        if (i == 2 && !have_list) t = 0;   // no list, no memory change
        out[i] = t;
        if (p != OverclockProfile::Off) {
            uint32_t above = 0;
            for (uint32_t r : rates) if (r > floor_hz && r <= cap_hz[i]) ++above;
            events_.push_back(std::string("OC_PLAN profile=") + e.name + " dom=" + kDomName[i] + " source=" + (have_list ? "rates" : "table") +
                              " stock_mhz=" + mhz_str(d_[i].stock) + " floor_mhz=" + mhz_str(floor_hz) + " rungs_above=" + std::to_string(above) + " cap_mhz=" + mhz_str(cap_hz[i]) +
                              " target_mhz=" + (t ? mhz_str(t) : std::string("-")));
        }
    }
}

ClockBaseline official_baseline(uint32_t conf_id) {
    ClockBaseline b;
    const PerfConfigInfo* e = perf_config_info(conf_id);
    if (!e) return b;
    b.hz[0] = e->cpu_khz * 1000u;
    b.hz[1] = e->gpu_khz * 1000u;
    b.hz[2] = e->emc_khz * 1000u;
    b.conf = conf_id;
    b.source = "official";
    return b;
}

static constexpr uint32_t kSameHz = 1000000u;   // read-backs within 1 MHz of a rate are that rate
static bool above(uint32_t a, uint32_t b) { return a > b && a - b > kSameHz; }
static bool differs(uint32_t a, uint32_t b) { return (a > b ? a - b : b - a) > kSameHz; }

ClockLeak check_boot_leak(const uint32_t boot_hz[kClockDomains], const ClockBaseline& expected) {
    ClockLeak l;
    for (int i = 0; i < kClockDomains; ++i) {
        l.boot_hz[i] = boot_hz[i];
        l.expect_hz[i] = expected.hz[i];
        if (expected.hz[i] != 0 && boot_hz[i] != 0 && above(boot_hz[i], expected.hz[i])) l.dom[i] = l.leaked = true;
    }
    return l;
}

std::string clock_leak_line(const ClockLeak& l, uint32_t boot_conf) {
    static const char* const n[kClockDomains] = {"cpu", "gpu", "emc"};
    std::string s = "OC_LEAK_DETECTED";
    for (int i = 0; i < kClockDomains; ++i)
        s += std::string(" ") + n[i] + "_mhz=" + std::to_string((l.boot_hz[i] + 500000u) / 1000000u) + (l.dom[i] ? ">" : "=") +
             std::to_string((l.expect_hz[i] + 500000u) / 1000000u);
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", boot_conf);
    return s + " boot_conf=" + b;
}

ClockBaseline choose_baseline(uint32_t accepted_conf, const uint32_t boot_hz[kClockDomains], const ClockLeak& leak, uint32_t boot_conf) {
    ClockBaseline b = official_baseline(accepted_conf);
    if (b.valid()) return b;
    if (!leak.leaked && boot_hz[0] != 0 && boot_hz[1] != 0) {
        for (int i = 0; i < kClockDomains; ++i) b.hz[i] = boot_hz[i];
        b.conf = 0;
        b.source = "readback";
        return b;
    }
    b = official_baseline(boot_conf);
    if (b.valid()) b.source = "boot-config";
    return b;
}

static const char* const kDomNames[kClockDomains] = {"cpu", "gpu", "emc"};

bool restore_clocks(IClockBackend& be, const ClockBaseline& to, const char* where, const bool* only, std::vector<std::string>* log) {
    static const ClockDomain doms[kClockDomains] = {ClockDomain::Cpu, ClockDomain::Gpu, ClockDomain::Emc};
    bool ok = true;
    for (int i = 0; i < kClockDomains; ++i) {
        if (to.hz[i] == 0 || (only && !only[i])) continue;
        uint32_t from = 0;
        if (!be.get_hz(doms[i], &from)) continue;   // unreadable (EMC session closed): leave it
        if (!above(from, to.hz[i])) continue;   // only a rate above stock is a leftover (below: a transient, the boost's GPU, ...)
        const bool set = be.set_hz(doms[i], to.hz[i]);
        uint32_t after = 0;
        if (!be.get_hz(doms[i], &after)) after = 0;
        ok &= set;
        if (log)
            log->push_back(std::string("OC_RESTORE where=") + (where ? where : "?") + " dom=" + kDomNames[i] + " from_mhz=" +
                           std::to_string((from + 500000u) / 1000000u) + " to_mhz=" + std::to_string((to.hz[i] + 500000u) / 1000000u) +
                           " after_mhz=" + std::to_string((after + 500000u) / 1000000u) + " rc=" + (set ? "ok" : "fail") +
                           (set ? std::string() : " err=" + be.last_error()) + " source=" + to.source);
    }
    return ok;
}

bool OverclockController::restore(const char* where, bool full) {
    bool ok = true;
    for (int i = 0; i < kClockDomains; ++i) {
        // The stock to go back to: the official baseline when known, else the reading taken before the first set.
        const uint32_t to = base_.valid() && base_.hz[i] != 0 ? base_.hz[i] : d_[i].stock;
        bool need = d_[i].changed;
        uint32_t from = d_[i].applied;
        if (base_.valid() && base_.hz[i] != 0 && (need || full)) {
            uint32_t cur = 0;
            if (be_.get_hz(kDoms[i], &cur)) {
                from = cur;
                // Ours: back unless already there. Not ours (full only): back when above stock, a leftover of an earlier run; a
                // rate below stock is the system's own (a transient after an apm request, the boost's GPU) and is left alone.
                need = d_[i].changed ? differs(cur, to) : above(cur, to);
                if (!d_[i].changed && i == 0 && boost_ && cur <= kOfficialCpuBoostHz + kSameHz) need = false;   // the official boost
                if (!need) d_[i].changed = false;
            }
        }
        if (!need || to == 0) continue;
        const bool set = be_.set_hz(kDoms[i], to);
        if (set) d_[i].changed = false;
        else ok = false;
        if (where) {
            uint32_t after = 0;
            if (!be_.get_hz(kDoms[i], &after)) after = 0;
            events_.push_back(std::string("OC_RESTORE where=") + where + " dom=" + kDomName[i] + " from_mhz=" + mhz_str(from) + " to_mhz=" +
                              mhz_str(to) + " after_mhz=" + mhz_str(after) + " rc=" + (set ? "ok" : "fail") +
                              (set ? std::string() : " err=" + be_.last_error()) + " source=" + (base_.valid() ? base_.source : "readback"));
        }
    }
    if (ok) {
        have_stock_ = false;
        active_ = OverclockProfile::Off;
        for (Dom& d : d_) { d.target = 0; d.applied = 0; d.clamp = 0; }
        read_back();   // the status (OC_APPLY profile=off ...) shows what the system holds now, not the last profile's rates
    }
    return ok;
}

void OverclockController::read_back() {
    for (int i = 0; i < kClockDomains; ++i) {
        uint32_t v = 0;
        d_[i].eff = be_.get_hz(kDoms[i], &v) ? v : 0;
    }
}

void OverclockController::ext_detect() {
    if (ext_checked_) return;
    ext_checked_ = true;
    ext_found_ = be_.ext_manager(&ext_);
    if (ext_found_) events_.push_back("OC_EXTMGR name=" + ext_.name + " api=" + std::to_string(ext_.api));   // none: OC_BOOT says extmgr=none
}

bool OverclockController::apply(int i, uint32_t want) {
    Dom& d = d_[i];
    last_req_[i] = want;
    last_after_[i] = 0;
    last_set_ok_[i] = 0;
    if (!be_.set_hz(kDoms[i], want)) return false;
    last_set_ok_[i] = 1;
    uint32_t got = 0;
    if (!be_.get_hz(kDoms[i], &got)) got = want;
    last_after_[i] = got;
    d.eff = got;
    if (want > d.stock && got < want) {
        // The OS took the call but holds less (rc9: CPU 1963 and 2091 both read back 1785). Cap the target at what it honours so
        // verify() stops chasing a rate it will not give; say so once.
        d.clamp = got;
        if (!d.clamp_logged) {
            d.clamp_logged = true;
            events_.push_back(std::string("OC_CLAMP dom=") + kDomName[i] + " requested_mhz=" + mhz_str(want) + " honoured_mhz=" + mhz_str(got) +
                              " stock_mhz=" + mhz_str(d.stock));
        }
        d.applied = got;
        d.changed = got != d.stock;
        return true;
    }
    d.applied = want;
    d.changed = want != d.stock;
    return true;
}

bool OverclockController::select(OverclockProfile p, OpMode mode, std::string* err) {
    if (p == OverclockProfile::Off) {
        // Off = the official stock, whatever holds the clocks now (our profile, or a leftover the boot could not undo).
        const bool ok = restore("off", true);
        if (ok) { error_.clear(); note_.clear(); }
        if (!ok && err) *err = "could not restore the stock clocks";
        return ok;
    }
    ext_detect();
    handheld_ = mode == OpMode::Handheld;
    {
        ClockSensors sn;
        const std::string why = guard(mode, &sn);
        charging_ = sn.charging;
        if (!why.empty()) {
            note_ = why;
            error_.clear();
            if (err) *err = why;
            return false;
        }
    }
    note_.clear();
    if (base_.valid()) {
        // rc10.1: the official configuration's rates, never a read-back (which can be a leftover of an earlier run).
        uint32_t emc = 0;
        for (int i = 0; i < 2; ++i) d_[i].stock = base_.hz[i];
        d_[2].stock = base_.hz[2] != 0 && be_.get_hz(ClockDomain::Emc, &emc) ? base_.hz[2] : 0;   // unreadable memory: not touched
        have_stock_ = true;
    } else if (!have_stock_) {
        uint32_t cpu = 0, gpu = 0, emc = 0;
        if (!be_.get_hz(ClockDomain::Cpu, &cpu) || !be_.get_hz(ClockDomain::Gpu, &gpu) || cpu == 0 || gpu == 0) {
            if (err) *err = "cannot read the current clocks";
            return false;
        }
        if (!be_.get_hz(ClockDomain::Emc, &emc)) emc = 0;   // memory is optional: unreadable = not touched
        d_[0].stock = cpu;
        d_[1].stock = gpu;
        d_[2].stock = emc;
        have_stock_ = true;
    }
    have_hw_ = be_.hardware(&hw_);
    for (Dom& d : d_) { d.clamp = 0; d.clamp_logged = false; }
    ext_held_gpu_ = 0;
    // RC15: with an external manager (sys-clk) the clocks may already sit above the official stock. Where none of our own changes
    // is applied the reading is that manager's: it is the floor (replaced at each selection, so a lowered manager profile lowers it).
    for (int i = 0; i < kClockDomains; ++i) {
        Dom& d = d_[i];
        if (d.changed) continue;   // our own rate is on the clock: keep the floor measured before it
        uint32_t cur = 0;
        d.ext_floor = ext_found_ && !(i == 2 && d.stock == 0) && be_.get_hz(kDoms[i], &cur) && cur != 0 && above(cur, d.stock) ? cur : 0;
    }
    uint32_t t[kClockDomains];
    plan(p, mode, t);
    bool failed = false;
    for (int i = 0; i < kClockDomains && !failed; ++i) {
        Dom& d = d_[i];
        d.target = t[i];
        if (i == 2 && d.stock == 0) continue;
        // Never below the stock reading: a target under it leaves that clock alone (it goes back to stock if a previous
        // profile had raised it).
        const uint32_t floor_hz = std::max(d.stock, d.ext_floor);
        const uint32_t want = std::max(t[i], floor_hz);
        if (want != floor_hz || d.changed) {
            if (!apply(i, want)) failed = true;
        } else {
            d.applied = want;
        }
    }
    if (failed) {
        // Put back whatever was changed (a domain whose set call failed is taken as unchanged).
        restore("select-failed");
        active_ = OverclockProfile::Off;
        error_ = be_.last_error().empty() ? "rc=unknown (the console refused the clock change)" : be_.last_error();
        if (err) *err = error_;
        return false;
    }
    active_ = p;
    error_.clear();
    last_set_ms_ = now_ms_;
    since_verify_ms_ = 0;
    interval_ms_ = kVerifyFastMs;
    have_set_sensors_ = be_.read_sensors(&set_sensors_);
    if (!changed()) have_stock_ = true;  // targets at or under stock: the profile is selected, nothing was changed
    read_back();
    return true;
}

bool OverclockController::on_mode_change(OpMode m) {
    if (active_ == OverclockProfile::Off) return true;
    const OverclockProfile p = active_;
    // The system reconfigures its clocks when the console is docked or undocked, so the stock reading is stale. Write it back
    // only to a domain still sitting at the value we set (the system did not touch it); otherwise it already moved and
    // writing the old stock would undo the system's new clocks. Then read fresh stock and apply the new mode's row.
    for (int i = 0; i < kClockDomains; ++i) {
        uint32_t now = 0;
        if (d_[i].changed && be_.get_hz(kDoms[i], &now) && now == d_[i].applied)
            be_.set_hz(kDoms[i], base_.valid() && base_.hz[i] ? base_.hz[i] : d_[i].stock);
        d_[i].changed = false;
        d_[i].ext_floor = 0;   // the system reconfigured its clocks: measured again at the selection below
    }
    have_stock_ = false;
    active_ = OverclockProfile::Off;
    return select(p, m);
}

bool OverclockController::os_fights() const { return static_cast<int>(revert_at_.size()) >= kPersistentReverts; }

// A non-empty text means a guard refuses: too hot, or handheld on battery and low. Sensors that cannot be read never block.
std::string OverclockController::guard(OpMode mode, ClockSensors* out) {
    ClockSensors sn;
    if (!be_.read_sensors(&sn)) return std::string();
    if (out) *out = sn;
    if (sn.skin_mc >= kTempBackOffMc) return "temperature " + std::to_string(sn.skin_mc / 1000) + " C too high";
    if (mode == OpMode::Handheld && !sn.charging && sn.battery_pct >= 0 && sn.battery_pct < kBatteryMinPct)
        return "battery " + std::to_string(sn.battery_pct) + "% too low";
    return std::string();
}

void OverclockController::note_revert(const char* dom, uint32_t expected, uint32_t found, const ClockSensors& now, bool have_now) {
    ++reverts_;
    revert_at_.push_back(now_ms_);
    while (!revert_at_.empty() && now_ms_ - revert_at_.front() > kPersistentWindowMs) revert_at_.erase(revert_at_.begin());
    const char* reason = "os_unknown";
    if (have_now && have_set_sensors_) {
        if (now.apm_mode != set_sensors_.apm_mode) reason = "apm_mode_changed";
        else if (now.apm_conf != set_sensors_.apm_conf) reason = "apm_config_changed";
    }
    if (have_now && now.skin_mc >= kTempBackOffMc - 3000) reason = "thermal";
    events_.push_back(std::string("OC_REVERT reason=") + reason + " domain=" + dom + " expected_mhz=" + mhz_str(expected) + " found_mhz=" + mhz_str(found) +
                      " since_set_ms=" + std::to_string(now_ms_ - last_set_ms_) + " count=" + std::to_string(reverts_) +
                      " fights=" + (os_fights() ? "1" : "0") + " temp_c=" + (have_now && now.skin_mc >= 0 ? std::to_string(now.skin_mc / 1000) : "?") +
                      " battery_pct=" + (have_now && now.battery_pct >= 0 ? std::to_string(now.battery_pct) : "?") +
                      " apm_mode=" + (have_now ? std::to_string(now.apm_mode) : "?") + " apm_conf=" + (have_now ? std::to_string(now.apm_conf) : "?") +
                      " interval_ms=" + std::to_string(interval_ms_));
}

bool OverclockController::verify(OpMode mode) {
    since_verify_ms_ = 0;
    if (active_ == OverclockProfile::Off) return false;
    ClockSensors sn;
    const std::string why = guard(mode, &sn);
    if (!why.empty()) {
        // Stock back, no automatic resume: the user picks the profile again once the console has cooled or is charging.
        const OverclockProfile p = active_;
        events_.push_back(std::string("OC_REVERT reason=") + (why[0] == 't' ? "thermal" : "battery_low") + " action=restore_stock profile=" + overclock_entry(p).name + " detail=\"" + why + "\"");
        restore(why[0] == 't' ? "guard-thermal" : "guard-battery");
        note_ = why;
        return true;
    }
    const bool have_sn = sn.skin_mc != -1 || sn.battery_pct != -1 || sn.apm_mode != -1 || sn.apm_conf != -1;
    if (have_sn) charging_ = sn.charging;
    uint32_t cur[kClockDomains] = {0, 0, 0};
    for (int i = 0; i < kClockDomains; ++i) {
        if (i == 2 && d_[2].stock == 0) { cur[2] = d_[2].applied; continue; }   // memory not managed
        if (!be_.get_hz(kDoms[i], &cur[i]) || cur[i] == 0) { if (i == 2) { cur[2] = d_[2].applied; continue; } return false; }  // cannot tell: leave it
        d_[i].eff = cur[i];
    }
    bool moved = false;
    for (int i = 0; i < kClockDomains; ++i) moved |= cur[i] != d_[i].applied;
    if (!moved) {
        interval_ms_ = os_fights() ? kVerifyStuckMs : std::min(kVerifyMaxMs, interval_ms_ * 2);
        return false;
    }
    bool again = false;
    error_.clear();   // retried and re-reported on every pass
    // A domain that is not where we left it was moved by the OS: its value is the new stock, and the target goes on top again, capped
    // at what the OS is known to honour for it.
    for (int i = 0; i < kClockDomains; ++i) {
        Dom& d = d_[i];
        if (cur[i] == d.applied) continue;
        again = true;
        ++reasserts_;
        note_revert(kDomName[i], d.applied, cur[i], sn, have_sn);
        if (i == 1 && ext_found_ && cur[i] < d.target) ext_held_gpu_ = cur[i];   // what the other manager keeps putting back
        if (!base_.valid() || base_.hz[i] == 0) d.stock = cur[i];   // with the official baseline the stock stays put (rc10.1)
        if (ext_found_ && cur[i] > d.applied && above(cur[i], d.stock)) d.ext_floor = std::max(d.ext_floor, cur[i]);   // moved UP by the manager
        uint32_t tgt = d.target;
        if (d.clamp != 0 && tgt > d.clamp) tgt = d.clamp;
        const uint32_t want = std::max(tgt, cur[i]);
        if (want == cur[i]) { d.applied = cur[i]; d.changed = false; continue; }
        if (!apply(i, want)) { d.applied = cur[i]; d.changed = false; error_ = be_.last_error().empty() ? "set refused" : be_.last_error(); }
    }
    if (again) {
        last_set_ms_ = now_ms_;
        interval_ms_ = os_fights() ? kVerifyStuckMs : kVerifyFastMs;
        read_back();
    }
    return again;
}

OverclockStatus OverclockController::status() const {
    OverclockStatus s;
    s.profile = active_;
    s.target_cpu = d_[0].target;
    s.target_gpu = d_[1].target;
    s.target_emc = d_[2].target;
    s.eff_cpu = d_[0].eff;
    s.eff_gpu = d_[1].eff;
    s.eff_emc = d_[2].eff;
    s.stock_cpu = d_[0].stock;
    s.stock_gpu = d_[1].stock;
    s.stock_emc = d_[2].stock;
    s.clamp_cpu = d_[0].clamp;
    s.clamp_gpu = d_[1].clamp;
    s.clamp_emc = d_[2].clamp;
    s.reasserts = reasserts_;
    s.error = error_;
    s.note = note_;
    s.os_fights = os_fights();
    for (int i = 0; i < kClockDomains; ++i) { s.last_req[i] = last_req_[i]; s.last_after[i] = last_after_[i]; s.last_set_ok[i] = last_set_ok_[i]; }
    if (ext_found_) { s.ext_name = ext_.name; s.ext_api = ext_.api; }
    s.charging = charging_;
    s.ext_held_gpu = ext_held_gpu_;
    s.ext_floor_cpu = d_[0].ext_floor;
    s.ext_floor_gpu = d_[1].ext_floor;
    s.ext_floor_emc = d_[2].ext_floor;
    s.handheld = handheld_;
    return s;
}

std::string overclock_ext_cap_text(const std::string& who, uint32_t gpu_hz, bool handheld, bool charging) {
    // sys-clk's own rule (clock_manager.cpp GetMaxAllowedHz): Mariko handheld on battery 614.4 MHz, on a USB / unofficial
    // charger 768 MHz, official charger or docked no cap.
    const std::string where = !handheld ? "" : charging ? " (handheld, not the official charger)" : " (handheld on battery)";
    return "GPU capped at " + std::to_string((gpu_hz + 500000u) / 1000000u) + " MHz by " + who + where +
           ": use the official charger or change the " + who + " settings";
}

std::string overclock_ext_hold_text(const OverclockStatus& s) {
    if (s.ext_name.empty() || s.profile == OverclockProfile::Off) return std::string();
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    std::string out;
    if (const uint32_t g = s.ext_cap_gpu()) out = "GPU " + mhz(g) + " MHz";
    if (const uint32_t c = s.ext_hold_cpu()) out += (out.empty() ? "" : ", ") + std::string("CPU ") + mhz(c) + " MHz";
    return out;
}

std::string overclock_status_text(const OverclockStatus& s) {
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    if (s.profile == OverclockProfile::Off) {
        if (!s.note.empty()) return "overclock off: " + s.note;
        return s.error.empty() ? std::string() : "overclock failed " + s.error;
    }
    // Achieved (read-back) next to requested: a domain the OS clamped shows "(asked X, console allows Y)".
    auto part = [&](const char* name, uint32_t eff, uint32_t target, uint32_t clamp) {
        std::string t = std::string(name) + " " + mhz(eff) + " MHz";
        if (clamp != 0 && target > clamp) t += " (asked " + mhz(target) + ", console allows " + mhz(clamp) + ")";
        return t;
    };
    std::string eff = part("CPU", s.eff_cpu, s.target_cpu, s.clamp_cpu) + ", " + part("GPU", s.eff_gpu, s.target_gpu, s.clamp_gpu);
    if (s.target_emc != 0 && s.eff_emc != 0) eff += ", " + part("EMC", s.eff_emc, s.target_emc, s.clamp_emc);
    if (!s.error.empty()) return "overclock failed " + s.error + "; system holds " + eff;
    if (const uint32_t cap = s.ext_cap_gpu()) return overclock_ext_cap_text(s.ext_name, cap, s.handheld, s.charging);
    // What each domain must reach: the larger of target and stock, but no more than the OS is known to honour.
    auto need = [](uint32_t target, uint32_t stock, uint32_t clamp) {
        uint32_t n = std::max(target, stock);
        if (clamp != 0 && n > clamp) n = std::max(clamp, stock);
        return n;
    };
    const uint32_t nc = need(s.target_cpu, s.stock_cpu, s.clamp_cpu), ng = need(s.target_gpu, s.stock_gpu, s.clamp_gpu);
    const uint32_t ne = s.target_emc != 0 ? need(s.target_emc, s.stock_emc, s.clamp_emc) : 0;
    const bool moved = s.eff_cpu > s.stock_cpu || s.eff_gpu > s.stock_gpu || s.eff_emc > s.stock_emc;
    const std::string fights = s.os_fights ? " (the OS keeps reverting it: " + std::to_string(s.reasserts) + " times)" : std::string();
    const bool asked = s.target_cpu > s.stock_cpu || s.target_gpu > s.stock_gpu || (s.target_emc != 0 && s.target_emc > s.stock_emc);
    if (!moved && asked && s.eff_cpu != 0) return "overclock requested but not applied (clocks unchanged: " + eff + ")";
    if (s.eff_cpu != 0 && s.eff_cpu >= nc && s.eff_gpu >= ng && s.eff_emc >= ne) return "overclock active: " + eff + fights;
    // The set call succeeded but the read-back stayed lower: the console (pcv/clkrst table, firmware) capped the request.
    return "overclock capped by the console: requested CPU " + mhz(nc) + " / GPU " + mhz(ng) + " MHz, got " + eff + fights;
}

bool OcSampleTimer::due(uint64_t now_ms) {
    if (!started_) {
        started_ = true;
        next_ms_ = now_ms + interval_ms_;
        return false;
    }
    if (now_ms < next_ms_) return false;
    next_ms_ = now_ms + interval_ms_;
    return true;
}

std::string oc_sample_line(uint64_t t_ms, const OverclockStatus& st, const uint32_t hz[3], const ClockSensors& sn, bool have_sn) {
    auto mhz = [](uint32_t v) {
        if (v == 0) return std::string("?");
        char b[24];
        std::snprintf(b, sizeof b, "%u.%u", static_cast<unsigned>(v / 1000000u), static_cast<unsigned>((v % 1000000u + 50000u) / 100000u % 10u));
        return std::string(b);
    };
    auto num = [&](int v) { return have_sn && v >= 0 ? std::to_string(v) : std::string("?"); };
    std::string apm_conf = "?";
    if (have_sn && sn.apm_conf != -1) {
        char b[16];
        std::snprintf(b, sizeof b, "0x%08X", static_cast<unsigned>(sn.apm_conf));
        apm_conf = b;
    }
    const bool on = st.profile != OverclockProfile::Off;
    // Per layer: what the last set call asked, whether clkrst took it, what it read back right after; the sample's own read
    // (cpu_mhz / gpu_mhz) is what holds a minute later.
    auto set_part = [&](const char* dom, int i) {
        if (st.last_set_ok[i] < 0) return std::string(" ") + dom + "_set=-";
        return std::string(" ") + dom + "_set=" + mhz(st.last_req[i]) + (st.last_set_ok[i] ? ":ok:" : ":refused:") + mhz(st.last_after[i]);
    };
    return std::string("OC_SAMPLE t_s=") + std::to_string(t_ms / 1000) + " profile=" + overclock_entry(st.profile).name + " cpu_mhz=" + mhz(hz[0]) +
           " gpu_mhz=" + mhz(hz[1]) + " emc_mhz=" + mhz(hz[2]) + " target_cpu_mhz=" + (on && st.target_cpu ? mhz(st.target_cpu) : "-") +
           " target_gpu_mhz=" + (on && st.target_gpu ? mhz(st.target_gpu) : "-") + " apm_mode=" + num(sn.apm_mode) + " apm_conf=" + apm_conf +
           " temp_c=" + (have_sn && sn.skin_mc >= 0 ? std::to_string(sn.skin_mc / 1000) : "?") + " battery_pct=" + num(sn.battery_pct) +
           " charging=" + (have_sn ? (sn.charging ? "1" : "0") : "?") + " reasserts=" + std::to_string(st.reasserts) +
           set_part("cpu", 0) + set_part("gpu", 1) + " extmgr=" + (st.ext_name.empty() ? std::string("none") : st.ext_name + " extmgr_api=" + std::to_string(st.ext_api)) +
           (st.ext_cap_gpu() ? " capped_by=" + st.ext_name : std::string());
}

bool overclock_must_restore(const Actions& a) {
    return a.has(Action::BeginShutdown) || a.has(Action::StopPresenting) || a.has(Action::PauseGame);
}

static OverclockController* g_emergency = nullptr;
static void (*g_restore_log)(const std::string&) = nullptr;
void overclock_set_emergency(OverclockController* c) { g_emergency = c; }
static void (*g_crash_note)() = nullptr;
void overclock_set_restore_log(void (*sink)(const std::string&)) { g_restore_log = sink; }
void overclock_set_crash_note(void (*note)()) { g_crash_note = note; }
void overclock_emergency_restore(const char* where) {
    // No allocation before the note: this runs in the exception handler.
    if (g_crash_note && !(where && (std::strcmp(where, "focus-lost") == 0 || std::strcmp(where, "applet-exit") == 0))) g_crash_note();
    if (!g_emergency) return;
    // HOME / sleep while running: only what we changed (the CPU boost may be legitimately on). Process end (crash, abort, exit
    // request): everything back to the official baseline, so nothing outlives the process.
    const bool focus = where && std::string(where) == "focus-lost";
    g_emergency->restore(where ? where : "crash", !focus);
    if (g_restore_log)
        for (const std::string& e : g_emergency->drain_events()) g_restore_log(e);
}

}  // namespace ngb::platform
