// SPDX-License-Identifier: GPL-3.0-or-later
// Hello NRO (ROADMAP M1): opens the display through the presenter (src/present). Built with NXVK (make NGB_VULKAN=1 in
// the docker/ toolchain image) it opens a Vulkan device and swapchain on NXVK (src/switch/present_vk, ADR 0024) and
// falls back to the libnx framebuffer backend if that fails; the plain build uses the framebuffer backend. It clears
// the screen (a GPU clear on Vulkan), draws the hello screen, reads the pad, follows handheld/docked changes (720p/1080p), opens the settings
// overlay on the chord (Minus+R; settings.toml on the SD card, ADR 0002, M6) and exits cleanly to hbmenu on + or after 30 s without input. Contains no game data.
//
// Milestones ("NGB_HELLO <NAME> ...", docs/architecture/PRESENTER.md section 5) go to three sinks: stdout (nxlink when
// launched with nxlink -s), svcOutputDebugString (emulator logs) and sdmc:/switch/ngb-switch/logs/hello.log.
#include <netinet/in.h>
#include <switch.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <string>

#include "clock_backend.hpp"
#include "clock_crash_guard.hpp"
#include "display_stack.hpp"
#include "hello_scene.hpp"
#include "ngb/version.h"
#include "pad_backend.hpp"
#include "presenter.hpp"
#include "session.hpp"

NGB_CLOCK_CRASH_GUARD()  // crash path: stock clocks back if the opt-in overclock was on

namespace {

using namespace ngb;

constexpr int kIdleExitS = 30;
constexpr const char* kLogDir = "sdmc:/switch/ngb-switch/logs";
constexpr const char* kLogPath = "sdmc:/switch/ngb-switch/logs/hello.log";
constexpr const char* kSettingsPath = "sdmc:/switch/ngb-switch/settings.toml";

sw::MilestoneLog g_ml;

void milestone(const char* name, const std::string& detail = std::string()) { g_ml.emit(name, detail); }

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

present::OutputMode console_mode() {
    return appletGetOperationMode() == AppletOperationMode_Console ? present::OutputMode::Docked
                                                                    : present::OutputMode::Handheld;
}

settings::OperationMode to_settings(present::OutputMode m) {
    return m == present::OutputMode::Docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld;
}

u64 now_ms() { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    // nxlink only when launched through it (the loader sets the host address); otherwise stdout goes nowhere.
    bool nxlink = false;
    if (__nxlink_host.s_addr != 0 && R_SUCCEEDED(socketInitializeDefault())) nxlink = nxlinkStdio() >= 0;
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/ngb-switch", 0777);
    mkdir(kLogDir, 0777);
    g_ml.open(kLogPath);

    char version[64];
    ngb_version_string(version, sizeof version);
    milestone(present::milestone::kStart, fmt("%s nxlink=%d sdlog=%d", version, nxlink ? 1 : 0, g_ml.has_file() ? 1 : 0));

    // Backend choice (ADR 0024): Vulkan on NXVK when the build has it, else (or when the device refuses) the framebuffer.
    sw::DisplayStack display;
    present::OutputMode mode = console_mode();
    present::Presenter* active =
        display.open(mode, [](const char* name, const std::string& detail) { milestone(name, detail); });
    auto backend_rc = [&]() -> int { return display.backend_rc(); };
    int rc = 0;
    const char* exit_reason = "applet";
    present::PresentStats st;
    if (!active) {
        milestone(present::milestone::kFail, fmt("display-open rc=0x%x", backend_rc()));
        rc = 1;
    } else {
        present::Presenter& presenter = *active;
        const present::Extent e = presenter.extent();
        milestone(present::milestone::kDisplayOk,
                  fmt("backend=%s mode=%s %dx%d", presenter.backend_name(), present::mode_name(mode), e.w, e.h));
        // First frame: only the clear colour. On Vulkan it is vkCmdClearColorImage on the swapchain image; on the
        // framebuffer it is a composed cleared frame.
        if (presenter.clear(present::kHelloClear)) {
            milestone(present::milestone::kClearOk,
                      fmt("%dx%d frame=1 path=%s", e.w, e.h, presenter.stats().gpu_clears ? "gpu-clear" : "cpu-compose"));
        } else {
            milestone(present::milestone::kFail, fmt("clear rc=%d", backend_rc()));
            rc = 1;
        }

        sw::PadBackend pad;
        pad.init();

        // Settings overlay (M6): settings.toml from the SD card (a corrupt file is kept as .bad and defaults are used),
        // saved from the menu's Save page, the profile in use follows handheld/docked. The hello NRO has no game to
        // pause; the pause hook is exercised by the game NRO (src/switch/boot).
        overlay::RecordingPause pause_stub;
        overlay::SessionConfig sc;
        sc.build_id = version;
        sc.settings_path = kSettingsPath;
        sc.mode = to_settings(mode);
        sc.pause = &pause_stub;
        sw::LibnxClockBackend clocks;   // opt-in overclock (ADR2-Q6): nothing is changed until the user picks a profile in the menu
        sc.clock_backend = clocks.ok() ? &clocks : nullptr;
        sc.surface_w = e.w;
        sc.surface_h = e.h;
        overlay::Session session(sc);
        sw::ClockFocusGuard clock_guard;  // sleep / HOME / exit request: stock clocks
        session.on_apply = [](const settings::Settings&, const settings::ResolvedGraphics& g) {
            milestone(present::milestone::kSettingsApplied,
                      fmt("mode=%s render=%dx%d output=%dx%d", g.mode == settings::OperationMode::Docked ? "docked" : "handheld",
                          g.render_width, g.render_height, g.output_width, g.output_height));
        };
        session.on_saved = [](const std::string& path) { milestone(present::milestone::kSettingsSaved, "path=" + path); };
        milestone(present::milestone::kSettingsLoaded,
                  fmt("path=%s ok=%d warnings=%u corrupt_kept=%d", kSettingsPath, session.load_diag().ok() ? 1 : 0,
                      static_cast<unsigned>(session.load_diag().warnings.size()), session.corrupt_file_kept() ? 1 : 0));

        present::HelloInfo info;
        info.version = version;
        info.backend = presenter.backend_name();
        info.gpu_status = display.gpu_status();
        overlay::DrawList dl;

        bool button_logged = false, was_open = false;
        u64 last = now_ms(), last_input = last;
        uint64_t prev_game = 0;

        while (rc == 0 && appletMainLoop()) {
            const u64 t = now_ms();
            const int dt = static_cast<int>(t - last > 100 ? 100 : t - last);
            last = t;

            // Dock / undock: recreate the swapchain at the new size; the other profile becomes the one in use.
            const present::OutputMode m = console_mode();
            if (m != presenter.mode()) {
                if (!presenter.set_mode(m)) {
                    milestone(present::milestone::kFail, fmt("swapchain-recreate rc=%d", backend_rc()));
                    rc = 1;
                    break;
                }
                const present::Extent ne = presenter.extent();
                session.set_mode(to_settings(m));
                session.set_surface(ne.w, ne.h);
                milestone(present::milestone::kModeChange, fmt("mode=%s %dx%d", present::mode_name(m), ne.w, ne.h));
            }

            platform::SwitchPadState ps;
            pad.poll(ps);
            if (!button_logged) {
                milestone(present::milestone::kButtonRead,
                          fmt("buttons=0x%08llx connected=%d style=0x%x", static_cast<unsigned long long>(ps.buttons),
                              pad.connected() ? 1 : 0, pad.style_set()));
                button_logged = true;
            }
            overlay::PadFrame pf;
            pf.buttons = ps.buttons;
            pf.lx = ps.lx;
            pf.ly = ps.ly;
            const overlay::OverlayOutput out = session.update(dt, pf);
            if (session.menu().is_open() != was_open) {
                was_open = session.menu().is_open();
                milestone(was_open ? present::milestone::kOverlayOpen : present::milestone::kOverlayClose,
                          fmt("pause_requested=%d", session.pause_requested() ? 1 : 0));
            }
            if (ps.buttons) last_input = t;
            const uint64_t down = out.game_buttons & ~prev_game;
            prev_game = out.game_buttons;
            if (!session.menu().is_open() && (down & platform::SW_PLUS)) {
                exit_reason = "button-plus";
                milestone(present::milestone::kExitRequested, "reason=button-plus");
                break;
            }
            const u64 idle_s = (t - last_input) / 1000;
            if (idle_s >= static_cast<u64>(kIdleExitS)) {
                exit_reason = "idle-timeout";
                milestone(present::milestone::kExitRequested, fmt("reason=idle-timeout after=%ds", kIdleExitS));
                break;
            }

            info.mode = presenter.mode();
            info.frame = presenter.stats().frames;
            info.buttons = ps.buttons;
            info.idle_exit_s = kIdleExitS - static_cast<int>(idle_s);
            dl.clear();
            present::build_hello(dl, presenter.extent(), info);
            session.draw(dl);
            if (!presenter.present(dl, present::kHelloClear)) {
                milestone(present::milestone::kFail, fmt("present frame=%llu", static_cast<unsigned long long>(info.frame)));
                rc = 1;
                break;
            }
        }
        st = presenter.stats();
        presenter.close();
    }

    milestone(rc == 0 ? present::milestone::kExitOk : present::milestone::kFail,
              fmt("reason=%s frames=%llu recreations=%llu submit_failures=%llu", exit_reason,
                  static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.recreations),
                  static_cast<unsigned long long>(st.submit_failures)));
    g_ml.close();
    if (nxlink) socketExit();
    return rc;
}
