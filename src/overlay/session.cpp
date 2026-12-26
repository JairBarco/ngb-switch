// SPDX-License-Identifier: GPL-3.0-or-later
#include "session.hpp"

#include <cstdio>
#include <memory>

#include "../platform/input_map.hpp"

namespace ngb::overlay {

static constexpr std::uint64_t kSkipChord = ngb::platform::SW_L | ngb::platform::SW_R | ngb::platform::SW_MINUS;

namespace {
// The marker of the session registered last, for the crash path (no allocation there): a crash appends kCrashNote to it, so the
// next launch can tell a crash from a process that was simply ended (HOME close while suspended, power off), which leaves the
// marker as it was written.
char g_marker_path[1024];
constexpr const char* kCrashNote = "crash";
void note_crash_in_marker() {
    if (g_marker_path[0] == 0) return;
    std::FILE* f = std::fopen(g_marker_path, "rb");
    if (!f) return;   // no profile active: the crash does not count towards the overclock crash loop
    std::fclose(f);
    if ((f = std::fopen(g_marker_path, "ab"))) { std::fputs(kCrashNote, f); std::fputs("\n", f); std::fclose(f); }
}
}  // namespace

bool overclock_marker_says_crash(const std::string& marker_text) { return marker_text.find(kCrashNote) != std::string::npos; }

Session::Session(const SessionConfig& cfg) : allow_exit_(cfg.allow_exit), sw_(cfg.surface_w), sh_(cfg.surface_h), path_(cfg.settings_path), mode_(cfg.mode), pause_(cfg.pause) {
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
    boot_path_ = path_ + ".boot-active";
    boot_crash_path_ = path_ + ".boot-crashes";
    {
        // Crash loop before the game appears (founder-proof against a setting the console cannot take, e.g. MSAA x4 at a high
        // render scale): the marker lives from here until the first game frame or a clean exit. Two launches in a row that
        // left it behind put the graphics profiles back to the defaults (the file is kept as .crashed) and say so.
        if (std::FILE* f = std::fopen(boot_crash_path_.c_str(), "rb")) {
            if (std::fscanf(f, "%d", &boot_crashes_) != 1 || boot_crashes_ < 0) boot_crashes_ = 0;
            std::fclose(f);
        }
        bool crashed_now = false;   // the marker of the previous launch is still there: it never exited, cleanly or by plan
        if (std::FILE* f = std::fopen(boot_path_.c_str(), "rb")) {
            std::fclose(f);
            crashed_now = true;
            ++boot_crashes_;
            if (std::FILE* c = std::fopen(boot_crash_path_.c_str(), "wb")) { std::fprintf(c, "%d\n", boot_crashes_); std::fclose(c); }
        }
        if (std::FILE* f = std::fopen(boot_path_.c_str(), "wb")) { std::fputs("starting\n", f); std::fclose(f); boot_marker_on_ = true; }
        if (crashed_now && boot_crashes_ >= 2 && lr.diag.ok()) {
            const ngb::settings::Settings d;
            ngb::settings::Settings safe = lr.settings;
            safe.docked = d.docked;
            safe.handheld = d.handheld;
            safe.overclock = d.overclock;
            if (ngb::settings::to_toml(safe) != ngb::settings::to_toml(lr.settings)) {
                // Keep the user's file: copy it aside, then write the safe one.
                const std::string crashed = path_ + ".crashed";
                if (std::FILE* in = std::fopen(path_.c_str(), "rb")) {
                    if (std::FILE* out = std::fopen(crashed.c_str(), "wb")) {
                        char buf[4096];
                        size_t n;
                        while ((n = std::fread(buf, 1, sizeof buf, in)) > 0) std::fwrite(buf, 1, n, out);
                        std::fclose(out);
                    }
                    std::fclose(in);
                }
                lr.settings = safe;
                std::string err;
                if (!ngb::settings::save_to_file(path_, lr.settings, &err)) diag_.warnings.push_back("could not save the safe graphics settings: " + err);
                safe_boot_ = true;
            }
        }
    }
    marker_path_ = path_ + ".oc-active";
    crash_path_ = path_ + ".oc-crash-count";
    // rc11 console (founder 2026-12-23: Boosted and Max always "Overclock failed", only Mild works): up to rc11 the counter
    // (<settings>.oc-crashes) also counted every launch closed from HOME with a profile active, which is how players end a
    // session, so it reached 2 and stayed there. That file is dropped; the new one counts crashes only.
    std::remove((path_ + ".oc-crashes").c_str());
    if (std::FILE* f = std::fopen(crash_path_.c_str(), "rb")) {
        if (std::fscanf(f, "%d", &oc_crashes_) != 1 || oc_crashes_ < 0) oc_crashes_ = 0;
        std::fclose(f);
    }
    if (std::FILE* f = std::fopen(marker_path_.c_str(), "rb")) {
        char text[256] = {0};
        const std::size_t n = std::fread(text, 1, sizeof text - 1, f);
        text[n] = 0;
        std::fclose(f);
        // Crash-loop counter (OC-3): sessions that crashed with a profile active, kept until a clean exit with a profile. A
        // marker without the crash note is a process that was ended from outside (HOME close, power off): not counted.
        oc_marker_crash_ = overclock_marker_says_crash(text);
        if (oc_marker_crash_) {
            ++oc_crashes_;
            if (std::FILE* c = std::fopen(crash_path_.c_str(), "wb")) { std::fprintf(c, "%d\n", oc_crashes_); std::fclose(c); }
        }
        // The previous session ended with a profile still active (crash, kill, power loss). Safe mode: a remembered profile is
        // forgotten (file rewritten with remember = false) so the next launches are stock until the user chooses again.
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
        oc_->probe_ext_manager();   // sys-clk: named in OC_BOOT / OC_SAMPLE even with the overclock off
        std::snprintf(g_marker_path, sizeof g_marker_path, "%s", marker_path_.c_str());
        ngb::platform::overclock_set_crash_note(&note_crash_in_marker);
    }
    ctl_ = std::make_unique<OverlayController>(lr.settings, mode_, cfg.system_lang);
    ctl_->menu.caps = cfg.caps;
    ctl_->menu.set_build_id(cfg.build_id);
    ctl_->menu.set_diagnostics(diag_);
    if (safe_boot_) ctl_->menu.notice(Str::NoticeSafeBoot);
    else if (cfg.renderer_fell_back) ctl_->menu.notice(Str::NoticeRendererFallback);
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
        if (crash_loop() && p >= ngb::settings::OverclockProfile::Boosted) {
            // Short: the footer has one line next to the build id (it wraps to two at most). The detail goes to the log.
            if (err) *err = "Mild only after " + std::to_string(oc_crashes_) + " crashes";
            if (on_overclock_event)
                on_overclock_event(std::string("OC_FAIL profile=") + ngb::settings::to_string(p) + " reason=crash_loop crashes=" + std::to_string(oc_crashes_) +
                                   " detail=\"" + std::to_string(oc_crashes_) + " sessions in a row crashed with a profile active; Mild only until a clean exit with a profile\"");
            return false;
        }
        const bool ok = oc_->select(p, mode_ == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld, err);
        sync_marker();
        refresh_oc_status(ok ? "OC_APPLY" : "OC_FAIL");
        for (const std::string& e : oc_->drain_events()) if (on_overclock_event) on_overclock_event(e);   // OC_PLAN / OC_CLAMP
        return ok;
    };
    if (allow_exit_) ctl_->menu.hooks.exit_request = [this] { quit_.request_menu_exit(); };
    if (allow_exit_ && cfg.restart) ctl_->menu.hooks.restart_request = [this, restart = cfg.restart] {
        const bool chained = restart();
        quit_.request_menu_exit();
        return chained;
    };
    ctl_->menu.hooks.save = [this](const Settings& s, std::string* err) {
        const bool ok = ngb::settings::save_to_file(path_, s, err);
        if (ok && on_saved) on_saved(path_);
        return ok;
    };
}

void Session::game_frame_seen() {
    if (boot_marker_on_) {
        std::remove(boot_path_.c_str());
        boot_marker_on_ = false;
    }
    if (boot_crashes_ > 0) {
        boot_crashes_ = 0;
        std::remove(boot_crash_path_.c_str());
    }
}

void Session::mark_clean_exit() {
    // Any exit that went through the front end's own exit path (user quit, HOME close, the first-boot setup restart, a failed
    // present) is not a crash and breaks the run of consecutive crashes.
    if (boot_marker_on_) std::remove(boot_path_.c_str());
    boot_marker_on_ = false;
    if (boot_crashes_ > 0) std::remove(boot_crash_path_.c_str());
    boot_crashes_ = 0;
}

Session::~Session() {
    mark_clean_exit();
    if (oc_) {
        oc_->on_exit("session-end");   // normally a no-op: the front end's exit path ran clocks_to_stock("exit", true) already
        oc_->drain_events();           // the log sinks may be closed by now
        ngb::platform::overclock_set_emergency(nullptr);
        ngb::platform::overclock_set_crash_note(nullptr);
        g_marker_path[0] = 0;
    }
    sync_marker();
    if (oc_was_active_ && oc_crashes_ > 0) std::remove(crash_path_.c_str());   // a clean exit after using a profile ends the crash loop
}

// The marker exists exactly while a profile is applied and the restore has not happened. Writing it before the clocks move
// would be safer against a crash in between, but a failed apply then needs the removal; the controller restores on failure.
void Session::sync_marker() {
    const bool want = oc_ && oc_->changed();
    if (want) oc_was_active_ = true;
    if (want == marker_on_) return;
    if (want) {
        if (std::FILE* f = std::fopen(marker_path_.c_str(), "wb")) { std::fputs("overclock active\n", f); std::fclose(f); }
    } else {
        std::remove(marker_path_.c_str());
    }
    marker_on_ = want;
}

// Pushes the controller's read-back to the Info page and the log. `event` names the log line (null = Info page only).
// rc11b console: sys-clk holds the GPU at 614.4 MHz in handheld on battery and undoes every higher rate within its poll. Once per
// profile choice, say so on screen (the notice strip, menu open or not) and in the log, instead of a silent fight.
void Session::note_ext_cap() {
    if (!oc_) return;
    const ngb::platform::OverclockStatus st = oc_->status();
    const std::uint32_t cap = st.ext_cap_gpu();
    if (cap == 0 || ext_cap_noted_ == st.profile) return;
    ext_cap_noted_ = st.profile;
    ctl_->menu.notice(Str::NoticeOcExtCap, std::to_string((cap + 500000u) / 1000000u));
    if (on_overclock_event)
        on_overclock_event(std::string("OC_EXTCAP manager=") + st.ext_name + " api=" + std::to_string(st.ext_api) + " profile=" + ngb::settings::to_string(st.profile) +
                           " target_gpu_mhz=" + std::to_string((st.target_gpu + 500000u) / 1000000u) + " held_gpu_mhz=" + std::to_string((cap + 500000u) / 1000000u) +
                           " handheld=" + (st.handheld ? "1" : "0") + " charging=" + (st.charging ? "1" : "0") + " reason=\"" +
                           ngb::platform::overclock_ext_cap_text(st.ext_name, cap, st.handheld, st.charging) + "\"");
}

void Session::refresh_oc_status(const char* event) {
    if (!oc_) return;
    const ngb::platform::OverclockStatus st = oc_->status();
    ctl_->menu.set_overclock_status(ngb::platform::overclock_status_text(st));
    ctl_->menu.set_ext_clocks(st.ext_name, ngb::platform::overclock_ext_hold_text(st));
    if (!event || !on_overclock_event) return;
    auto mhz = [](std::uint32_t hz) { return std::to_string((hz + 500000u) / 1000000u); };
    on_overclock_event(std::string(event) + " profile=" + ngb::settings::to_string(st.profile) + " mode=" + (mode_ == OperationMode::Docked ? "docked" : "handheld") +
                       " stock_cpu_mhz=" + mhz(st.stock_cpu) + " stock_gpu_mhz=" + mhz(st.stock_gpu) + " target_cpu_mhz=" + mhz(st.target_cpu) +
                       " target_gpu_mhz=" + mhz(st.target_gpu) + " effective_cpu_mhz=" + mhz(st.eff_cpu) + " effective_gpu_mhz=" + mhz(st.eff_gpu) +
                       " reasserts=" + std::to_string(st.reasserts) + (st.error.empty() ? std::string() : " error=" + st.error) +
                       (st.note.empty() ? std::string() : " note=\"" + st.note + "\""));
}

void Session::apply_remembered_overclock() {
    if (boot_done_) return;
    boot_done_ = true;
    const ngb::settings::Overclock& o = ctl_->menu.working().overclock;
    if (safe_mode_) { ctl_->menu.notice(Str::NoticeOcSafeMode); return; }
    if (!o.remember || o.profile == ngb::settings::OverclockProfile::Off) return;
    const std::string name = tr(ctl_->menu.lang(), o.profile == ngb::settings::OverclockProfile::Mild ? Str::OcMild : o.profile == ngb::settings::OverclockProfile::Boosted ? Str::OcBoosted : Str::OcHigh);
    if (boot_skip_) { ctl_->menu.notice(Str::NoticeOcSkipped, name); return; }
    if (!oc_) return;   // a build without clock access: the profile stays remembered, nothing to apply
    const ngb::settings::OverclockProfile p = o.profile;
    ctl_->menu.set_value(Field::Overclock, static_cast<int>(p));
    if (ctl_->menu.overclock_active() == p) ctl_->menu.notice(Str::NoticeOcRemembered, name);   // else the failure status shows
}

void Session::clocks_to_stock(const char* where, bool full) {
    if (!oc_) return;
    if (full) oc_->on_exit(where);
    else oc_->on_suspend(where);
    for (const std::string& e : oc_->drain_events()) if (on_overclock_event) on_overclock_event(e);   // OC_RESTORE
    ctl_->menu.overclock_released();
    ctl_->menu.set_overclock_status(ngb::platform::overclock_status_text(oc_->status()));
    ctl_->menu.set_ext_clocks(oc_->status().ext_name, ngb::platform::overclock_ext_hold_text(oc_->status()));
    sync_marker();
}

void Session::sync_pause(bool want) {
    if (want == pause_state_) return;
    pause_state_ = want;
    if (pause_) pause_->set_paused(want);
}

OverlayOutput Session::update(int dt_ms, const PadFrame& in) {
    if (!boot_done_ && (in.buttons & kSkipChord) == kSkipChord) boot_skip_ = true;   // held at boot: skip once
    PadFrame frame = in;
    if (cheat_kill_armed_ && (in.buttons & ngb::platform::kCheatKillChord) == ngb::platform::kCheatKillChord) {
        frame.buttons &= ~ngb::platform::kCheatKillChord;   // neither the game nor the menu chord sees it (a subset chord cannot open the menu)
        cheat_kill_ms_ += dt_ms < 0 ? 0 : dt_ms;
        if (cheat_kill_ms_ >= ngb::platform::kCheatKillHoldMs) {
            cheat_kill_pending_ = true;
            cheat_kill_ms_ = 0;
        }
    } else {
        cheat_kill_ms_ = 0;
    }
    OverlayOutput out = ctl_->update(dt_ms, frame);
    if (allow_exit_) quit_.update(in.buttons, dt_ms, boot_ctx_);
    // The controller can drop to Off by itself (a dock-change re-apply the console refused): the menu follows.
    if (oc_ && oc_->active() != ngb::settings::OverclockProfile::Off) {
        oc_->advance(dt_ms < 0 ? 0 : static_cast<std::uint32_t>(dt_ms));
        if (oc_->verify_due()) {
            const bool again = oc_->verify(mode_ == OperationMode::Docked ? ngb::platform::OpMode::Docked : ngb::platform::OpMode::Handheld);
            refresh_oc_status(again ? "OC_REASSERT" : nullptr);
            note_ext_cap();
            if (on_overclock_event) for (const std::string& e : oc_->drain_events()) on_overclock_event(e);   // OC_REVERT ...
            else oc_->drain_events();
        }
    }
    if (oc_ && oc_->active() == ngb::settings::OverclockProfile::Off) {
        if (ctl_->menu.overclock_active() != ngb::settings::OverclockProfile::Off) refresh_oc_status("OC_FAIL");   // dropped by itself
        ctl_->menu.overclock_released();
        ext_cap_noted_ = ngb::settings::OverclockProfile::Off;   // a later choice announces the cap again
    }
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
    if (oc_ && oc_->active() != ngb::settings::OverclockProfile::Off) refresh_oc_status("OC_MODE");
    if (on_apply) on_apply(applied(), resolved());
}

// The countdown for the two holds: a strip at the top centre, over everything else.
void Session::draw_quit(DrawList& dl, int w, int h) const {
    const ngb::platform::QuitCountdown q = quit_.countdown();
    if (!q.show) return;
    const Lang L = ctl_->menu.lang();
    const std::string t = tr_fmt(L, q.boot_abort ? Str::BootAbort : Str::QuitCombo, {std::to_string(q.seconds)});
    const int S = h >= 1000 ? 3 : 2;
    const int pad = 4 * S;
    const int bw = text_width(t, S) + 2 * pad, bh = kGlyphH * S + 2 * pad;
    const int x = (w - bw) / 2, y = 12 * S;
    dl.rect(x, y, bw, bh, ctl_->menu.high_contrast() ? rgba(0, 0, 0, 255) : rgba(10, 12, 18, 235));
    dl.text(x + pad, y + pad, S, rgba(255, 220, 120), t);
}

void Session::compose(Image& frame) const {
    DrawList dl;
    ctl_->draw(dl, frame.w, frame.h);
    draw_quit(dl, frame.w, frame.h);
    if (cheat_badge_) {   // yellow text on a dark plate, plain text so high contrast reads it too
        const int S = frame.h >= 600 ? 2 : 1;
        const std::string t = "CHEAT ON";
        const int w = text_width(t, S) + 8 * S, h = text_height(S) + 4 * S;
        const int x = frame.w - w - 8 * S, y = 8 * S;
        dl.rect(x, y, w, h, rgba(0, 0, 0, 200));
        dl.text(x + 4 * S, y + 2 * S, S, rgba(255, 210, 0), t);
    }
    render(dl, frame);
}

}  // namespace ngb::overlay
