// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in overclock (ADR2-Q6 as decided by the founder, 2026-12-16): profiles Off / Mild / Boosted, applied only when the user
// selects one in the menu, never on launch, and always put back to the stock values on exit, crash and sleep.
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

enum class ClockDomain : uint8_t { Cpu, Gpu };

// What the controller needs from the console. Frequencies are in Hz. Both calls return false on any failure.
class IClockBackend {
public:
    virtual ~IClockBackend() = default;
    virtual bool get_hz(ClockDomain d, uint32_t* hz) = 0;
    virtual bool set_hz(ClockDomain d, uint32_t hz) = 0;
    virtual const char* name() const = 0;
};

// In-memory clocks for host tests: starts at a configurable "stock", records every set call, can be told to fail.
class FakeClockBackend final : public IClockBackend {
public:
    uint32_t cpu_hz = 1020000000u;
    uint32_t gpu_hz = 768000000u;
    bool fail_get = false;
    bool fail_set_cpu = false, fail_set_gpu = false;
    struct Call { ClockDomain d; uint32_t hz; };
    std::vector<Call> calls;

    bool get_hz(ClockDomain d, uint32_t* hz) override {
        if (fail_get) return false;
        *hz = d == ClockDomain::Cpu ? cpu_hz : gpu_hz;
        return true;
    }
    bool set_hz(ClockDomain d, uint32_t hz) override {
        if (d == ClockDomain::Cpu ? fail_set_cpu : fail_set_gpu) return false;
        calls.push_back({d, hz});
        (d == ClockDomain::Cpu ? cpu_hz : gpu_hz) = hz;
        return true;
    }
    const char* name() const override { return "fake"; }
};

// ---- the profile table -------------------------------------------------------------------------------------
// Absolute targets. The controller never lowers a clock below what the system runs at when the profile is selected, so a
// target at or under the stock value changes nothing. Memory (EMC) is left alone.
struct ClockTarget { uint32_t cpu_hz, gpu_hz; };

struct OverclockEntry {
    OverclockProfile profile;
    const char* name;        // "Off", "Mild", "Boosted"
    ClockTarget docked;
    ClockTarget handheld;    // always at or below docked
};

constexpr int kOverclockProfiles = 3;
extern const OverclockEntry kOverclockTable[kOverclockProfiles];

// Hard ceilings the controller enforces whatever the table says (a table typo must not exceed them). They sit inside the
// documented Switch ranges: CPU steps up to 1785 MHz (official boost mode) and GPU steps up to 921.6 MHz
// (https://switchbrew.org/wiki/PCV, unverified here; the values are not read from the console). Handheld ceilings are lower.
constexpr ClockTarget kSafeMaxDocked = {1428000000u, 921600000u};
constexpr ClockTarget kSafeMaxHandheld = {1224000000u, 614400000u};
constexpr uint32_t kDocumentedCpuMaxHz = 1785000000u;
constexpr uint32_t kDocumentedGpuMaxHz = 921600000u;

const OverclockEntry& overclock_entry(OverclockProfile p);
// The table entry for a mode, clamped to the safe ceilings of that mode. Off gives {0, 0} (leave the clocks alone).
ClockTarget overclock_target(OverclockProfile p, OpMode mode);

// ---- controller --------------------------------------------------------------------------------------------
class OverclockController {
public:
    explicit OverclockController(IClockBackend& backend) : be_(backend) {}
    ~OverclockController() { restore(); }
    OverclockController(const OverclockController&) = delete;
    OverclockController& operator=(const OverclockController&) = delete;

    // Applies a profile for `mode` (Off restores stock). Changing from one profile to another keeps the first stock
    // reading. On any backend failure everything already changed is put back, the profile stays Off and false is returned
    // with the reason in *err.
    bool select(OverclockProfile p, OpMode mode, std::string* err = nullptr);
    // Puts the stock values back (idempotent; nothing is touched when nothing was changed). Safe from exit, suspend and
    // the crash path: no allocation. Returns false if a set call failed (a retry is possible).
    bool restore();
    // Dock or undock: the system moves its own clocks, so restore, then apply the same profile with the new mode's values.
    // Returns false (profile Off) if re-applying failed.
    bool on_mode_change(OpMode m);
    void on_suspend() { restore(); }   // HOME menu or sleep: back to stock; the user selects the profile again
    void on_exit() { restore(); }

    OverclockProfile active() const { return active_; }
    bool changed() const { return changed_cpu_ || changed_gpu_; }
    // Clock values the stock reading holds (0 when none), for the Info page and tests.
    uint32_t stock_cpu_hz() const { return stock_cpu_; }
    uint32_t stock_gpu_hz() const { return stock_gpu_; }

private:
    IClockBackend& be_;
    OverclockProfile active_ = OverclockProfile::Off;
    bool have_stock_ = false;
    uint32_t stock_cpu_ = 0, stock_gpu_ = 0;
    uint32_t applied_cpu_ = 0, applied_gpu_ = 0;  // the values we set, to tell later whether the system moved the clocks itself
    bool changed_cpu_ = false, changed_gpu_ = false;
};

// True for the applet Actions after which the console may sleep, show HOME or end the process: clocks go back to stock.
// The user selects the profile again when the game is back in focus (nothing is re-applied behind their back).
bool overclock_must_restore(const Actions& a);

// Last-resort hook for paths that have no access to the Session: a plain function that restores the controller registered
// last (atexit, the libnx exception handler). Registering null unregisters. Best effort, not thread safe.
void overclock_set_emergency(OverclockController* c);
void overclock_emergency_restore();

}  // namespace ngb::platform
