// SPDX-License-Identifier: GPL-3.0-or-later
// Entry point of the game NRO (Makefile: APP=ngb-switch with NGB_GEN_DIR). Built only on the player's machine from
// their own lift; this source holds no game data. M4 (ADR 0023): boots the title from <root>/game/default.xbe on its
// own thread. This thread owns the display and is the product's main loop:
//   - presenter (ADR 0024): Vulkan on NXVK when built with NGB_VULKAN=1, the libnx framebuffer otherwise or when the
//     device refuses;
//   - renderer (ADR 0025 first slice): NV2A methods -> PGRAPH tap -> Kelvin -> VkNvRenderer on the presenter's device
//     (Vulkan builds with compiled shaders) or the CPU reference renderer; each flip is presented with the overlay on
//     top. Until the first flip the boot status screen stands in for the game frame;
//   - settings overlay (M6): Minus+R, settings.toml next to the NRO; an open menu parks the guest at the scheduler's
//     service tick (PauseGate, follow-up F1);
//   - input (F5): the pad after the overlay goes to the Xbox gamepad bridge (platform/xbox_pad_bridge.hpp) the USB/XID
//     model reads; its rumble comes back to the pad;
//   - save paths: E:\ and T:\ folders on the SD card before the boot (PLATFORM_CODE.md section 4);
//   - first boot on a fresh root: the title quick-reboots into itself once its cache partition is set up; the NRO
//     asks the homebrew loader to start it again (relaunch.hpp, at most 3 times) and exits.
// Without a display (no backend opens) it falls back to the console report.
#include <switch.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <memory>
#include <algorithm>
#include <string>
#include <malloc.h>

#include "boot_runtime.h"
#include "boot_scene.hpp"
#include "display_stack.hpp"
#include "game_frames.hpp"
#include "apu_audio.hpp"
#include "audio_sink.hpp"
#include "audout_sink.hpp"
#include "nv_renderer.hpp"
#include "hello_scene.hpp"
#include "mem_budget.hpp"
#include "ngb/version.h"
#include "pad_backend.hpp"
#include "path_map.hpp"
#include "relaunch.hpp"
#include "session.hpp"
#include "settings_bridge.hpp"
#include "thread_cores.hpp"
#include "xbox_pad_bridge.hpp"
#if NGB_HAVE_PGRAPH_VK
#include "vk_compositor.hpp"
#include "vk_renderer.hpp"
#endif

namespace {

using namespace ngb;

// R-05: one core per busy thread (src/platform/thread_cores.hpp). Chosen once at start, before the threads exist.
platform::CorePlan g_cores;

platform::CorePlan choose_cores() {
    platform::CoreRequest want;
    platform::parse_core_spec(NGB_CORES_DEFAULT, &want);   // a bad compile-time string keeps the 0,1,2 default
    u64 avail = 0;
    if (R_FAILED(svcGetInfo(&avail, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) avail = 0;   // unknown: do not pin
    return platform::plan_cores(avail, want);
}

// Pins the calling thread to its role's core (a no-op when the role is unpinned). Returns the libnx result.
Result pin_current_thread(platform::ThreadRole r) {
    if (g_cores.ideal(r) < 0) return 0;
    return svcSetThreadCoreMask(CUR_THREAD_HANDLE, g_cores.ideal(r), (u32)g_cores.affinity(r));
}

// Audio (ADR 0027): the APU voice mixer on its own thread, on the presenter's core at priority 0x2B
// (platform::audio_core, kAudioThreadPriority); audout drains the ring the thread fills (3 x 1024 frames).
struct GameAudio {
    platform::AudioRing ring{4800};
    sw::AudoutSink out;
    platform::RingSink sink{ring, 100, [this] { out.poll(); }};
    std::unique_ptr<dev::ApuAudio> engine;
    bool start(std::string* how) {
        if (!out.init(&ring)) {
            char b[64];
            std::snprintf(b, sizeof b, "audout init failed rc=0x%x, no sound", (unsigned)out.last_error());
            *how = b;
            out.shutdown();
            return false;
        }
        dev::ApuAudio::Options o;
        o.timeline_seconds = 0;
        o.on_thread_start = [] {
            const int core = platform::audio_core(g_cores);
            if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
            svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kAudioThreadPriority);
        };
        engine.reset(new dev::ApuAudio(&sink, o));
        dev::set_apu_voice_tap(engine.get());
        engine->start();
        *how = "audout 48000 Hz stereo, core " + std::to_string(platform::audio_core(g_cores)) + " priority 0x2b";
        return true;
    }
    std::string summary() const {
        if (!engine) return "off";
        const auto st = engine->stats();
        char b[256];
        std::snprintf(b, sizeof b, "vp_frames=%llu dropped=%llu out_frames=%llu nonsilent=%llu mix_us_per_block=%.1f "
                      "ring_underruns=%llu sink_dropped=%llu", (unsigned long long)st.frames_in,
                      (unsigned long long)st.frames_dropped, (unsigned long long)st.out_frames,
                      (unsigned long long)st.nonsilent_frames, st.blocks ? st.mix_ns / 1e3 / st.blocks : 0.0,
                      (unsigned long long)ring.underrun_events(), (unsigned long long)sink.dropped());
        return b;
    }
    void stop() {
        if (!engine) return;
        engine->stop();
        dev::set_apu_voice_tap(nullptr);
        out.shutdown();
    }
};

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
// The language the game boots in: [general] game_language from settings.toml, or for "auto" the Switch system language
// (setGetSystemLanguage + setMakeLanguage), mapped to the nearest Xbox language. Falls back to English.
unsigned game_xbox_language(const std::string& root, std::string* how) {
    const settings::LoadResult lr = settings::load_from_file(root + "/settings.toml");
    int sw_lang = -1;
    if (R_SUCCEEDED(setInitialize())) {
        u64 code = 0;
        SetLanguage l = SetLanguage_ENUS;
        if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &l))) sw_lang = static_cast<int>(l);
        setExit();
    }
    const settings::GameLanguage gl = settings::resolve_game_language(lr.settings.general, sw_lang, "");
    if (how) *how = std::string(to_string(lr.settings.general.game_language)) + " -> " + to_string(gl);
    return static_cast<unsigned>(gl);
}
u64 now_ms() { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

constexpr size_t kBootStack = 8u << 20;   // the guest runs as fibers on this thread; size is a guess (unverified)

// Same-title relaunch (relaunch.hpp): asks the homebrew loader to start this NRO again after it exits. False when the
// loader cannot chain (no next-load support) or the path cannot be passed; the run's status stays on screen then.
bool set_next_load_self(const std::string& nro, int count) {
    if (!envHasNextLoad()) return false;
    const std::string args = boot::next_load_argv(nro, count);
    return !args.empty() && R_SUCCEEDED(envSetNextLoad(nro.c_str(), args.c_str()));
}

// Old behaviour, kept as the fallback when no display backend opens: console text, boot on this thread.
int console_fallback(int argc, char** argv, const char* version) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    char saves[512];
    ngb_boot_prepare_saves(argc > 0 ? argv[0] : "", saves, sizeof saves);
    std::printf("%s (game build, console fallback)\nsave paths: %s\n\nBooting...\n", version, saves);
    consoleUpdate(NULL);
    char status[1024];
    const int relaunches = boot::relaunch_count(argc, argv);
    ngb_boot_set_log_append(relaunches > 0);
    ngb_boot_runtime_init(argc > 0 ? argv[0] : "", status, sizeof status);
    if (boot::should_relaunch(ngb_boot_relaunch_requested() != 0, relaunches) &&
        set_next_load_self(argc > 0 ? argv[0] : "", relaunches)) {
        consoleExit(NULL);
        return 0;
    }
    std::printf("%s\n\nPress + to exit.\n", status);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}

// Memory budget (ADR 0030 item n, docs/perf/MEMORY_BUDGET.md): launch mode (an application, i.e. started from a
// game's title, gets about 3.2 GB; a library applet about 400 MB), the process's memory (svcGetInfo
// TotalMemorySize) and the size of our own code (svcQueryMemory on the region holding main), planned per subsystem.
// Over the limit the plan lowers the reducible caps; if even the floors do not fit, the message goes to the boot
// screen and the log and the game still starts at the floors (the figures are estimates; it may fit).
mem::LaunchMode launch_mode() {
    const AppletType t = appletGetAppletType();
    return t == AppletType_Application || t == AppletType_SystemApplication ? mem::LaunchMode::Application
                                                                          : mem::LaunchMode::Applet;
}
uint64_t own_code_bytes() {
    MemoryInfo mi;
    u32 pi = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(&launch_mode)))) return 0;
    return mi.size;
}
mem::BudgetPlan plan_memory(std::string* how) {
    const mem::LaunchMode mode = launch_mode();
    u64 total = 0;
    if (R_FAILED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0))) total = 0;
    const uint64_t code = own_code_bytes();
    mem::ledger().set(mem::Sub::Code, code);
    const uint64_t limit = total ? total
                                 : (mode == mem::LaunchMode::Application ? mem::kApplicationLimitDefault
                                                                         : mem::kAppletLimitDefault);
    mem::BudgetPlan p = mem::plan_budget(mem::default_budget(mode, code), limit, mode);
    *how = std::string("mode=") + mem::to_string(mode) + " total_reported=" + (total ? "1 " : "0 ") + p.summary() +
           " applied=targets advisory=textures,rings,zpack";
    return p;
}
void sample_memory() {
    const struct mallinfo mi = mallinfo();
    mem::ledger().set(mem::Sub::Heap, static_cast<uint64_t>(mi.uordblks));
}
u64 used_memory() {
    u64 used = 0;
    return R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) ? used : 0;
}

// The renderer on the presenter's Vulkan device when there is one and the build has the shaders, else on the CPU.
boot::GameFrames* start_renderer(sw::DisplayStack& display, const std::function<void(const char*, const std::string&)>& ms,
                                 uint64_t target_budget) {
    // Never destroyed: a guest thread may still be inside the tap when main returns (the process exits right after).
    boot::GameFrames* gf = new boot::GameFrames;
    boot::GameFrames::Options o;
    o.on_render_thread = [] { pin_current_thread(platform::ThreadRole::Render); };
    o.target_budget = target_budget;
    std::string why = "presenter is not Vulkan";
#if NGB_HAVE_VULKAN
    if (sw::VkBackend* vk = display.vulkan()) {
#if NGB_HAVE_PGRAPH_VK
        pgraph::VkShared d;
        d.gipa = sw::VkBackend::instance_proc_addr();
        d.instance = vk->instance();
        d.phys = vk->physical_device();
        d.device = vk->device();
        d.queue_family = vk->queue_family();
        d.queue = vk->queue();
        d.queue_lock = &boot::GameFrames::queue_lock();
        d.anisotropy = vk->anisotropy_enabled();
        vk->set_queue_lock(d.queue_lock);   // both sides lock only around queue calls (R-06)
        if (gf->start_vulkan(&d, o, &why)) {
            gf->install();
            ms("RENDERER", "kind=vulkan shared-device=nxvk");
            return gf;
        }
#else
        (void)vk;
        why = "built without the shader headers (NGB_SPV_DIR)";
#endif
    }
#else
    (void)display;
    why = "built without NGB_VULKAN";
#endif
    gf->start_cpu(o);
    gf->install();
    ms("RENDERER", "kind=cpu reason=" + why);
    return gf;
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
    const int relaunches = boot::relaunch_count(argc, argv);
    ngb_boot_set_log_append(relaunches > 0);   // boot.log keeps the boot that asked for the relaunch
    milestone(ms::kStart, std::string(version) + " game-build relaunch=" + std::to_string(relaunches));

    // Core layout (R-05): this (main, presenter) thread goes on its core now; the render thread pins itself on its
    // first method, the boot thread is created on its core below.
    g_cores = choose_cores();
    {
        const Result pr = pin_current_thread(platform::ThreadRole::Presenter);
        char b[128];
        std::snprintf(b, sizeof b, "guest=%d render=%d presenter=%d relocated=%d shared=%d rc=0x%x",
                      g_cores.core[0], g_cores.core[1], g_cores.core[2], g_cores.relocated, g_cores.shared, (unsigned)pr);
        milestone("THREAD_CORES", b);
    }

    sw::DisplayStack display;
    present::OutputMode mode = console_mode();
    present::Presenter* active = display.open(mode, [&](const char* n, const std::string& d) { milestone(n, d); });
    if (!active) {
        milestone(ms::kFail, "display-open, console fallback");
        ml.close();
        return console_fallback(argc, argv, version);
    }
    present::Presenter* pres = active;   // R-06 may switch it to the framebuffer presenter mid-run
    milestone(ms::kDisplayOk, std::string("backend=") + pres->backend_name());
    {
        char saves[512];
        const int src = ngb_boot_prepare_saves(argv0.c_str(), saves, sizeof saves);
        milestone(src == 0 ? "SAVE_PATHS" : "SAVE_PATHS_FAIL", saves);
    }
    // Renderer and input bridge go in before the boot thread: the NV2A model picks the tap up when the boot attaches
    // guest RAM, and the USB/XID model looks the pad source up when it exists.
    std::string budget_warning;
    mem::BudgetPlan budget;
    {
        std::string how;
        budget = plan_memory(&how);
        milestone("MEM_BUDGET", how);
        if (!budget.fits) {
            milestone("MEM_BUDGET_OVER", budget.error);
            budget_warning = budget.error + "\n\n";
        }
    }
    boot::GameFrames& frames = *start_renderer(display, milestone, budget.caps.targets);
    static platform::XboxPadBridge pad_bridge;   // static: the guest may read it until the process exits
    platform::set_pad_source(&pad_bridge);
    // Audio before the boot thread too: the APU picks the voice tap up when the boot attaches guest RAM.
    static GameAudio audio;   // static: the guest may report voices until the process exits
    {
        std::string how;
        milestone(audio.start(&how) ? "AUDIO" : "AUDIO_FAIL", how);
    }

    {
        std::string how;
        ngb_boot_set_xbox_language(game_xbox_language(root, &how));
        milestone("GAME_LANGUAGE", how);
    }
    BootJob job;
    job.argv0 = argv0;
    Thread boot_thread;
    const int boot_core = g_cores.ideal(platform::ThreadRole::Guest);
    const bool threaded = R_SUCCEEDED(threadCreate(&boot_thread, boot_thread_main, &job, nullptr, kBootStack, 0x2C,
                                                   boot_core >= 0 ? boot_core : -2)) &&
                          R_SUCCEEDED(threadStart(&boot_thread));
    if (!threaded) {
        milestone(ms::kFail, "boot-thread");
        frames.stop();
        pres->close();
        ml.close();
        return console_fallback(argc, argv, version);
    }

    sw::PadBackend pad;
    pad.init();
    overlay::SessionConfig sc;
    sc.settings_path = root + "/settings.toml";
    sc.mode = to_settings(mode);
    sc.surface_w = pres->extent().w;
    sc.surface_h = pres->extent().h;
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
    // F2: the renderer's quality follows the active graphics profile (internal resolution as a scale of the title's
    // 480-line surface, anisotropic filtering). Applied by the render thread at the next flip.
    auto apply_quality = [&](const settings::ResolvedGraphics& g) {
        gfx::NvQuality q;
        q.scale = g.render_height > 0 ? g.render_height / 480.0 : 1.0;
        q.anisotropy = g.profile.anisotropic;
        q.msaa = g.profile.msaa == settings::MsaaMode::X4 ? 4 : g.profile.msaa == settings::MsaaMode::X2 ? 2 : 1;
        frames.set_quality(q);
        char b[112];
        std::snprintf(b, sizeof b, "scale=%.3f anisotropy=%d msaa=%d renderer=%s", q.scale, q.anisotropy, q.msaa,
                      boot::GameFrames::kind_name(frames.kind()));
        milestone("RENDER_QUALITY", b);
    };
    apply_quality(settings::resolve(session.applied(), to_settings(mode)));
    session.on_apply = [&](const settings::Settings&, const settings::ResolvedGraphics& g) {
        apply_quality(g);
        char b[128];
        std::snprintf(b, sizeof b, "mode=%s render=%dx%d output=%dx%d",
                      g.mode == settings::OperationMode::Docked ? "docked" : "handheld", g.render_width, g.render_height,
                      g.output_width, g.output_height);
        milestone(ms::kSettingsApplied, b);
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
    overlay::Image game_frame;
    bool have_game_frame = false;
#if NGB_HAVE_PGRAPH_VK
    // Zero-copy present (ADR 0025 amendment 6): the renderer's snapshot is blitted into the swapchain image and the
    // overlay drawn on the GPU, on the shared device and queue. The CPU readback path stays as the fallback.
    pgraph::VkCompositor compositor;
    boot::GpuFrameRef gpu_frame;
    bool have_gpu_frame = false;
    if (frames.kind() == boot::GameFrames::Kind::Vulkan && display.vulkan()) {
        sw::VkBackend* vk = display.vulkan();
        pgraph::VkShared d;
        d.gipa = sw::VkBackend::instance_proc_addr();
        d.instance = vk->instance();
        d.phys = vk->physical_device();
        d.device = vk->device();
        d.queue_family = vk->queue_family();
        d.queue = vk->queue();
        d.queue_lock = &boot::GameFrames::queue_lock();
        if (compositor.open(d)) {
            milestone("PRESENT_PATH", "zero-copy");
        } else {
            milestone("PRESENT_PATH", "readback reason=" + compositor.error());
            frames.set_gpu_present(false);
        }
    } else {
        frames.set_gpu_present(false);
    }
#endif
    bool was_open = false, was_done = false;
    u64 used_peak = 0;
    u64 last = now_ms();
    uint64_t prev_game = 0;
    int rc = 0;
    while (appletMainLoop()) {
        const u64 t = now_ms();
        {
            // Memory peaks (ADR 0030 item n): the process's used memory and the heap, about once a second.
            static unsigned n = 0;
            if (n++ % 60 == 0) {
                sample_memory();
                used_peak = std::max<u64>(used_peak, used_memory());
            }
        }
        const int dt = static_cast<int>(t - last > 100 ? 100 : t - last);
        last = t;
        {
            // Frame-time readout (ADR 0029): present-to-present interval at microsecond resolution. work_ms stays 0 until the
            // render thread reports its CPU/GPU time, so the Enhanced preset's headroom gate cannot open yet (perf follow-up).
            static auto prev_frame = std::chrono::steady_clock::now();
            const auto now_f = std::chrono::steady_clock::now();
            session.ctl().push_frame(std::chrono::duration<double, std::milli>(now_f - prev_frame).count());
            prev_frame = now_f;
        }

        const present::OutputMode m = console_mode();
        if (m != pres->mode()) {
            if (!pres->set_mode(m)) {
                milestone(ms::kFail, "swapchain-recreate");
                rc = 1;
                break;
            }
            session.set_mode(to_settings(m));
            apply_quality(settings::resolve(session.applied(), to_settings(m)));   // the profile follows the mode
            session.set_surface(pres->extent().w, pres->extent().h);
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
                                          " parked=" + (ngb_boot_parked() ? "1" : "0"));
        }
        // Game input (F5): the buttons the overlay lets through, neutral while the menu is open, to the Xbox pad the
        // USB/XID model reads; its rumble comes back to the pad.
        {
            platform::SwitchPadState gs = ps;
            gs.buttons = out.game_buttons;
            const platform::InputConfig icfg = platform::input_config_from(session.applied().input);
            pad_bridge.publish(0, gs, pad.connected(), out.block_game_input, icfg);
            platform::RumbleValue rv;
            if (pad_bridge.take_rumble(0, icfg.rumble_strength, rv)) pad.rumble(rv);
        }
        const uint64_t down = out.game_buttons & ~prev_game;
        prev_game = out.game_buttons;
        const bool done = job.done.load(std::memory_order_acquire);
        if (done && !was_done) {
            was_done = true;
            milestone("BOOT_DONE", "rc=" + std::to_string(job.rc));
            if (ngb_boot_relaunch_requested()) {
                // First boot on a fresh root: the title set up its cache partition and quick-reboots into itself.
                if (boot::should_relaunch(true, relaunches) && set_next_load_self(argv0, relaunches)) {
                    milestone("RELAUNCH", "count=" + std::to_string(relaunches + 1));
                    break;
                }
                milestone("RELAUNCH_SKIPPED", "count=" + std::to_string(relaunches) +
                                                  " next_load=" + (envHasNextLoad() ? "1" : "0"));
            }
        }
        if (!session.menu().is_open() && (down & platform::SW_PLUS)) {
            milestone(ms::kExitRequested, "reason=button-plus");
            break;
        }

        // The newest flipped game frame, if the renderer produced one; the last one is re-presented while the guest
        // is parked or between flips.
        bool gpu_path = false;
#if NGB_HAVE_PGRAPH_VK
        gpu_path = compositor.is_open() && frames.gpu_present() && frames.kind() == boot::GameFrames::Kind::Vulkan &&
                   pres->gpu_capable();
        if (gpu_path && frames.take_gpu(&gpu_frame) && !have_gpu_frame) {
            have_gpu_frame = true;
            milestone("FIRST_GAME_FRAME", std::to_string(gpu_frame.w) + "x" + std::to_string(gpu_frame.h) + " gpu");
        }
        if (have_gpu_frame) have_game_frame = true;
#endif
        if (!gpu_path && frames.take(game_frame) && !have_game_frame) {
            have_game_frame = true;
            milestone("FIRST_GAME_FRAME", std::to_string(game_frame.w) + "x" + std::to_string(game_frame.h));
        }
        dl.clear();
        if (!have_game_frame) {
            bi.running = !done;
            bi.status = budget_warning + (done ? job.status : std::string());
            bi.mode = pres->mode();
            bi.pause_requested = session.pause_requested();
            bi.paused = ngb_boot_parked() != 0;
            bi.frame = pres->stats().frames;
            present::build_boot(dl, pres->extent(), bi);
        }
        session.draw(dl);
        bool presented = false;
#if NGB_HAVE_PGRAPH_VK
        bool recorded = true;   // false only when the compositor itself failed (not a dropped or out-of-date frame)
        if (gpu_path) {
            presented = pres->present_gpu([&](const present::GpuTarget& t, present::GpuTargetState* st) {
                pgraph::GpuFrame f;
                f.image = reinterpret_cast<VkImage>(static_cast<std::uintptr_t>(gpu_frame.image));
                f.view = reinterpret_cast<VkImageView>(static_cast<std::uintptr_t>(gpu_frame.view));
                f.format = static_cast<VkFormat>(gpu_frame.format);
                f.layout = static_cast<VkImageLayout>(gpu_frame.layout);
                f.w = gpu_frame.w;
                f.h = gpu_frame.h;
                recorded = compositor.record(t, have_gpu_frame ? &f : nullptr, dl, present::kBootClear,
                                             pgraph::VkCompositor::Filter::Linear, st);
                return recorded;
            });
            if (!presented && !recorded && !(display.vulkan() && display.vulkan()->fatal())) {
                // Not a device loss: the GPU path itself failed. Back to readback per flip, CPU composition.
                milestone("PRESENT_PATH", "readback reason=gpu-present-failed " + compositor.error());
                frames.set_gpu_present(false);
                gpu_path = false;
                have_gpu_frame = false;
                have_game_frame = false;
                continue;
            }
        }
#endif
        if (!gpu_path)
            presented = have_game_frame ? pres->present_over(&game_frame, dl, present::kBootClear)
                                        : pres->present(dl, present::kBootClear);
        // R-06: Vulkan failed mid-run. The renderer switches to the CPU on its own thread (GameFrames::gpu_lost);
        // the presenter switches to the framebuffer here, and the device goes once the renderer has released it.
        bool lost = frames.gpu_lost();
#if NGB_HAVE_VULKAN
        if (!presented && display.vulkan() && display.vulkan()->fatal()) lost = true;
#endif
        if (lost && pres->backend_name() != std::string("nwindow-fb")) {
            milestone("RENDERER_FALLBACK", "renderer=" + std::string(boot::GameFrames::kind_name(frames.kind())) +
                                               " reason=" + (frames.gpu_lost() ? frames.lost_reason() : "presenter"));
            pres = display.fallback_to_framebuffer(pres->mode(), [&](const char* n, const std::string& d) { milestone(n, d); });
            if (!pres) {
                milestone(ms::kFail, "framebuffer-fallback");
                rc = 1;
                break;
            }
            session.set_surface(pres->extent().w, pres->extent().h);
            continue;
        }
        if (frames.gpu_lost()) {
            frames.release_lost_gpu();
#if NGB_HAVE_PGRAPH_VK
            compositor.close();   // its objects live on the lost device
            have_gpu_frame = false;
#endif
            display.release_vulkan();
        }
#if NGB_HAVE_VULKAN
        // Acquire timeout or OUT_OF_DATE at present: the frame was dropped and the next one recreates the swapchain.
        if (!presented && !lost && display.vulkan() && display.vulkan()->frame_dropped()) continue;
#endif
        if (!presented) {
            milestone(ms::kFail, "present");
            rc = 1;
            break;
        }
    }
    ngb_boot_pause(0);   // never leave the guest parked at exit
    pad.rumble_stop();
    milestone("RENDERER_STATS", frames.summary() + " pad_publishes=" + std::to_string(pad_bridge.publishes()));
    frames.stop();       // joins the render thread; the shared device is idle after it
#if NGB_HAVE_PGRAPH_VK
    compositor.close();
#endif
    milestone("AUDIO_STATS", audio.summary());
    {
        char b[96];
        std::snprintf(b, sizeof b, " used_peak_mib=%.1f", used_peak / 1048576.0);
        milestone("MEM_STATS", mem::ledger().report() + b);
    }
    audio.stop();
    pres->close();
    ngb_boot_runtime_exit();
    milestone(rc == 0 ? ms::kExitOk : ms::kFail, "frames=" + std::to_string(pres->stats().frames));
    ml.close();
    return rc;   // the boot thread (if still running) dies with the process
}
