// SPDX-License-Identifier: GPL-3.0-or-later
// Overlay session: everything the Switch mains (hello NRO, game NRO) share and the host tests drive without libnx.
//   - loads settings.toml at start (a corrupt file is kept as <file>.bad, defaults are used, the error shows on the Info page),
//   - owns the OverlayController and wires its hooks: save -> settings::save_to_file (atomic, .bak), apply -> on_apply,
//   - turns the menu's open/close edges into pause requests on an IGamePause,
//   - follows handheld/docked changes (the profile in use switches; on_apply fires with the new resolved graphics),
//   - composites the overlay over a game frame (software rasteriser; the presenter then hands the frame to either backend).
// Design: docs/architecture/OVERLAY_MENU.md section 9.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "../platform/overclock.hpp"
#include "../platform/quit_policy.hpp"
#include "overlay.hpp"
#include "pause.hpp"
#include "raster.hpp"

namespace ngb::overlay {

using ngb::settings::ResolvedGraphics;

struct SessionConfig {
    std::string settings_path;                   // e.g. sdmc:/switch/ngb-switch/settings.toml
    OperationMode mode = OperationMode::Handheld;
    Lang system_lang = Lang::En;
    Capabilities caps;                           // what this build can honour
    IGamePause* pause = nullptr;                 // optional
    // Clock access for the opt-in overclock (ADR2-Q6). Null = this build cannot change clocks; the menu then refuses every
    // profile except Off. Nothing is applied until the user picks a profile; the session restores stock on destruction.
    ngb::platform::IClockBackend* clock_backend = nullptr;
    int surface_w = 1280, surface_h = 720;
    bool renderer_fell_back = false;             // RC13: deko3d was chosen but did not start or crashed early; Vulkan is in use (a notice says so)
    // RC13 Renderer row: the front end can end this run and start the game again (returns whether it can chain by itself:
    // NRO next-load; false = it only exits and the player reopens the game). Null = no "Save and restart" row.
    std::function<bool()> restart;
    bool allow_exit = false;                     // the front end can quit: the menu offers "Exit to homebrew menu" and the quit holds work
    std::string build_id;                        // shown at the right of the menu footer ("ngb-switch 0.9.0-rc1 (abc1234)"); empty = none
};

class Session {
public:
    explicit Session(const SessionConfig& cfg);
    ~Session();
    Session(Session&&) = default;  // returned by value from helpers (the hooks capture this: only moves that are elided are safe)

    OverlayController& ctl() { return *ctl_; }
    const OverlayController& ctl() const { return *ctl_; }
    Menu& menu() { return ctl_->menu; }

    // Called whenever the settings in effect change, and once after a console mode change, with the resolved graphics.
    // Set it before the first update() if the consumer needs the initial values too (initial() reports them).
    std::function<void(const Settings&, const ResolvedGraphics&)> on_apply;
    // Fired after a successful save (path written).
    std::function<void(const std::string& path)> on_saved;

    // One frame: pad -> overlay -> pause edge. Returns what the game may see.
    OverlayOutput update(int dt_ms, const PadFrame& in);
    // Console operation mode changed (dock/undock): the matching profile becomes the one in use.
    void set_mode(OperationMode m);
    void set_surface(int w, int h) { sw_ = w; sh_ = h; ctl_->set_surface(w, h); }
    // Quitting (src/platform/quit_policy.hpp): never by a short '+'. The front end refreshes the boot context every pass and
    // leaves its main loop once quit_reason() is not None. Always None when allow_exit is false.
    void set_boot_context(const ngb::platform::BootContext& c) { boot_ctx_ = c; }
    // RC13 Cheats: the "CHEAT ON" badge in the top-right corner while a cheat is applied in the running game.
    void set_cheat_badge(bool on) { cheat_badge_ = on; }
    // The kill chord (input_map.hpp kCheatKillChord, held kCheatKillHoldMs): armed while the master switch is on. Armed and held, the
    // chord is hidden from the game and the menu; take_cheat_kill() is true once when the hold completes.
    void set_cheat_kill_armed(bool on) {
        cheat_kill_armed_ = on;
        if (!on) cheat_kill_ms_ = 0;
    }
    bool take_cheat_kill() {
        const bool k = cheat_kill_pending_;
        cheat_kill_pending_ = false;
        return k;
    }
    bool cheat_badge() const { return cheat_badge_; }
    ngb::platform::QuitReason quit_reason() const { return quit_.reason(); }
    // Leaves through the same path as the menu's Exit entry (the front end's quit machine, saves flushed). For the self-test chain.
    void request_exit() { quit_.request_menu_exit(); }
    // Draws the overlay (performance meter + menu) over `frame`, in place.
    void compose(Image& frame) const;
    void draw(DrawList& dl) const { ctl_->draw(dl); draw_quit(dl, sw_, sh_); }

    // The console is leaving the foreground (sleep, HOME, exit request): clocks go back to stock and the menu shows Off.
    // Call it from the applet handling; the destructor does the same, and platform::overclock_emergency_restore covers crashes.
    // `where` names the path in the OC_RESTORE lines; `full` (exit, setup restart) also writes back a domain this session did not
    // change but that is off the official baseline (a leftover of an earlier run).
    void clocks_to_stock(const char* where = "suspend", bool full = false);
    // rc10.1: the official configuration's rates (platform::choose_baseline): the stock every restore goes back to. Call at boot,
    // after a docked/handheld change and after the focus comes back, before set_mode.
    void set_clock_baseline(const ngb::platform::ClockBaseline& b) { if (oc_) oc_->set_baseline(b); }
    void set_cpu_boost(bool on) { if (oc_) oc_->set_cpu_boost(on); }
    OperationMode mode() const { return mode_; }
    // The Info page's effective values (Menu::set_effective_rows).
    void set_effective_rows(Menu::InfoRows rows) { ctl_->menu.set_effective_rows(std::move(rows)); }
    const Settings& applied() const { return ctl_->menu.applied(); }
    ResolvedGraphics resolved() const { return ngb::settings::resolve(applied(), mode_); }
    const ngb::settings::Diagnostics& load_diag() const { return diag_; }
    bool corrupt_file_kept() const { return bad_kept_; }
    const std::string& path() const { return path_; }
    bool pause_requested() const { return pause_state_; }
    // OC-1 (founder 2026-12-17: "Yes let's remember it"): call once, after the title is up. When the user chose a profile AND
    // ticked Remember in an earlier session, that profile is applied now and the footer says "Overclock: <profile> (remembered)".
    // Not applied (a notice says why) when L+R+Minus was held at boot (skip once; the remember flag is kept) or when the
    // previous session ended uncleanly with a profile active (safe mode: the remember flag was already cleared and saved).
    // Without a remembered profile it does nothing. Later calls do nothing.
    void apply_remembered_overclock();
    // OC-2: effective clocks. While a profile is active the session reads the clocks back every few seconds and puts the target
    // back if the OS moved them (apm mode change, resume). `on_overclock_event` gets technical log lines (OC_APPLY / OC_REASSERT /
    // OC_FAIL) for the diag log; the Info page shows ngb::platform::overclock_status_text.
    std::function<void(const std::string&)> on_overclock_event;
    ngb::platform::OverclockStatus overclock_status() const { return oc_ ? oc_->status() : ngb::platform::OverclockStatus(); }
    bool overclock_skipped() const { return boot_skip_; }
    // OC-3: two or more sessions in a row crashed with a profile active: Boosted and High are refused until a clean exit with a
    // profile. A session ended from outside (HOME close, power off) is not a crash and does not count (rc11 console fix).
    bool crash_loop() const { return oc_crashes_ >= 2; }
    int overclock_crashes() const { return oc_crashes_; }
    // The previous session left its marker with the crash note (it crashed with a profile active). For the OC_BOOT line.
    bool overclock_marker_crash() const { return oc_marker_crash_; }
    bool overclock_safe_mode() const { return safe_mode_; }
    // Crash loop before the first game frame: two launches in a row ended (crash, kill, power loss) before game_frame_seen().
    // The graphics profiles and the overclock went back to the defaults (file rewritten, the old one kept as <settings>.crashed).
    // The front end calls game_frame_seen() once, when the first game frame is on screen; it ends the loop.
    bool boot_safe_mode() const { return safe_boot_; }
    void game_frame_seen();
    // The main loop has ended by any planned path (also the destructor): the launch did not crash.
    void mark_clean_exit();
    // The overclock profile in force (Off when the build or console cannot change clocks). Read-only, for the diag log.
    ngb::settings::OverclockProfile overclock_profile() const {
        return oc_ ? oc_->active() : ngb::settings::OverclockProfile::Off;
    }

private:
    void sync_pause(bool want);
    void draw_quit(DrawList& dl, int w, int h) const;
    bool allow_exit_ = false;
    int sw_ = 1280, sh_ = 720;
    ngb::platform::QuitPolicy quit_;
    ngb::platform::BootContext boot_ctx_;
    void sync_marker();
    void refresh_oc_status(const char* event);
    void note_ext_cap();
    ngb::settings::OverclockProfile ext_cap_noted_ = ngb::settings::OverclockProfile::Off;   // profile whose sys-clk cap was announced
    bool oc_was_active_ = false;
    std::string boot_path_, boot_crash_path_;
    int boot_crashes_ = 0;        // launches that ended before the first game frame, counted across launches
    bool boot_marker_on_ = false;
    bool safe_boot_ = false;
    bool cheat_badge_ = false;
    bool cheat_kill_armed_ = false, cheat_kill_pending_ = false;
    int cheat_kill_ms_ = 0;
    int oc_crashes_ = 0;          // sessions that crashed with a profile active, counted across launches (OC-3 crash-loop safe mode)
    bool oc_marker_crash_ = false;
    std::string crash_path_;
    std::string path_;
    OperationMode mode_;
    IGamePause* pause_;
    ngb::settings::Diagnostics diag_;
    bool bad_kept_ = false;
    bool pause_state_ = false;
    // OC-1: a small file next to settings.toml that exists while a profile is applied and is removed on every clean restore. If
    // it is still there at the next launch the previous session crashed or was killed with the profile active.
    std::string marker_path_;
    bool marker_on_ = false;
    bool safe_mode_ = false;      // previous session ended uncleanly with a profile active
    bool boot_skip_ = false;      // L+R+Minus seen before the remembered profile was applied
    bool boot_done_ = false;      // apply_remembered_overclock already ran
    std::unique_ptr<ngb::platform::OverclockController> oc_;  // before ctl_: the menu hook calls it
    std::unique_ptr<OverlayController> ctl_;
};

// The text of the <settings>.oc-active marker left by the previous session says it crashed (the crash path appended the note),
// as opposed to a process ended from outside with a profile active. Only crashes count towards Session::crash_loop().
bool overclock_marker_says_crash(const std::string& marker_text);

}  // namespace ngb::overlay
