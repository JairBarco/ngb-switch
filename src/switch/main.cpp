// SPDX-License-Identifier: GPL-3.0-or-later
// Hello NRO (ROADMAP M1): opens the display through the presenter (src/present, libnx framebuffer backend per ADR 0024),
// clears and draws the hello screen, reads the pad, follows handheld/docked changes (720p/1080p), opens the settings
// overlay on the chord (Minus+R) and exits cleanly to hbmenu on + or after 30 s without input. Contains no game data.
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

#include "fb_backend.hpp"
#include "hello_scene.hpp"
#include "ngb/version.h"
#include "overlay.hpp"
#include "pad_backend.hpp"
#include "presenter.hpp"

namespace {

using namespace ngb;

constexpr int kIdleExitS = 30;
constexpr const char* kLogDir = "sdmc:/switch/ngb-switch/logs";
constexpr const char* kLogPath = "sdmc:/switch/ngb-switch/logs/hello.log";

FILE* g_log = nullptr;

void milestone(const char* name, const std::string& detail = std::string()) {
    const std::string line = present::milestone_line(name, detail);
    fputs(line.c_str(), stdout);
    fflush(stdout);
    svcOutputDebugString(line.c_str(), line.size() - 1);
    if (g_log) {
        fputs(line.c_str(), g_log);
        fflush(g_log);
    }
}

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
    g_log = fopen(kLogPath, "w");

    char version[64];
    ngb_version_string(version, sizeof version);
    milestone(present::milestone::kStart, fmt("%s nxlink=%d sdlog=%d", version, nxlink ? 1 : 0, g_log ? 1 : 0));

    // No Vulkan in the pinned toolchain (ADR 0024): say so instead of pretending. VK_DEVICE_OK appears once NXVK lands.
    const char* gpu_status = "Vulkan: skipped (NXVK not in the pinned toolchain, ADR 0024)";
    milestone(present::milestone::kVkDeviceSkipped, "reason=nxvk-not-in-pinned-toolchain adr=0024");

    sw::FbBackend fb;
    present::Presenter presenter(fb);
    present::OutputMode mode = console_mode();
    int rc = 0;
    if (!presenter.open(mode)) {
        milestone(present::milestone::kFail, fmt("display-open rc=0x%x", fb.last_result()));
        rc = 1;
    } else {
        const present::Extent e = presenter.extent();
        milestone(present::milestone::kDisplayOk,
                  fmt("backend=%s mode=%s %dx%d", presenter.backend_name(), present::mode_name(mode), e.w, e.h));
    }

    sw::PadBackend pad;
    pad.init();
    overlay::OverlayController ctl(settings::Settings{}, to_settings(mode));
    ctl.set_surface(presenter.extent().w, presenter.extent().h);

    present::HelloInfo info;
    info.version = version;
    info.backend = presenter.backend_name();
    info.gpu_status = gpu_status;
    overlay::DrawList dl;

    bool button_logged = false, clear_logged = false;
    const char* exit_reason = "applet";
    u64 last = now_ms(), last_input = last;
    uint64_t prev_game = 0;

    while (rc == 0 && appletMainLoop()) {
        const u64 t = now_ms();
        const int dt = static_cast<int>(t - last > 100 ? 100 : t - last);
        last = t;

        // Dock / undock: recreate the swapchain at the new size and tell the menu.
        const present::OutputMode m = console_mode();
        if (m != presenter.mode()) {
            if (!presenter.set_mode(m)) {
                milestone(present::milestone::kFail, fmt("swapchain-recreate rc=0x%x", fb.last_result()));
                rc = 1;
                break;
            }
            const present::Extent e = presenter.extent();
            ctl.menu.set_console_mode(to_settings(m));
            ctl.set_surface(e.w, e.h);
            milestone(present::milestone::kModeChange, fmt("mode=%s %dx%d", present::mode_name(m), e.w, e.h));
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
        const overlay::OverlayOutput out = ctl.update(dt, pf);
        if (ps.buttons) last_input = t;
        const uint64_t down = out.game_buttons & ~prev_game;
        prev_game = out.game_buttons;
        if (!ctl.menu.is_open() && (down & platform::SW_PLUS)) {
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
        ctl.draw(dl);
        if (!presenter.present(dl, present::kHelloClear)) {
            milestone(present::milestone::kFail, fmt("present frame=%llu", static_cast<unsigned long long>(info.frame)));
            rc = 1;
            break;
        }
        if (!clear_logged) {
            const present::Extent e = presenter.extent();
            milestone(present::milestone::kClearOk, fmt("%dx%d frame=1", e.w, e.h));
            clear_logged = true;
        }
    }

    const present::PresentStats st = presenter.stats();
    presenter.close();
    milestone(rc == 0 ? present::milestone::kExitOk : present::milestone::kFail,
              fmt("reason=%s frames=%llu recreations=%llu submit_failures=%llu", exit_reason,
                  static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.recreations),
                  static_cast<unsigned long long>(st.submit_failures)));
    if (g_log) fclose(g_log);
    if (nxlink) socketExit();
    return rc;
}
