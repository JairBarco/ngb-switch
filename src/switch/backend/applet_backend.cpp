// SPDX-License-Identifier: GPL-3.0-or-later
#include "applet_backend.hpp"

namespace ngb::sw {

using platform::AppletEvent;
using platform::Focus;
using platform::OpMode;

OpMode AppletBackend::query_mode() {
    return appletGetOperationMode() == AppletOperationMode_Console ? OpMode::Docked : OpMode::Handheld;
}

AppletBackend::AppletBackend() : machine_(query_mode()) {}

AppletBackend::~AppletBackend() {
    if (hooked_) appletUnhook(&cookie_);
}

void AppletBackend::init() {
    if (hooked_) return;
    appletHook(&cookie_, &AppletBackend::hook_cb, this);
    hooked_ = true;
}

OpMode AppletBackend::current_mode() const { return machine_.applied_mode(); }

void AppletBackend::push(const AppletEvent& e) {
    if (count_ == kQueue) return;  // drop on overflow; the state machine is idempotent on repeats
    queue_[(head_ + count_) % kQueue] = e;
    ++count_;
}

void AppletBackend::hook_cb(AppletHookType type, void* param) {
    AppletBackend* self = static_cast<AppletBackend*>(param);
    switch (type) {
        case AppletHookType_OnOperationMode:
            self->push(AppletEvent::op_mode(query_mode()));
            break;
        case AppletHookType_OnFocusState: {
            const AppletFocusState f = appletGetFocusState();
            self->push(AppletEvent::focus_changed(f == AppletFocusState_InFocus ? Focus::InFocus
                                                  : f == AppletFocusState_OutOfFocus ? Focus::OutOfFocus : Focus::Background));
            break;
        }
        case AppletHookType_OnResume:
            self->push(AppletEvent::resume_message());
            break;
        case AppletHookType_OnExitRequest:
            self->push(AppletEvent::exit_request());
            break;
        default:
            break;
    }
}

int AppletBackend::poll(uint64_t now_ms, platform::Actions* out, int max_out) {
    int n = 0;
    while (count_ > 0) {
        const AppletEvent e = queue_[head_];
        head_ = (head_ + 1) % kQueue;
        --count_;
        const platform::Actions a = machine_.on_event(e, now_ms);
        if (a.count > 0 && n < max_out) out[n++] = a;
    }
    const platform::Actions t = machine_.tick(now_ms);
    if (t.count > 0 && n < max_out) out[n++] = t;
    return n;
}

}  // namespace ngb::sw
