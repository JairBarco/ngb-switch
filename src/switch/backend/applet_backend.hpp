// SPDX-License-Identifier: GPL-3.0-or-later
// libnx applet hooks -> platform::AppletMachine. Compiled by ./Makefile only.
// Note: with libnx's default focus handling the process is suspended inside appletMainLoop() while HOME is open or
// the console sleeps, so hooks for those arrive around that call (unverified on hardware).
#pragma once
#include <stdint.h>

#include <switch.h>

#include "applet_state.hpp"

namespace ngb::sw {

class AppletBackend {
public:
    AppletBackend();
    ~AppletBackend();
    void init();  // registers the hook; reads the current operation mode
    // Call once per frame after appletMainLoop(). Runs queued events through the state machine and the debounce
    // tick; returns the number of Actions written to out (0..max_out).
    int poll(uint64_t now_ms, platform::Actions* out, int max_out);
    platform::OpMode current_mode() const;
    const platform::AppletMachine& machine() const { return machine_; }
    static platform::OpMode query_mode();

private:
    static void hook_cb(AppletHookType type, void* param);
    void push(const platform::AppletEvent& e);
    static constexpr int kQueue = 16;
    platform::AppletEvent queue_[kQueue];
    int head_ = 0, count_ = 0;
    AppletHookCookie cookie_{};
    bool hooked_ = false;
    platform::AppletMachine machine_;
};

}  // namespace ngb::sw
