// SPDX-License-Identifier: GPL-3.0-or-later
#include "overclock.hpp"

#include <algorithm>
#include <string>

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
    {OverclockProfile::Boosted, "Boosted", {2091000000u, 921600000u}, {2091000000u, 768000000u}},
    {OverclockProfile::High, "High", {2295000000u, 921600000u}, {2091000000u, 844800000u}},
};

std::string overclock_description(OverclockProfile p, bool docked) {
    if (p == OverclockProfile::Off) return "Off: the console's own clocks";
    const OverclockEntry& e = overclock_entry(p);
    const ClockTarget t = overclock_target(p, docked ? OpMode::Docked : OpMode::Handheld);
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    std::string d = std::string(e.name) + ": CPU " + mhz(t.cpu_hz) + " / GPU " + mhz(t.gpu_hz) + " MHz";
    if (p == OverclockProfile::High) d += ", hottest, may crash";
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

bool OverclockController::restore() {
    bool ok = true;
    if (changed_cpu_) {
        if (be_.set_hz(ClockDomain::Cpu, stock_cpu_)) changed_cpu_ = false;
        else ok = false;
    }
    if (changed_gpu_) {
        if (be_.set_hz(ClockDomain::Gpu, stock_gpu_)) changed_gpu_ = false;
        else ok = false;
    }
    if (ok) {
        have_stock_ = false;
        active_ = OverclockProfile::Off;
    }
    return ok;
}

bool OverclockController::select(OverclockProfile p, OpMode mode, std::string* err) {
    if (p == OverclockProfile::Off) {
        const bool ok = restore();
        if (ok) { error_.clear(); note_.clear(); }
        if (!ok && err) *err = "could not restore the stock clocks";
        return ok;
    }
    {
        ClockSensors sn;
        const std::string why = guard(mode, &sn);
        if (!why.empty()) {
            note_ = why;
            error_.clear();
            if (err) *err = why;
            return false;
        }
    }
    note_.clear();
    const ClockTarget t = overclock_target(p, mode);
    if (!have_stock_) {
        uint32_t cpu = 0, gpu = 0;
        if (!be_.get_hz(ClockDomain::Cpu, &cpu) || !be_.get_hz(ClockDomain::Gpu, &gpu) || cpu == 0 || gpu == 0) {
            if (err) *err = "cannot read the current clocks";
            return false;
        }
        stock_cpu_ = cpu;
        stock_gpu_ = gpu;
        have_stock_ = true;
    }
    // Never below the stock reading: a target under it leaves that clock alone (it goes back to stock if a previous
    // profile had raised it).
    const uint32_t want_cpu = std::max(t.cpu_hz, stock_cpu_);
    const uint32_t want_gpu = std::max(t.gpu_hz, stock_gpu_);
    bool failed = false;
    if (want_cpu != stock_cpu_ || changed_cpu_) {
        if (be_.set_hz(ClockDomain::Cpu, want_cpu)) { changed_cpu_ = want_cpu != stock_cpu_; applied_cpu_ = want_cpu; }
        else failed = true;
    }
    if (!failed && (want_gpu != stock_gpu_ || changed_gpu_)) {
        if (be_.set_hz(ClockDomain::Gpu, want_gpu)) { changed_gpu_ = want_gpu != stock_gpu_; applied_gpu_ = want_gpu; }
        else failed = true;
    }
    if (failed) {
        // Put back whatever was changed (a domain whose set call failed is taken as unchanged).
        restore();
        active_ = OverclockProfile::Off;
        error_ = be_.last_error().empty() ? "rc=unknown (the console refused the clock change)" : be_.last_error();
        if (err) *err = error_;
        return false;
    }
    active_ = p;
    applied_cpu_ = want_cpu;   // the values the system should now hold, changed or not: verify() compares against them
    applied_gpu_ = want_gpu;
    target_ = t;
    error_.clear();
    last_set_ms_ = now_ms_;
    since_verify_ms_ = 0;
    interval_ms_ = kVerifyFastMs;
    have_set_sensors_ = be_.read_sensors(&set_sensors_);
    if (!changed()) have_stock_ = true;  // targets at or under stock: the profile is selected, nothing was changed
    read_back();
    return true;
}

void OverclockController::read_back() {
    uint32_t c = 0, g = 0;
    eff_cpu_ = be_.get_hz(ClockDomain::Cpu, &c) ? c : 0;
    eff_gpu_ = be_.get_hz(ClockDomain::Gpu, &g) ? g : 0;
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
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    events_.push_back(std::string("OC_REVERT reason=") + reason + " domain=" + dom + " expected_mhz=" + mhz(expected) + " found_mhz=" + mhz(found) +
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
        restore();
        note_ = why;
        events_.push_back(std::string("OC_REVERT reason=") + (why[0] == 't' ? "thermal" : "battery_low") + " action=restore_stock profile=" + overclock_entry(p).name + " detail=\"" + why + "\"");
        return true;
    }
    const bool have_sn = sn.skin_mc != -1 || sn.battery_pct != -1 || sn.apm_mode != -1 || sn.apm_conf != -1;
    uint32_t c = 0, g = 0;
    if (!be_.get_hz(ClockDomain::Cpu, &c) || !be_.get_hz(ClockDomain::Gpu, &g) || c == 0 || g == 0) return false;  // cannot tell: leave it
    eff_cpu_ = c;
    eff_gpu_ = g;
    if (c == applied_cpu_ && g == applied_gpu_) {
        interval_ms_ = os_fights() ? kVerifyStuckMs : std::min(kVerifyMaxMs, interval_ms_ * 2);
        return false;
    }
    const ClockTarget t = overclock_target(active_, mode);
    target_ = t;
    bool again = false;
    error_.clear();   // retried and re-reported on every pass
    // A domain that is not where we left it was moved by the OS: its value is the new stock, and the target goes on top again.
    auto fix = [&](ClockDomain d, const char* dom, uint32_t cur, uint32_t tgt, uint32_t& stock, uint32_t& applied, bool& changed, uint32_t& eff) {
        if (cur == applied) return;
        again = true;
        ++reasserts_;
        note_revert(dom, applied, cur, sn, have_sn);
        stock = cur;
        const uint32_t want = std::max(tgt, cur);
        if (want == cur) { applied = cur; changed = false; return; }
        if (be_.set_hz(d, want)) { applied = want; changed = true; eff = want; }
        else { applied = cur; changed = false; error_ = be_.last_error().empty() ? "set refused" : be_.last_error(); }
    };
    fix(ClockDomain::Cpu, "cpu", c, t.cpu_hz, stock_cpu_, applied_cpu_, changed_cpu_, eff_cpu_);
    fix(ClockDomain::Gpu, "gpu", g, t.gpu_hz, stock_gpu_, applied_gpu_, changed_gpu_, eff_gpu_);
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
    s.target_cpu = target_.cpu_hz;
    s.target_gpu = target_.gpu_hz;
    s.eff_cpu = eff_cpu_;
    s.eff_gpu = eff_gpu_;
    s.stock_cpu = stock_cpu_;
    s.stock_gpu = stock_gpu_;
    s.reasserts = reasserts_;
    s.error = error_;
    s.note = note_;
    s.os_fights = os_fights();
    return s;
}

std::string overclock_status_text(const OverclockStatus& s) {
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    if (s.profile == OverclockProfile::Off) {
        if (!s.note.empty()) return "overclock off: " + s.note;
        return s.error.empty() ? std::string() : "overclock failed " + s.error;
    }
    // Domains the table leaves at stock are not "missing": compare against the larger of target and stock.
    const bool moved = s.eff_cpu > s.stock_cpu || s.eff_gpu > s.stock_gpu;
    const std::string eff = "CPU " + mhz(s.eff_cpu) + " MHz, GPU " + mhz(s.eff_gpu) + " MHz";
    if (!s.error.empty()) return "overclock failed " + s.error + "; system holds " + eff;
    const uint32_t need_cpu = std::max(s.target_cpu, s.stock_cpu), need_gpu = std::max(s.target_gpu, s.stock_gpu);
    const std::string fights = s.os_fights ? " (the OS keeps reverting it: " + std::to_string(s.reasserts) + " times)" : std::string();
    if (s.eff_cpu != 0 && s.eff_cpu >= need_cpu && s.eff_gpu >= need_gpu) return "overclock active: " + eff + fights;
    if (!moved && s.eff_cpu != 0) return "overclock requested but not applied (clocks unchanged: " + eff + ")";
    // The set call succeeded but the read-back stayed lower: the console (pcv/clkrst table, firmware) capped the request.
    return "overclock capped by the console: requested CPU " + mhz(need_cpu) + " / GPU " + mhz(need_gpu) + " MHz, got " + eff + fights;
}

bool OverclockController::on_mode_change(OpMode m) {
    if (active_ == OverclockProfile::Off) return true;
    const OverclockProfile p = active_;
    // The system reconfigures its clocks when the console is docked or undocked, so the stock reading is stale. Write it back
    // only to a domain still sitting at the value we set (the system did not touch it); otherwise it already moved and
    // writing the old stock would undo the system's new clocks. Then read fresh stock and apply the new mode's row.
    auto put_back = [&](ClockDomain d, bool changed, uint32_t applied, uint32_t stock) {
        uint32_t now = 0;
        if (changed && be_.get_hz(d, &now) && now == applied) be_.set_hz(d, stock);
    };
    put_back(ClockDomain::Cpu, changed_cpu_, applied_cpu_, stock_cpu_);
    put_back(ClockDomain::Gpu, changed_gpu_, applied_gpu_, stock_gpu_);
    changed_cpu_ = changed_gpu_ = false;
    have_stock_ = false;
    active_ = OverclockProfile::Off;
    return select(p, m);
}

bool overclock_must_restore(const Actions& a) {
    return a.has(Action::BeginShutdown) || a.has(Action::StopPresenting) || a.has(Action::PauseGame);
}

static OverclockController* g_emergency = nullptr;
void overclock_set_emergency(OverclockController* c) { g_emergency = c; }
void overclock_emergency_restore() {
    if (g_emergency) g_emergency->restore();
}

}  // namespace ngb::platform
