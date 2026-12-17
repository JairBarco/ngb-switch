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
    void set_surface(int w, int h) { ctl_->set_surface(w, h); }
    // Draws the overlay (performance meter + menu) over `frame`, in place.
    void compose(Image& frame) const;
    void draw(DrawList& dl) const { ctl_->draw(dl); }

    // The console is leaving the foreground (sleep, HOME, exit request): clocks go back to stock and the menu shows Off.
    // Call it from the applet handling; the destructor does the same, and platform::overclock_emergency_restore covers crashes.
    void clocks_to_stock();
    OperationMode mode() const { return mode_; }
    const Settings& applied() const { return ctl_->menu.applied(); }
    ResolvedGraphics resolved() const { return ngb::settings::resolve(applied(), mode_); }
    const ngb::settings::Diagnostics& load_diag() const { return diag_; }
    bool corrupt_file_kept() const { return bad_kept_; }
    const std::string& path() const { return path_; }
    bool pause_requested() const { return pause_state_; }
    // The overclock profile in force (Off when the build or console cannot change clocks). Read-only, for the diag log.
    ngb::settings::OverclockProfile overclock_profile() const {
        return oc_ ? oc_->active() : ngb::settings::OverclockProfile::Off;
    }

private:
    void sync_pause(bool want);
    std::string path_;
    OperationMode mode_;
    IGamePause* pause_;
    ngb::settings::Diagnostics diag_;
    bool bad_kept_ = false;
    bool pause_state_ = false;
    std::unique_ptr<ngb::platform::OverclockController> oc_;  // before ctl_: the menu hook calls it
    std::unique_ptr<OverlayController> ctl_;
};

}  // namespace ngb::overlay
