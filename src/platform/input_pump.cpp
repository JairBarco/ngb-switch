// SPDX-License-Identifier: GPL-3.0-or-later
#include "input_pump.hpp"

#include <utility>

namespace ngb::platform {

InputPump::InputPump(XboxPadBridge& bridge, PollFn poll, NowFn now, int port)
    : bridge_(bridge), poll_(std::move(poll)), now_(std::move(now)), port_(port) {}

std::uint64_t InputPump::game_buttons(const Filter& f, std::uint64_t raw) {
    if (f.block) return 0;
    if (f.kill_chord && (raw & f.kill_chord) == f.kill_chord) raw &= ~f.kill_chord;   // Back must not skip a scene while cheats are killed
    return strip_overlay_chord(raw, f.chord) & ~f.swallow;
}

void InputPump::sample_locked(bool guest) {
    SwitchPadState s;
    connected_ = poll_ ? poll_(s) : false;
    raw_ = s;
    last_ns_ = now_ ? now_() : 0;
    SwitchPadState g = s;
    g.buttons = game_buttons(filter_, s.buttons);
    bridge_.publish(port_, g, connected_, filter_.block, filter_.cfg);
    if (guest) ++stats_.guest_polls;
    else ++stats_.presenter_polls;
}

bool InputPump::on_guest_vblank() {
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
        ++stats_.guest_busy_skips;   // racy counter on purpose: diagnostics only
        return false;
    }
    sample_locked(true);
    return true;
}

SwitchPadState InputPump::latest(std::int64_t max_age_ns, bool* connected) {
    std::lock_guard<std::mutex> g(mu_);
    const std::int64_t now = now_ ? now_() : 0;
    if (last_ns_ < 0 || now - last_ns_ > max_age_ns) sample_locked(false);
    if (connected) *connected = connected_;
    return raw_;
}

void InputPump::set_filter(const Filter& f) {
    std::lock_guard<std::mutex> g(mu_);
    filter_ = f;
    // Re-publish the newest sample under the new verdict at once (menu opened or closed this frame), so the guest never
    // reads a state the overlay has already ruled out.
    if (last_ns_ >= 0) {
        SwitchPadState s = raw_;
        s.buttons = game_buttons(filter_, raw_.buttons);
        bridge_.publish(port_, s, connected_, filter_.block, filter_.cfg);
    }
}

bool InputPump::take_rumble(int strength_percent, RumbleValue& out, const std::function<void(const RumbleValue&)>& drive) {
    std::lock_guard<std::mutex> g(mu_);
    if (!bridge_.take_rumble(port_, strength_percent, out)) return false;
    if (drive) drive(out);
    return true;
}

InputPump::Stats InputPump::stats() const {
    std::lock_guard<std::mutex> g(mu_);
    return stats_;
}

std::int64_t InputPump::last_sample_ns() const {
    std::lock_guard<std::mutex> g(mu_);
    return last_ns_;
}

}  // namespace ngb::platform
