// SPDX-License-Identifier: GPL-3.0-or-later
// Operation-mode and applet-lifecycle state machine (docked/handheld, focus loss, HOME/sleep, exit request).
// Pure logic: the libnx backend (src/switch/backend/applet_backend.cpp) translates appletHook callbacks into
// AppletEvent and executes the returned Actions. Design: PLATFORM_LAYER.md section 5.
#pragma once
#include <cstdint>

namespace ngb::platform {

enum class OpMode : uint8_t { Handheld, Docked };
// Mirrors libnx AppletFocusState (InFocus=1, OutOfFocus=2 library applet open, Background=3 HOME menu or sleeping).
enum class Focus : uint8_t { InFocus, OutOfFocus, Background };

struct AppletEvent {
    enum Type : uint8_t { OperationMode, FocusChanged, ResumeMessage, ExitRequest } type;
    OpMode mode = OpMode::Handheld;   // OperationMode
    Focus focus = Focus::InFocus;     // FocusChanged
    static AppletEvent op_mode(OpMode m) { AppletEvent e{OperationMode}; e.mode = m; return e; }
    static AppletEvent focus_changed(Focus f) { AppletEvent e{FocusChanged}; e.focus = f; return e; }
    static AppletEvent resume_message() { return AppletEvent{ResumeMessage}; }
    static AppletEvent exit_request() { return AppletEvent{ExitRequest}; }
};

enum class Action : uint8_t {
    PauseGame, ResumeGame,
    MuteAudio, UnmuteAudio,          // fade out/in through Mixer::gate()
    StopRumble,
    StopPresenting, ResumePresenting,
    FlushSaves,
    RepollInput,                     // re-read pad state, drop stale edges
    ResolveSettings,                 // settings::resolve() for Actions::mode
    RecreateSwapchain,               // at the next frame boundary
    BeginShutdown,                   // clean exit; budget kExitBudgetMs
};

struct Actions {
    static constexpr int kMax = 10;
    Action list[kMax];
    int count = 0;
    OpMode mode = OpMode::Handheld;  // valid with ResolveSettings
    void push(Action a) { if (count < kMax) list[count++] = a; }
    bool has(Action a) const { for (int i = 0; i < count; ++i) if (list[i] == a) return true; return false; }
};

enum class RunState : uint8_t { Running, Paused, Suspended, Exiting };

constexpr uint32_t kOpModeDebounceMs = 500;  // docking sends several events (unverified; PLATFORM_LAYER.md section 5)
constexpr uint32_t kExitBudgetMs = 1000;     // keep exit work under about a second

class AppletMachine {
public:
    explicit AppletMachine(OpMode initial) : applied_(initial), pending_(initial) {}

    Actions on_event(const AppletEvent& e, uint64_t now_ms);
    // Call every frame (or at least every 100 ms): applies a debounced operation-mode change once it is stable.
    Actions tick(uint64_t now_ms);

    RunState state() const { return state_; }
    OpMode applied_mode() const { return applied_; }   // the mode the renderer/settings currently use
    bool mode_change_pending() const { return pending_ != applied_; }
    bool exit_requested() const { return state_ == RunState::Exiting; }

private:
    void apply_pending(Actions& a);
    RunState state_ = RunState::Running;
    OpMode applied_, pending_;
    uint64_t last_mode_event_ms_ = 0;
};

}  // namespace ngb::platform
