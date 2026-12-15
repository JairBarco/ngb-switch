// SPDX-License-Identifier: GPL-3.0-or-later
#include "applet_state.hpp"

namespace ngb::platform {

void AppletMachine::apply_pending(Actions& a) {
    applied_ = pending_;
    a.mode = applied_;
    a.push(Action::ResolveSettings);
    a.push(Action::RecreateSwapchain);
}

Actions AppletMachine::on_event(const AppletEvent& e, uint64_t now_ms) {
    Actions a;
    a.mode = applied_;
    if (state_ == RunState::Exiting) return a;  // nothing after exit

    switch (e.type) {
        case AppletEvent::ExitRequest:
            if (state_ == RunState::Running) { a.push(Action::PauseGame); }
            a.push(Action::MuteAudio);
            a.push(Action::StopRumble);
            a.push(Action::FlushSaves);
            a.push(Action::BeginShutdown);
            state_ = RunState::Exiting;
            break;

        case AppletEvent::OperationMode:
            pending_ = e.mode;
            last_mode_event_ms_ = now_ms;  // restarts the debounce window; flapping back to the applied mode is a no-op
            break;

        case AppletEvent::ResumeMessage:
            a.push(Action::RepollInput);
            break;

        case AppletEvent::FocusChanged:
            switch (e.focus) {
                case Focus::InFocus:
                    if (state_ != RunState::Running) {
                        // While away the debounce window may not have elapsed; apply any pending change now so the
                        // first frame after resume uses the right mode.
                        a.push(Action::ResumePresenting);
                        a.push(Action::UnmuteAudio);
                        a.push(Action::ResumeGame);
                        a.push(Action::RepollInput);
                        state_ = RunState::Running;
                        if (pending_ != applied_) apply_pending(a);
                    }
                    break;
                case Focus::OutOfFocus:
                    if (state_ == RunState::Running) {
                        a.push(Action::PauseGame);
                        a.push(Action::MuteAudio);
                        a.push(Action::StopRumble);
                        state_ = RunState::Paused;
                    } else if (state_ == RunState::Suspended) {
                        a.push(Action::ResumePresenting);
                        state_ = RunState::Paused;
                    }
                    break;
                case Focus::Background:
                    if (state_ == RunState::Running) {
                        a.push(Action::PauseGame);
                        a.push(Action::MuteAudio);
                        a.push(Action::StopRumble);
                    }
                    if (state_ != RunState::Suspended) {
                        a.push(Action::StopPresenting);
                        a.push(Action::FlushSaves);  // sleep may follow; saves must be safe before the OS suspends us
                        state_ = RunState::Suspended;
                    }
                    break;
            }
            break;
    }
    return a;
}

Actions AppletMachine::tick(uint64_t now_ms) {
    Actions a;
    a.mode = applied_;
    if (state_ != RunState::Running) return a;  // paused/suspended: applied on resume
    if (pending_ != applied_ && now_ms >= last_mode_event_ms_ && now_ms - last_mode_event_ms_ >= kOpModeDebounceMs)
        apply_pending(a);
    return a;
}

}  // namespace ngb::platform
