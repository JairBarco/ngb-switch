// SPDX-License-Identifier: GPL-3.0-or-later
#include "session.hpp"

#include <cstdio>
#include <memory>

namespace ngb::overlay {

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
        return oc_->select(p, mode_ == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld, err);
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
}

void Session::clocks_to_stock() {
    if (!oc_) return;
    oc_->on_suspend();
    ctl_->menu.overclock_released();
}

void Session::sync_pause(bool want) {
    if (want == pause_state_) return;
    pause_state_ = want;
    if (pause_) pause_->set_paused(want);
}

OverlayOutput Session::update(int dt_ms, const PadFrame& in) {
    OverlayOutput out = ctl_->update(dt_ms, in);
    // The controller can drop to Off by itself (a dock-change re-apply the console refused): the menu follows.
    if (oc_ && oc_->active() == ngb::settings::OverclockProfile::Off) ctl_->menu.overclock_released();
    sync_pause(out.want_pause);
    return out;
}

void Session::set_mode(OperationMode m) {
    if (m == mode_) return;
    mode_ = m;
    ctl_->menu.set_console_mode(m);
    if (oc_) oc_->on_mode_change(m == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld);
    if (on_apply) on_apply(applied(), resolved());
}

void Session::compose(Image& frame) const {
    DrawList dl;
    ctl_->draw(dl, frame.w, frame.h);
    render(dl, frame);
}

}  // namespace ngb::overlay
