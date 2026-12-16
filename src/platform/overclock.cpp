// SPDX-License-Identifier: GPL-3.0-or-later
#include "overclock.hpp"

#include <algorithm>

namespace ngb::platform {

// Modest by design: stock is about CPU 1020 MHz and GPU 768 MHz docked, GPU at most 460.8 MHz handheld (unverified; the
// controller reads the real values at selection time and never lowers a clock). Every value is a step of the documented
// pcv tables (https://switchbrew.org/wiki/PCV, unverified): CPU ..., 1020, 1122, 1224, 1326, 1428 ... MHz;
// GPU ..., 307.2, 384, 460.8, 537.6, 614.4, 691.2, 768, 844.8, 921.6 MHz.
const OverclockEntry kOverclockTable[kOverclockProfiles] = {
    {OverclockProfile::Off, "Off", {0, 0}, {0, 0}},
    {OverclockProfile::Mild, "Mild", {1224000000u, 844800000u}, {1122000000u, 384000000u}},
    {OverclockProfile::Boosted, "Boosted", {1428000000u, 921600000u}, {1224000000u, 460800000u}},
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
        if (err) *err = "the console refused the clock change";
        return false;
    }
    active_ = p;
    if (!changed()) have_stock_ = true;  // targets at or under stock: the profile is selected, nothing was changed
    return true;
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
