// SPDX-License-Identifier: GPL-3.0-or-later
// Entry point of the game NRO (Makefile: APP=ngb-switch with NGB_GEN_DIR). Built only on the player's machine from
// their own lift; this source holds no game data. M4 (ADR 0023): boots the title from <root>/game/default.xbe and runs
// it until it ends or stops at the first unimplemented kernel service. M6 (ADR 0002): the boot runs on its own thread
// while this thread owns the display (Vulkan on NXVK when built with NGB_VULKAN=1, else the framebuffer), reads the pad
// and runs the settings overlay: Minus+R opens it over the game frame, settings.toml lives next to the NRO, the game gets
// a pause request while the menu is open. Until the renderer delivers frames the "game frame" is the boot status screen.
// Without a display (no backend opens) it falls back to the old console report.
#include <switch.h>

#include <atomic>
#include <cstdio>
#include <string>

#include "boot_runtime.h"
#include "boot_scene.hpp"
#include "display_stack.hpp"
#include "hello_scene.hpp"
#include "ngb/version.h"
#include "pad_backend.hpp"
#include "path_map.hpp"
#include "session.hpp"

namespace {

using namespace ngb;

struct BootJob {
    std::string argv0;
    char status[1024] = {};
    int rc = -1;
    std::atomic<bool> done{false};
};

void boot_thread_main(void* arg) {
    BootJob* j = static_cast<BootJob*>(arg);
    j->rc = ngb_boot_runtime_init(j->argv0.c_str(), j->status, sizeof j->status);
    j->done.store(true, std::memory_order_release);
}

present::OutputMode console_mode() {
    return appletGetOperationMode() == AppletOperationMode_Console ? present::OutputMode::Docked
                                                                    : present::OutputMode::Handheld;
}
settings::OperationMode to_settings(present::OutputMode m) {
    return m == present::OutputMode::Docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld;
}
u64 now_ms() { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

constexpr size_t kBootStack = 8u << 20;   // the guest runs as fibers on this thread; size is a guess (unverified)

// Old behaviour, kept as the fallback when no display backend opens: console text, boot on this thread.
int console_fallback(int argc, char** argv, const char* version) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    std::printf("%s (game build, console fallback)\n\nBooting...\n", version);
    consoleUpdate(NULL);
    char status[1024];
    ngb_boot_runtime_init(argc > 0 ? argv[0] : "", status, sizeof status);
    std::printf("%s\n\nPress + to exit.\n", status);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    char version[64];
    ngb_version_string(version, sizeof version);
    const std::string argv0 = argc > 0 ? argv[0] : "";
    const std::string root = platform::root_from_argv0(argv0.c_str());

    sw::MilestoneLog ml;
    ml.open((root + "/boot-ui.log").c_str());
    auto milestone = [&](const char* n, const std::string& d = std::string()) { ml.emit(n, d); };
    namespace ms = present::milestone;
    milestone(ms::kStart, std::string(version) + " game-build");

    sw::DisplayStack display;
    present::OutputMode mode = console_mode();
    present::Presenter* active = display.open(mode, [&](const char* n, const std::string& d) { milestone(n, d); });
    if (!active) {
        milestone(ms::kFail, "display-open, console fallback");
        ml.close();
        return console_fallback(argc, argv, version);
    }
    present::Presenter& presenter = *active;
    milestone(ms::kDisplayOk, std::string("backend=") + presenter.backend_name());

    BootJob job;
    job.argv0 = argv0;
    Thread boot_thread;
    const bool threaded = R_SUCCEEDED(threadCreate(&boot_thread, boot_thread_main, &job, nullptr, kBootStack, 0x2C, -2)) &&
                          R_SUCCEEDED(threadStart(&boot_thread));
    if (!threaded) {
        milestone(ms::kFail, "boot-thread");
        presenter.close();
        ml.close();
        return console_fallback(argc, argv, version);
    }

    sw::PadBackend pad;
    pad.init();
    overlay::SessionConfig sc;
    sc.settings_path = root + "/settings.toml";
    sc.mode = to_settings(mode);
    sc.surface_w = presenter.extent().w;
    sc.surface_h = presenter.extent().h;
    // The pause gate lives in boot_runtime.cpp; this adapter forwards to it through the C interface.
    struct BootPause final : overlay::IGamePause {
        bool want = false;
        void set_paused(bool p) override { want = p; ngb_boot_pause(p ? 1 : 0); }
        bool paused() const override { return want; }
        bool parked() const override { return ngb_boot_parked() != 0; }
    } pause;
    sc.pause = &pause;
    overlay::Session session(sc);
    session.on_saved = [&](const std::string& p) { milestone(ms::kSettingsSaved, "path=" + p); };
    session.on_apply = [&](const settings::Settings&, const settings::ResolvedGraphics& g) {
        char b[128];
        std::snprintf(b, sizeof b, "mode=%s render=%dx%d output=%dx%d",
                      g.mode == settings::OperationMode::Docked ? "docked" : "handheld", g.render_width, g.render_height,
                      g.output_width, g.output_height);
        milestone(ms::kSettingsApplied, b);   // the renderer consumes this once it exists (follow-up F2)
    };
    {
        char b[256];
        std::snprintf(b, sizeof b, "path=%s ok=%d warnings=%u corrupt_kept=%d", session.path().c_str(),
                      session.load_diag().ok() ? 1 : 0, static_cast<unsigned>(session.load_diag().warnings.size()),
                      session.corrupt_file_kept() ? 1 : 0);
        milestone(ms::kSettingsLoaded, b);
    }

    present::BootInfo bi;
    bi.version = version;
    overlay::DrawList dl;
    bool was_open = false, was_done = false;
    u64 last = now_ms();
    uint64_t prev_game = 0;
    int rc = 0;
    while (appletMainLoop()) {
        const u64 t = now_ms();
        const int dt = static_cast<int>(t - last > 100 ? 100 : t - last);
        last = t;

        const present::OutputMode m = console_mode();
        if (m != presenter.mode()) {
            if (!presenter.set_mode(m)) {
                milestone(ms::kFail, "swapchain-recreate");
                rc = 1;
                break;
            }
            session.set_mode(to_settings(m));
            session.set_surface(presenter.extent().w, presenter.extent().h);
            milestone(ms::kModeChange, std::string("mode=") + present::mode_name(m));
        }

        platform::SwitchPadState ps;
        pad.poll(ps);
        overlay::PadFrame pf;
        pf.buttons = ps.buttons;
        pf.lx = ps.lx;
        pf.ly = ps.ly;
        const overlay::OverlayOutput out = session.update(dt, pf);
        if (session.menu().is_open() != was_open) {
            was_open = session.menu().is_open();
            milestone(was_open ? ms::kOverlayOpen : ms::kOverlayClose, "");
            milestone(ms::kGamePause, std::string("requested=") + (session.pause_requested() ? "1" : "0") +
                                          " parked=" + (ngb_boot_parked() ? "1" : "0") +
                                          " (service point not wired yet, follow-up F1)");
        }
        // Game input is not consumed yet (no renderer or pad bridge in this path); out.game_buttons feeds it later.
        const uint64_t down = out.game_buttons & ~prev_game;
        prev_game = out.game_buttons;
        const bool done = job.done.load(std::memory_order_acquire);
        if (done && !was_done) {
            was_done = true;
            milestone("BOOT_DONE", "rc=" + std::to_string(job.rc));
        }
        if (!session.menu().is_open() && (down & platform::SW_PLUS)) {
            milestone(ms::kExitRequested, "reason=button-plus");
            break;
        }

        bi.running = !done;
        bi.status = done ? job.status : std::string();
        bi.mode = presenter.mode();
        bi.pause_requested = session.pause_requested();
        bi.paused = ngb_boot_parked() != 0;
        bi.frame = presenter.stats().frames;
        dl.clear();
        present::build_boot(dl, presenter.extent(), bi);
        session.draw(dl);
        if (!presenter.present(dl, present::kBootClear)) {
            milestone(ms::kFail, "present");
            rc = 1;
            break;
        }
    }
    ngb_boot_pause(0);   // never leave the guest parked at exit
    presenter.close();
    ngb_boot_runtime_exit();
    milestone(rc == 0 ? ms::kExitOk : ms::kFail, "frames=" + std::to_string(presenter.stats().frames));
    ml.close();
    return rc;   // the boot thread (if still running) dies with the process
}
