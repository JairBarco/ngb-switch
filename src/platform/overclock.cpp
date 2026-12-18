// SPDX-License-Identifier: GPL-3.0-or-later
#include "overclock.hpp"

#include <algorithm>
#include <string>

namespace ngb::platform {

// Each profile must sit ABOVE what the system holds in application mode (console finding 2026-12-18, firmware 23.5.0 handheld:
// the old handheld rows, GPU 384 / 460.8 MHz, were at or below the system's own GPU rate, so selecting them changed nothing).
// System defaults seen or documented (unverified, the controller reads the real values and never lowers a clock): CPU 1020 MHz
// (1785 only in the official boost mode); GPU 768 MHz docked, up to 460.8 MHz handheld. Every value is a step of the documented
// pcv tables (https://switchbrew.org/wiki/PCV, unverified): CPU ..., 1020, 1224, 1428, 1581, 1683, 1785 MHz;
// GPU ..., 460.8, 537.6, 614.4, 691.2, 768, 844.8, 921.6 MHz. Handheld GPU stops at 768 MHz (the official docked maximum), CPU at 1785
// MHz (the official boost clock). EMC is not touched.
const OverclockEntry kOverclockTable[kOverclockProfiles] = {
    {OverclockProfile::Off, "Off", {0, 0}, {0, 0}},
    {OverclockProfile::Mild, "Mild", {1428000000u, 844800000u}, {1428000000u, 614400000u}},
    {OverclockProfile::Boosted, "Boosted", {1785000000u, 921600000u}, {1785000000u, 768000000u}},
};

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
        if (ok) error_.clear();
        if (!ok && err) *err = "could not restore the stock clocks";
        return ok;
    }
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
    if (!changed()) have_stock_ = true;  // targets at or under stock: the profile is selected, nothing was changed
    read_back();
    return true;
}

void OverclockController::read_back() {
    uint32_t c = 0, g = 0;
    eff_cpu_ = be_.get_hz(ClockDomain::Cpu, &c) ? c : 0;
    eff_gpu_ = be_.get_hz(ClockDomain::Gpu, &g) ? g : 0;
}

bool OverclockController::verify(OpMode mode) {
    if (active_ == OverclockProfile::Off) return false;
    uint32_t c = 0, g = 0;
    if (!be_.get_hz(ClockDomain::Cpu, &c) || !be_.get_hz(ClockDomain::Gpu, &g) || c == 0 || g == 0) return false;  // cannot tell: leave it
    eff_cpu_ = c;
    eff_gpu_ = g;
    if (c == applied_cpu_ && g == applied_gpu_) return false;
    const ClockTarget t = overclock_target(active_, mode);
    target_ = t;
    bool again = false;
    error_.clear();   // retried and re-reported on every pass
    // A domain that is not where we left it was moved by the OS: its value is the new stock, and the target goes on top again.
    auto fix = [&](ClockDomain d, uint32_t cur, uint32_t tgt, uint32_t& stock, uint32_t& applied, bool& changed, uint32_t& eff) {
        if (cur == applied) return;
        again = true;
        ++reasserts_;
        stock = cur;
        const uint32_t want = std::max(tgt, cur);
        if (want == cur) { applied = cur; changed = false; return; }
        if (be_.set_hz(d, want)) { applied = want; changed = true; eff = want; }
        else { applied = cur; changed = false; error_ = be_.last_error().empty() ? "set refused" : be_.last_error(); }
    };
    fix(ClockDomain::Cpu, c, t.cpu_hz, stock_cpu_, applied_cpu_, changed_cpu_, eff_cpu_);
    fix(ClockDomain::Gpu, g, t.gpu_hz, stock_gpu_, applied_gpu_, changed_gpu_, eff_gpu_);
    if (again) read_back();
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
    return s;
}

std::string overclock_status_text(const OverclockStatus& s) {
    auto mhz = [](uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    if (s.profile == OverclockProfile::Off) return s.error.empty() ? std::string() : "overclock failed " + s.error;
    // Domains the table leaves at stock are not "missing": compare against the larger of target and stock.
    const bool moved = s.eff_cpu > s.stock_cpu || s.eff_gpu > s.stock_gpu;
    const std::string eff = "CPU " + mhz(s.eff_cpu) + " MHz, GPU " + mhz(s.eff_gpu) + " MHz";
    if (!s.error.empty()) return "overclock failed " + s.error + "; system holds " + eff;
    const uint32_t need_cpu = std::max(s.target_cpu, s.stock_cpu), need_gpu = std::max(s.target_gpu, s.stock_gpu);
    if (s.eff_cpu != 0 && s.eff_cpu >= need_cpu && s.eff_gpu >= need_gpu) return "overclock active: " + eff;
    if (!moved && s.eff_cpu != 0) return "overclock requested but not applied (clocks unchanged: " + eff + ")";
    return "overclock partial: wanted CPU " + mhz(need_cpu) + " / GPU " + mhz(need_gpu) + " MHz, system holds " + eff;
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
