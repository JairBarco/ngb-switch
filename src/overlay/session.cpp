// SPDX-License-Identifier: GPL-3.0-or-later
#include "session.hpp"

#include <cstdio>
#include <memory>

#include "../platform/input_map.hpp"

namespace ngb::overlay {

static constexpr std::uint64_t kSkipChord = ngb::platform::SW_L | ngb::platform::SW_R | ngb::platform::SW_MINUS;

Session::Session(const SessionConfig& cfg) : path_(cfg.settings_path), mode_(cfg.mode), pause_(cfg.pause) {
    ngb::settings::LoadResult lr = ngb::settings::load_from_file(path_);
    diag_ = lr.diag;
    if (!lr.diag.ok()) {
        // Unparseable file: use defaults and keep the broken file for the user (SETTINGS.md section 4), so the next save
        // does not destroy it. A previous .bad is replaced.
        const std::string bad = path_ + ".bad";
        std::remove(bad.c_str());
        if (std::rename(path_.c_str(), bad.c_str()) == 0) {
            bad_kept_ = true;
            diag_.warnings.push_back("unreadable file kept as '" + bad + "'");
        } else {
            diag_.warnings.push_back("unreadable file could not be moved aside");
        }
    }
    marker_path_ = path_ + ".oc-active";
    if (std::FILE* f = std::fopen(marker_path_.c_str(), "rb")) {
        // The previous session ended with a profile still active (crash, kill, power loss). Safe mode: a remembered profile is
        // forgotten (file rewritten with remember = false) so the next launches are stock until the user chooses again.
        std::fclose(f);
        std::remove(marker_path_.c_str());
        if (lr.settings.overclock.remember && lr.settings.overclock.profile != ngb::settings::OverclockProfile::Off) {
            safe_mode_ = true;
            lr.settings.overclock = ngb::settings::Overclock();
            if (lr.diag.ok()) {
                std::string err;
                if (!ngb::settings::save_to_file(path_, lr.settings, &err)) diag_.warnings.push_back("could not save the cleared overclock choice: " + err);
            }
        }
    }
    if (cfg.clock_backend) {
        oc_ = std::make_unique<ngb::platform::OverclockController>(*cfg.clock_backend);
        ngb::platform::overclock_set_emergency(oc_.get());
    }
    ctl_ = std::make_unique<OverlayController>(lr.settings, mode_, cfg.system_lang);
    ctl_->menu.caps = cfg.caps;
    ctl_->menu.set_build_id(cfg.build_id);
    ctl_->menu.set_diagnostics(diag_);
    ctl_->set_surface(cfg.surface_w, cfg.surface_h);
    ctl_->menu.hooks.apply = [this](const Settings& s) {
        if (on_apply) on_apply(s, ngb::settings::resolve(s, mode_));
    };
    ctl_->menu.hooks.overclock = [this](ngb::settings::OverclockProfile p, std::string* err) {
        if (!oc_) {
            if (p == ngb::settings::OverclockProfile::Off) return true;
            if (err) *err = "no clock access in this build";
            return false;
        }
        const bool ok = oc_->select(p, mode_ == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld, err);
        sync_marker();
        return ok;
    };
    ctl_->menu.hooks.save = [this](const Settings& s, std::string* err) {
        const bool ok = ngb::settings::save_to_file(path_, s, err);
        if (ok && on_saved) on_saved(path_);
        return ok;
    };
}

Session::~Session() {
    if (oc_) {
        oc_->on_exit();
        ngb::platform::overclock_set_emergency(nullptr);
    }
    sync_marker();
}

// The marker exists exactly while a profile is applied and the restore has not happened. Writing it before the clocks move
// would be safer against a crash in between, but a failed apply then needs the removal; the controller restores on failure.
void Session::sync_marker() {
    const bool want = oc_ && oc_->changed();
    if (want == marker_on_) return;
    if (want) {
        if (std::FILE* f = std::fopen(marker_path_.c_str(), "wb")) { std::fputs("overclock active\n", f); std::fclose(f); }
    } else {
        std::remove(marker_path_.c_str());
    }
    marker_on_ = want;
}

void Session::apply_remembered_overclock() {
    if (boot_done_) return;
    boot_done_ = true;
    const ngb::settings::Overclock& o = ctl_->menu.working().overclock;
    if (safe_mode_) { ctl_->menu.notice(Str::NoticeOcSafeMode); return; }
    if (!o.remember || o.profile == ngb::settings::OverclockProfile::Off) return;
    const std::string name = tr(ctl_->menu.lang(), o.profile == ngb::settings::OverclockProfile::Mild ? Str::OcMild : Str::OcBoosted);
    if (boot_skip_) { ctl_->menu.notice(Str::NoticeOcSkipped, name); return; }
    if (!oc_) return;   // a build without clock access: the profile stays remembered, nothing to apply
    const ngb::settings::OverclockProfile p = o.profile;
    ctl_->menu.set_value(Field::Overclock, static_cast<int>(p));
    if (ctl_->menu.overclock_active() == p) ctl_->menu.notice(Str::NoticeOcRemembered, name);   // else the failure status shows
}

void Session::clocks_to_stock() {
    if (!oc_) return;
    oc_->on_suspend();
    ctl_->menu.overclock_released();
    sync_marker();
}

void Session::sync_pause(bool want) {
    if (want == pause_state_) return;
    pause_state_ = want;
    if (pause_) pause_->set_paused(want);
}

OverlayOutput Session::update(int dt_ms, const PadFrame& in) {
    if (!boot_done_ && (in.buttons & kSkipChord) == kSkipChord) boot_skip_ = true;   // held at boot: skip once
    OverlayOutput out = ctl_->update(dt_ms, in);
    // The controller can drop to Off by itself (a dock-change re-apply the console refused): the menu follows.
    if (oc_ && oc_->active() == ngb::settings::OverclockProfile::Off) ctl_->menu.overclock_released();
    sync_marker();
    sync_pause(out.want_pause);
    return out;
}

void Session::set_mode(OperationMode m) {
    if (m == mode_) return;
    mode_ = m;
    ctl_->menu.set_console_mode(m);
    if (oc_) oc_->on_mode_change(m == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld);
    sync_marker();
    if (on_apply) on_apply(applied(), resolved());
}

void Session::compose(Image& frame) const {
    DrawList dl;
    ctl_->draw(dl, frame.w, frame.h);
    render(dl, frame);
}

}  // namespace ngb::overlay
