// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_applet"
#include "check.hpp"

#include "../../src/platform/applet_state.hpp"

using namespace ngb::platform;

static AppletEvent mode(OpMode m) { return AppletEvent::op_mode(m); }
static AppletEvent focus(Focus f) { return AppletEvent::focus_changed(f); }

TEST(starts_running_with_initial_mode) {
    AppletMachine m(OpMode::Docked);
    CHECK(m.state() == RunState::Running && m.applied_mode() == OpMode::Docked && !m.mode_change_pending());
}

TEST(dock_event_is_debounced_then_applied_once) {
    AppletMachine m(OpMode::Handheld);
    Actions a = m.on_event(mode(OpMode::Docked), 1000);
    CHECK(a.count == 0 && m.mode_change_pending());
    CHECK(m.tick(1200).count == 0);
    CHECK(m.tick(1499).count == 0);
    a = m.tick(1500);
    CHECK(a.has(Action::ResolveSettings) && a.has(Action::RecreateSwapchain) && a.mode == OpMode::Docked);
    CHECK(m.applied_mode() == OpMode::Docked && !m.mode_change_pending());
    CHECK(m.tick(5000).count == 0);  // not repeated
}

TEST(burst_of_events_restarts_the_window) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(mode(OpMode::Docked), 1000);
    m.on_event(mode(OpMode::Docked), 1400);   // docking sends several events
    CHECK(m.tick(1600).count == 0);            // 1400 + 500 not reached
    CHECK(m.tick(1900).has(Action::ResolveSettings));
}

TEST(flapping_back_to_the_applied_mode_does_nothing) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(mode(OpMode::Docked), 1000);
    m.on_event(mode(OpMode::Handheld), 1100);
    CHECK(!m.mode_change_pending());
    CHECK(m.tick(5000).count == 0);
}

TEST(undock_after_dock) {
    AppletMachine m(OpMode::Docked);
    m.on_event(mode(OpMode::Handheld), 0);
    Actions a = m.tick(500);
    CHECK(a.mode == OpMode::Handheld && a.has(Action::RecreateSwapchain));
    m.on_event(mode(OpMode::Docked), 10000);
    a = m.tick(10500);
    CHECK(a.mode == OpMode::Docked);
}

TEST(out_of_focus_pauses_and_back_resumes) {
    AppletMachine m(OpMode::Handheld);
    Actions a = m.on_event(focus(Focus::OutOfFocus), 0);
    CHECK(a.has(Action::PauseGame) && a.has(Action::MuteAudio) && a.has(Action::StopRumble));
    CHECK(!a.has(Action::StopPresenting) && !a.has(Action::FlushSaves));
    CHECK(m.state() == RunState::Paused);
    a = m.on_event(focus(Focus::InFocus), 10);
    CHECK(a.has(Action::ResumeGame) && a.has(Action::UnmuteAudio) && a.has(Action::RepollInput));
    CHECK(m.state() == RunState::Running);
}

TEST(home_or_sleep_flushes_saves_and_stops_presenting) {
    AppletMachine m(OpMode::Handheld);
    Actions a = m.on_event(focus(Focus::Background), 0);
    CHECK(a.has(Action::PauseGame) && a.has(Action::MuteAudio) && a.has(Action::StopRumble));
    CHECK(a.has(Action::StopPresenting) && a.has(Action::FlushSaves));
    CHECK(m.state() == RunState::Suspended);
    // duplicates are idempotent
    CHECK(m.on_event(focus(Focus::Background), 1).count == 0);
    a = m.on_event(focus(Focus::InFocus), 100000);
    CHECK(a.has(Action::ResumePresenting) && a.has(Action::ResumeGame) && a.has(Action::UnmuteAudio) && a.has(Action::RepollInput));
    CHECK(m.state() == RunState::Running);
}

TEST(pause_then_background_does_not_pause_twice) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::OutOfFocus), 0);
    Actions a = m.on_event(focus(Focus::Background), 1);
    CHECK(!a.has(Action::PauseGame) && a.has(Action::StopPresenting) && a.has(Action::FlushSaves));
    a = m.on_event(focus(Focus::OutOfFocus), 2);  // back to a library applet over us
    CHECK(a.has(Action::ResumePresenting) && m.state() == RunState::Paused);
}

TEST(mode_change_while_asleep_is_applied_on_wake_without_waiting) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::Background), 0);
    m.on_event(mode(OpMode::Docked), 50);
    CHECK(m.tick(10000).count == 0);  // not applied while suspended
    CHECK(m.mode_change_pending());
    Actions a = m.on_event(focus(Focus::InFocus), 20000);
    CHECK(a.has(Action::ResolveSettings) && a.has(Action::RecreateSwapchain) && a.mode == OpMode::Docked);
    CHECK(m.applied_mode() == OpMode::Docked);
}

TEST(mode_change_and_return_during_sleep_is_a_noop_on_wake) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::Background), 0);
    m.on_event(mode(OpMode::Docked), 50);
    m.on_event(mode(OpMode::Handheld), 60);
    Actions a = m.on_event(focus(Focus::InFocus), 70);
    CHECK(!a.has(Action::ResolveSettings));
}

TEST(resume_message_repolls_input) {
    AppletMachine m(OpMode::Handheld);
    CHECK(m.on_event(AppletEvent::resume_message(), 0).has(Action::RepollInput));
    CHECK(m.state() == RunState::Running);
}

TEST(exit_request_flushes_and_shuts_down_once) {
    AppletMachine m(OpMode::Docked);
    Actions a = m.on_event(AppletEvent::exit_request(), 0);
    CHECK(a.has(Action::FlushSaves) && a.has(Action::BeginShutdown) && a.has(Action::MuteAudio) && a.has(Action::StopRumble));
    CHECK(m.exit_requested() && m.state() == RunState::Exiting);
    // everything afterwards is ignored
    CHECK(m.on_event(AppletEvent::exit_request(), 1).count == 0);
    CHECK(m.on_event(focus(Focus::InFocus), 2).count == 0);
    CHECK(m.on_event(mode(OpMode::Handheld), 3).count == 0);
    CHECK(m.tick(100000).count == 0);
}

TEST(exit_while_suspended_still_flushes) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::Background), 0);
    Actions a = m.on_event(AppletEvent::exit_request(), 5);
    CHECK(a.has(Action::BeginShutdown) && a.has(Action::FlushSaves));
}

TEST(tick_with_clock_going_backwards_does_not_misfire) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(mode(OpMode::Docked), 5000);
    CHECK(m.tick(100).count == 0);  // now < last event
    CHECK(m.mode_change_pending());
}

TEST(rc11_sleep_wake_with_a_dock_change_resumes_in_one_batch_in_order) {
    // Handheld, sleep, docked while asleep, wake: one batch that resumes presenting before the swapchain is rebuilt, with
    // the mode of the dock, and nothing is applied a second time by the next ticks.
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::Background), 0);
    m.on_event(AppletEvent::op_mode(OpMode::Docked), 100);
    Actions a = m.tick(5000);
    CHECK(a.count == 0 && m.state() == RunState::Suspended && m.applied_mode() == OpMode::Handheld);
    a = m.on_event(focus(Focus::InFocus), 600000);
    CHECK(a.has(Action::ResumePresenting) && a.has(Action::UnmuteAudio) && a.has(Action::ResumeGame) && a.has(Action::RepollInput));
    CHECK(a.has(Action::ResolveSettings) && a.has(Action::RecreateSwapchain) && a.mode == OpMode::Docked);
    int rp = -1, rs = -1;
    for (int i = 0; i < a.count; ++i) {
        if (a.list[i] == Action::ResumePresenting) rp = i;
        if (a.list[i] == Action::RecreateSwapchain) rs = i;
    }
    CHECK(rp >= 0 && rp < rs);
    CHECK(m.tick(600100).count == 0 && m.tick(601000).count == 0 && !m.mode_change_pending());
}

TEST(rc11_home_then_library_applet_then_back_runs_every_resume_action_once) {
    AppletMachine m(OpMode::Docked);
    m.on_event(focus(Focus::Background), 0);                         // HOME
    Actions a = m.on_event(focus(Focus::OutOfFocus), 10);            // a library applet over the title
    CHECK(a.has(Action::ResumePresenting) && !a.has(Action::ResumeGame) && m.state() == RunState::Paused);
    a = m.on_event(focus(Focus::InFocus), 20);
    CHECK(a.has(Action::ResumeGame) && a.has(Action::UnmuteAudio) && m.state() == RunState::Running);
    CHECK(m.on_event(focus(Focus::InFocus), 30).count == 0);         // a repeated message does nothing
}

TEST(rc11_exit_request_while_paused_still_shuts_down_once) {
    AppletMachine m(OpMode::Handheld);
    m.on_event(focus(Focus::OutOfFocus), 0);
    Actions a = m.on_event(AppletEvent::exit_request(), 5);
    CHECK(a.has(Action::FlushSaves) && a.has(Action::BeginShutdown) && !a.has(Action::PauseGame) && m.exit_requested());
    CHECK(m.on_event(AppletEvent::exit_request(), 6).count == 0);
}

TEST(constants_match_the_design_doc) {
    CHECK(kOpModeDebounceMs == 500 && kExitBudgetMs == 1000);
}
