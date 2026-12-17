// SPDX-License-Identifier: GPL-3.0-or-later
// When the program may quit by itself (rc4 founder bug: '+' is the game's Start and must never exit in normal play).
// Pure logic, no libnx: the overlay session drives it from the pad and the host tests drive it with an input script.
//   - Hold-to-quit combo: '+' and '-' held together for kQuitComboHoldMs, with a countdown; releasing cancels it.
//   - Boot abort: '+' held for kBootAbortHoldMs, only while NO game frame has been presented yet AND the boot is stalled
//     (watchdog) or the boot-details view is on. After the first game frame it never fires.
//   - The overlay's "Exit to homebrew menu" entry is the third path (Menu::hooks.exit_request); HOME/applet exit stay as is.
// A short '+' press never quits in any of these.
#pragma once
#include <cstdint>

#include "input_map.hpp"

namespace ngb::platform {

constexpr int kQuitComboHoldMs = 3000;     // '+' and '-' together
constexpr int kBootAbortHoldMs = 2000;     // '+' alone, boot stalled or details on, no game frame yet
constexpr int kQuitCountdownShowMs = 400;  // the countdown appears once the hold has lasted this long (no flicker on a brief press)
constexpr std::uint64_t kQuitComboButtons = SW_PLUS | SW_MINUS;

enum class QuitReason : std::uint8_t { None, MenuExit, HoldCombo, BootAbort };

inline const char* quit_reason_name(QuitReason r) {
    switch (r) {
        case QuitReason::MenuExit: return "menu-exit";
        case QuitReason::HoldCombo: return "hold-plus-minus";
        case QuitReason::BootAbort: return "boot-abort-plus";
        default: return "none";
    }
}

// What the boot knows, refreshed by the front end every loop pass.
struct BootContext {
    bool have_game_frame = false;   // a game frame has been presented (latches in the caller; here it is just the current value)
    bool stalled = false;           // the boot watchdog fired (BootInfo stalled / splash_stalled)
    bool details_on = false;        // the boot-details view is showing (Y held, show_boot_details, or a trigger put it on)
};

// Continuous hold timer: fires once after `need_ms` of uninterrupted activity; any gap resets it.
class HoldTimer {
public:
    explicit HoldTimer(int need_ms = 0) : need_(need_ms) {}
    bool update(bool active, int dt_ms) {
        if (!active) { held_ = 0; fired_ = false; return false; }
        held_ += dt_ms < 0 ? 0 : dt_ms;
        if (!fired_ && held_ >= need_) { fired_ = true; return true; }
        return false;
    }
    int held_ms() const { return held_; }
    int remaining_ms() const { return held_ >= need_ ? 0 : need_ - held_; }
    bool counting() const { return held_ > 0 && !fired_; }
private:
    int need_;
    int held_ = 0;
    bool fired_ = false;
};

struct QuitCountdown {
    bool show = false;
    bool boot_abort = false;   // false: the +/- combo
    int seconds = 0;           // whole seconds left, rounded up (3, 2, 1)
};

class QuitPolicy {
public:
    QuitPolicy() : combo_(kQuitComboHoldMs), boot_(kBootAbortHoldMs) {}

    // One frame. Returns the reason on the frame the quit starts, None otherwise (latched afterwards in reason()).
    QuitReason update(std::uint64_t buttons, int dt_ms, const BootContext& ctx) {
        const bool combo_held = (buttons & kQuitComboButtons) == kQuitComboButtons;
        const bool boot_ok = (buttons & SW_PLUS) && !ctx.have_game_frame && (ctx.stalled || ctx.details_on);
        const bool c = combo_.update(combo_held, dt_ms);
        const bool b = boot_.update(boot_ok, dt_ms);
        if (reason_ != QuitReason::None) return QuitReason::None;
        if (c) reason_ = QuitReason::HoldCombo;
        else if (b) reason_ = QuitReason::BootAbort;
        return reason_;
    }
    // The overlay's Exit entry (already confirmed by the menu).
    QuitReason request_menu_exit() {
        if (reason_ != QuitReason::None) return QuitReason::None;
        reason_ = QuitReason::MenuExit;
        return reason_;
    }
    QuitReason reason() const { return reason_; }
    bool requested() const { return reason_ != QuitReason::None; }

    // The on-screen countdown: whichever hold is closer to firing, once it has lasted kQuitCountdownShowMs.
    QuitCountdown countdown() const {
        QuitCountdown q;
        if (reason_ != QuitReason::None) return q;
        const bool c = combo_.counting() && combo_.held_ms() >= kQuitCountdownShowMs;
        const bool b = boot_.counting() && boot_.held_ms() >= kQuitCountdownShowMs;
        if (!c && !b) return q;
        q.show = true;
        q.boot_abort = b && (!c || boot_.remaining_ms() <= combo_.remaining_ms());
        const int rem = q.boot_abort ? boot_.remaining_ms() : combo_.remaining_ms();
        q.seconds = (rem + 999) / 1000;
        return q;
    }

private:
    HoldTimer combo_, boot_;
    QuitReason reason_ = QuitReason::None;
};

}  // namespace ngb::platform
