// SPDX-License-Identifier: GPL-3.0-or-later
// The exit state machine (rc3; rc4 fix: '+' no longer quits by itself, see src/platform/quit_policy.hpp for what asks to quit). The decision and the bounded waits live here, free of libnx, so the host
// tests drive them with a mock pad and a mock clock. The shutdown itself (restore clocks, stop the renderer and audio, leave
// to hbmenu) is the caller's list of steps; each step has a time budget, and a hard deadline ends the process anyway.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace ngb::boot {

// Budgets, milliseconds (unverified on a console, chosen generous but short enough that a user never waits long).
constexpr std::uint64_t kJoinBudgetMs = 1500;     // one thread join (guest, render, audio)
constexpr std::uint64_t kHardDeadlineMs = 6000;   // from the request: the watchdog leaves the process regardless

enum class ExitPhase : std::uint8_t { Running, Requested, Done };

class ExitMachine {
public:
    // Feed one loop pass. `quit_requested` is QuitPolicy's verdict (menu Exit entry, hold combo, boot abort); a short '+' never is.
    // Returns true exactly once: on the pass that starts the shutdown.
    bool update(bool quit_requested, std::uint64_t now_ms) {
        if (phase_ != ExitPhase::Running || !quit_requested) return false;
        phase_ = ExitPhase::Requested;
        requested_ms_ = now_ms;
        return true;
    }
    void finished() { phase_ = ExitPhase::Done; }
    ExitPhase phase() const { return phase_; }
    bool requested() const { return phase_ != ExitPhase::Running; }
    // True once the hard deadline has passed without the shutdown finishing: the watchdog then exits the process.
    bool deadline_passed(std::uint64_t now_ms) const {
        return phase_ == ExitPhase::Requested && now_ms - requested_ms_ >= kHardDeadlineMs;
    }
    // The boot-ui.log detail: milestone "EXIT", text "user quit (<reason>) during <stage>".
    static std::string log_detail(const char* reason, const char* stage_name) {
        return std::string("user quit (") + reason + ") during " + stage_name;
    }

private:
    ExitPhase phase_ = ExitPhase::Running;
    std::uint64_t requested_ms_ = 0;
};

// Waits for `done()` for at most `budget_ms` (polling every `step_ms` through `sleep_ms`). True when it finished in time,
// false on timeout: the caller logs it and carries on, it never waits again.
inline bool bounded_wait(const std::function<bool()>& done, std::uint64_t budget_ms, const std::function<std::uint64_t()>& now_ms,
                         const std::function<void(std::uint64_t)>& sleep_ms, std::uint64_t step_ms = 10) {
    const std::uint64_t t0 = now_ms();
    for (;;) {
        if (done()) return true;
        if (now_ms() - t0 >= budget_ms) return false;
        sleep_ms(step_ms);
    }
}

}  // namespace ngb::boot
