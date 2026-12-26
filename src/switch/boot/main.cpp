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
//     model reads; its rumble comes back to the pad. Sampled late (ADR 0031): right before each guest vblank by the
//     vblank hook (platform/input_pump.hpp), by this loop only while the guest is not sampling (parked, not started);
//   - frame pacing (ADR 0031): the fps target sets the display's FIFO swap interval (1 = 60, 2 = a 30 lock that holds
//     each frame for two vblanks); the guest's vblank stays 60 Hz, anchored to the wall clock; PresentPacer measures the
//     cadence and the frame-time readout gets CPU and GPU work per frame;
//   - save paths: E:\ and T:\ folders on the SD card before the boot (PLATFORM_CODE.md section 4);
//   - first boot on a fresh root: the title quick-reboots into itself once its cache partition is set up; the NRO
//     asks the homebrew loader to start it again (relaunch.hpp, at most 3 times) and exits.
//   - boot order (docs/perf/BOOT_TIME.md section 11): the guest boot thread starts right after the cheap prerequisites,
//     in parallel with the display, renderer and audio; the guest waits only at the ready gates (first push-buffer kick,
//     first audio frame).
// Without a display (no backend opens) it falls back to the console report.
#include <cmath>
#include <switch.h>
#include <sys/stat.h>
#include <cerrno>

#include <atomic>
#include <functional>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <memory>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <malloc.h>
#include <vector>

#include "boot_progress.h"
#include "load_io.hpp"
#include "boot_runtime.h"
#include "boot_exit.hpp"
#include "boot_fail_log.hpp"
#include "boot_scene.hpp"
#include "clock_backend.hpp"
#include "clock_crash_guard.hpp"
#include "crash_context.hpp"
#include "diag_log.hpp"
#include "prof_sampler.hpp"
#include "profiler.hpp"
#include "stall_watch.hpp"   // RC12 event trace + stall watchdog, carried by the profiler toggle (docs/perf/EVENT_TRACE.md)
#include "display_stack.hpp"
#include "game_frames.hpp"
#include "../../pgraph/gpu_backend.hpp"
#include "../../pgraph/pgraph_tap.hpp"
#if NGB_HAVE_DEKO3D
#include "../gfx_dk/dk_renderer.hpp"
#include "../dktest/dk_selftest.hpp"
#endif
#include "../../pgraph/render_split.hpp"
#include "apu.hpp"
#include "apu_audio.hpp"
#include "audio_sink.hpp"
#include "audout_sink.hpp"
#include "nv_renderer.hpp"
#include "effective_state.hpp"
#include "dyn_res.hpp"
#include "dyn_res_cadence.hpp"
#include "movie_cap.hpp"
#include "cadence_follow.hpp"
#include "present_scheduler.hpp"
#include "stable30.hpp"
#include "stable30_under30.hpp"
#include "quality_map.hpp"
#include "frame_pacing.hpp"
#include "hello_scene.hpp"
#include <cstring>
#include "mem_budget.hpp"
#include "input_pump.hpp"
#include "intro_skip.hpp"
#include "io_worker.hpp"
#include "ngb/version.h"
#include "pad_backend.hpp"
#include "path_map.hpp"
#include "perf_backend.hpp"
#include "perf_config.hpp"
#include "relaunch.hpp"
#include "session.hpp"
#include "settings_bridge.hpp"
#include "cheats.hpp"
#include "guest_rate.hpp"
#include "thread_cores.hpp"
#include "env_file.hpp"
#include "renderer_guard.hpp"
#include "selftest_stdio.hpp"
#include "env_edit.hpp"
#include "log_bundle.hpp"
#include <ctime>
#include "xbox_pad_bridge.hpp"
#if NGB_HAVE_PGRAPH_VK
#include "compositor.hpp"
#include "vk_compositor.hpp"
#include "vk_renderer.hpp"
#endif

NGB_CLOCK_CRASH_GUARD()  // crash path: stock clocks back if the opt-in overclock was on

namespace {
ngb::platform::DiagLog* g_oc_diag = nullptr;   // sink of the emergency OC_RESTORE lines (set once the session log is open)

using namespace ngb;

// R-05: one core per busy thread (src/platform/thread_cores.hpp). Chosen once at start, before the threads exist.
platform::CorePlan g_cores;
u64 g_core_avail = 0;   // the process core mask (0: unknown)

platform::CorePlan choose_cores() {
    platform::CoreRequest want;
    platform::parse_core_spec(NGB_CORES_DEFAULT, &want);   // a bad compile-time string keeps the 0,1,2 default
    u64 avail = 0;
    if (R_FAILED(svcGetInfo(&avail, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) avail = 0;   // unknown: do not pin
    g_core_avail = avail;
    return platform::plan_cores(avail, want);
}

// ASYNC-2: the render thread and the async pusher never run on the guest's core. Pinned to `core` when it is not the
// guest's; else allowed on every other available core; else (one core) left where it is. Returns the libnx result.
Result pin_off_guest(int core) {
    const int g = g_cores.ideal(platform::ThreadRole::Guest);
    if (core >= 0 && core != g) return svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    if (g < 0) return 0;   // nothing pinned: no plan to keep to
    const u64 m = platform::non_guest_mask(g_cores, g_core_avail);
    if (!m) return 0;
    return svcSetThreadCoreMask(CUR_THREAD_HANDLE, __builtin_ctzll(m), (u32)m);
}

// Pins the calling thread to its role's core (a no-op when the role is unpinned). Returns the libnx result.
Result pin_current_thread(platform::ThreadRole r) {
    if (g_cores.ideal(r) < 0) return 0;
    return svcSetThreadCoreMask(CUR_THREAD_HANDLE, g_cores.ideal(r), (u32)g_cores.affinity(r));
}

// I/O worker (ADR 0030 (h)/(m), src/kshim/io_worker.hpp): overlapped reads and zpack read-ahead, on the presenter's
// core below audio and the presenter (platform::io_core, kIoThreadPriority). The kernel starts it on first use.
void pin_io_worker() {
    const int core = platform::io_core(g_cores);
    if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kIoThreadPriority);
}

// ADR 0046: the voice processor's thread runs next to the mixer, on the audio core at the audio priority.
void pin_apu_vp() {
    const int core = platform::audio_core(g_cores);
    if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kAudioThreadPriority);
}

#if NGB_HAVE_PGRAPH_VK
// Pipeline compile worker (VkNvRenderer): the I/O worker's core, one priority step below it (kCompileThreadPriority).
void pin_compile_worker() {
    const int core = platform::io_core(g_cores);
    if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    // rc11 P1: the worker carries the background builds (specialised pipelines, prewarm, cache saves) below the urgent
    // thread, which takes the twins a draw is waiting for; NGB_PGRAPH_URGENT_COMPILE=0 keeps the rc10 single worker at the
    // compile priority.
    const char* e = std::getenv("NGB_PGRAPH_URGENT_COMPILE");
    const bool urgent = !(e && e[0] == '0');
    svcSetThreadPriority(CUR_THREAD_HANDLE, urgent ? platform::kCompileBackgroundPriority : platform::kCompileThreadPriority);
}
void pin_urgent_compile() {
    const int core = platform::io_core(g_cores);
    if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kCompileThreadPriority);
}
// rc10 prewarm-phase helpers: every free core but the guest's and the worker's (the render core: idle until the guest's
// first kick, which waits behind the phase), at the worker's priority.
// rc10.1: one more helper on the guest's own core, at the lowest application priority. During the phase the guest is held at
// the renderer gate, so that core idles (rc10 console: 2 threads, 72 s for 260 builds at 1020 MHz); any guest thread that
// does run preempts it at once. The helpers stop after the phase. NGB_PREWARM_GUEST_CORE=0 in ngb-env.txt turns it off.
constexpr int kPrewarmGuestCorePriority = 0x3B;
bool prewarm_on_guest_core() {
    const char* e = std::getenv("NGB_PREWARM_GUEST_CORE");
    if (e && e[0] == '0') return false;
    const int g = g_cores.ideal(platform::ThreadRole::Guest);
    return g >= 0 && (g_core_avail == 0 || ((g_core_avail >> g) & 1));
}
void pin_prewarm_helper() {
    static std::atomic<unsigned> started{0};
    const unsigned i = started.fetch_add(1, std::memory_order_relaxed);
    const unsigned off_guest = platform::non_guest_mask(g_cores, g_core_avail) ? 1u : 0u;
    if (prewarm_on_guest_core() && i % 2 == off_guest) {   // the second helper (or the only one when no other core is free)
        const int g = g_cores.ideal(platform::ThreadRole::Guest);
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, g, 1u << g);
        svcSetThreadPriority(CUR_THREAD_HANDLE, kPrewarmGuestCorePriority);
        return;
    }
    pin_off_guest(g_cores.ideal(platform::ThreadRole::Render));
    svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kCompileThreadPriority);
}
unsigned prewarm_helpers() {
    if (g_cores.ideal(platform::ThreadRole::Guest) < 0) return 1;   // nothing pinned: one helper beside the worker
    const u64 m = platform::non_guest_mask(g_cores, g_core_avail);
    const int io = platform::io_core(g_cores);
    const unsigned n = static_cast<unsigned>(__builtin_popcountll(m)) - ((io >= 0 && (m >> io) & 1) ? 1u : 0u);
    return n + (prewarm_on_guest_core() ? 1u : 0u);
}
#endif

// Audio (ADR 0027, ADR 0039): the APU voice mixer on its own thread, on the presenter's core at priority 0x2B
// (platform::audio_core, kAudioThreadPriority); audout (4 x 512 frames) reads the ring the thread fills through the
// AudioPacer: 60 ms jitter buffer, fade on underrun, drift correction. The VP itself is paced by the wall clock
// (rt_boot, real-time vblanks), so the ring is fed at 48 kHz of real time even when the guest runs slow.
struct GameAudio {
    static platform::PacerConfig pacer_config() {
        platform::PacerConfig c;
        dev::ApuAbFlags::from_env().apply_pacer(c);  // NGB_APU_SRC, NGB_APU_CONCEAL, NGB_APU_DRIFT
        return c;
    }
    platform::AudioRing ring{9600};  // 200 ms
    platform::AudioPacer pacer{ring, pacer_config()};  // NGB_APU_SRC picks its drift resampler kernel (default linear)
    sw::AudoutSink out;
    platform::RingSink sink{ring, 100, [this] { out.poll(); }};
    platform::GainSink gain{&sink};   // master_volume, applied live at the output stage
    std::unique_ptr<dev::ApuAudio> engine;
    bool start(std::string* how) {
        if (!out.init(&pacer)) {
            char b[64];
            std::snprintf(b, sizeof b, "audout init failed rc=0x%x, no sound", (unsigned)out.last_error());
            *how = b;
            out.shutdown();
            return false;
        }
        dev::ApuAudio::Options o;
        o.timeline_seconds = 0;
        o.apply(dev::ApuAbFlags::from_env());   // NGB_APU_SCALAR / NGB_APU_BINS (ngb-env.txt), default off
        o.on_thread_start = [] {
            const int core = platform::audio_core(g_cores);
            if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
            svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kAudioThreadPriority);
        };
        engine.reset(new dev::ApuAudio(&gain, o));
        dev::set_apu_voice_tap(engine.get());
        engine->start();
        *how = "audout 48000 Hz stereo, core " + std::to_string(platform::audio_core(g_cores)) + " priority 0x2b";
        return true;
    }
    // Room reverb (ADR 0047): the Settings toggle, unless ngb-env.txt says NGB_APU_REVERB=1 (on) or =0 (off).
    // Settings > Experiments changes the override live: reverb_ab_live holds the new value ("" = no override) and wins over
    // the launch environment from then on (the process environment is not modified).
    bool room_reverb = false;
    bool reverb_ab_set = false;
    std::string reverb_ab_live;
    void set_room_reverb(bool setting) {
        const dev::ApuAbFlags ab = dev::ApuAbFlags::parse([this](const char* k) -> const char* {
            if (reverb_ab_set && std::strcmp(k, "NGB_APU_REVERB") == 0) return reverb_ab_live.empty() ? nullptr : reverb_ab_live.c_str();
            return std::getenv(k);
        });
        const bool on = ab.reverb_off ? false : (ab.reverb || setting);
        if (engine) engine->set_reverb(on);
        room_reverb = on;
    }
    std::string summary() const {
        if (!engine) return "off";
        const auto st = engine->stats();
        char b[256];
        std::snprintf(b, sizeof b, "vp_frames=%llu dropped=%llu out_frames=%llu nonsilent=%llu mix_us_per_block=%.1f "
                      "ring_underruns=%llu sink_dropped=%llu", (unsigned long long)st.frames_in,
                      (unsigned long long)st.frames_dropped, (unsigned long long)st.out_frames,
                      (unsigned long long)st.nonsilent_frames, st.blocks ? st.mix_ns / 1e3 / st.blocks : 0.0,
                      (unsigned long long)pacer.stats().underruns, (unsigned long long)sink.dropped());
        return b;
    }
    // The diagnostics AUDIO line (ADR 0039).
    std::string diag_line() const {
        if (!engine) return platform::format_audio_counters(platform::AudioCounters{});
        platform::AudioCounters c = platform::audio_counters(pacer.stats(), pacer.config().target_frames,
                                                             sw::AudoutSink::kQueueFrames);
        const auto st = engine->stats();
        c.out_frames = st.out_frames;
        c.nonsilent = st.nonsilent_frames;
        c.sink_dropped = sink.dropped();
        unsigned long long vp = 0, skipped = 0;
        int paced = 0;
        ngb_boot_apu_progress(&vp, &paced, &skipped);
        c.vp_frames = vp;
        c.paced = paced != 0;
        c.vp_skipped = skipped;
        c.clipped = st.clipped_samples;
        c.clipped_blocks = st.clipped_blocks;
        return platform::format_audio_counters(c);
    }
    // The AUDIO_DEV diagnostics line (RC12 4.1 stage 6): the audout queue itself.
    std::string device_line() const {
        if (!engine) return "AUDIO_DEV off (no audio output)";
        return platform::DeviceQueueMonitor::format(out.device_stats());
    }
    // The APU_RT diagnostics line (RC12 spec 4.3): the two audio threads' timing since the previous block.
    std::string rt_line() const {
        if (!engine) return platform::format_apu_rt(platform::ApuRtCounters{});
        const auto st = engine->stats();
        unsigned long long v[4] = {};
        ngb_boot_apu_vp_diag(v);
        platform::ApuRtCounters c;
        c.valid = true;
        c.vp_iters = v[0]; c.vp_late_max_ns = v[1]; c.vp_lock_wait_max_ns = v[2]; c.vp_chunk_max_ns = v[3];
        c.mix_blocks = st.blocks; c.mix_ns = st.mix_ns; c.mix_max_block_ns = st.max_block_ns;
        c.sink_dropped = sink.dropped();
        return platform::format_apu_rt(c);
    }
    // The APU_VOICES diagnostics line.
    std::string voices_line() const {
        if (!engine) return platform::format_apu_voices(platform::ApuVoiceCounters{});
        const auto st = engine->stats();
        unsigned long long v[5] = {};
        ngb_boot_apu_voices(v);
        platform::ApuVoiceCounters c;
        c.valid = true;
        c.list2d = v[0]; c.list3d = v[1]; c.listmp = v[2]; c.voices_on = v[3]; c.voices_ended = v[4];
        c.effect_only = st.effect_only;
        c.max_voices = st.max_voices;
        c.unsupported = st.unsupported;
        c.adpcm_rewrites = st.adpcm_rewrites;
        unsigned long long f[13] = {};
        ngb_boot_apu_feed(f);
        c.feed = true;
        c.ssl_stale = f[1]; c.rings = f[2]; c.ring_stale = f[3]; c.held_frames = f[4]; c.holds = f[5];
        c.holds_given_up = f[6];
        c.stall_pauses = f[7]; c.stall_frames = f[8];
        c.lost_trapped = f[9]; c.lost_halted = f[10]; c.lost_other = f[11]; c.traps = f[12];
        return platform::format_apu_voices(c);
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
    u64 tid = 0;
    if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) platform::crash_context().guest_tid.store(tid);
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
std::int64_t now_ns() { return static_cast<std::int64_t>(armTicksToNs(armGetSystemTick())); }

// Work measurement for the frame-time readout (ADR 0031). Thread CPU time from the kernel's per-thread tick count
// (svcGetInfo ThreadTickCount, 13.0.0+; the deprecated id before that; libnx svc.h). Unverified on a console: -1 when
// the kernel refuses, and the readout then shows no work time (the Enhanced gate stays closed).
std::atomic<Handle> g_render_thread{INVALID_HANDLE};
std::int64_t thread_cpu_ns(Handle h) {
    if (h == INVALID_HANDLE) return -1;
    u64 t = 0;
    if (R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCount, h, TickCountInfo_Total)) ||
        R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCountDeprecated, h, TickCountInfo_Total)))
        return static_cast<std::int64_t>(armTicksToNs(t));
    return -1;
}
// RC12 stall watchdog: the guest thread's CPU time (on-CPU vs off-CPU during a stall). Set before the sampler starts.
Handle g_trace_guest_thread = INVALID_HANDLE;
std::int64_t trace_guest_cpu_ns() { return thread_cpu_ns(g_trace_guest_thread); }
// Self-profiler PC source (docs/perf/PROFILER.md): pause the guest thread, read its context, resume it. Nothing here
// allocates or takes a lock while the target is stopped. When the kernel refuses every attempt the profiler keeps
// running on zones and render phases alone (nopc counts the samples without a pc) and the log says which result code.
// Unverified on a console: svcGetThreadContext3 on a paused thread of our own process.
struct NxPcState {
    std::atomic<unsigned> fails{0};
    std::atomic<unsigned long long> ok{0}, bad{0};
    std::atomic<std::uint32_t> last_rc{0};
    std::atomic<bool> disabled{false};
};
NxPcState g_nx_pc, g_nx_rpc;   // the guest thread; the render thread (rc8, HOTR lines)
std::uint32_t nx_read_pc(Handle h, NxPcState& st) {
    if (h == INVALID_HANDLE || st.disabled.load(std::memory_order_relaxed)) return 0;
    ThreadContext ctx;
    Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
    if (R_SUCCEEDED(rc)) {
        rc = svcGetThreadContext3(&ctx, h);
        svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
    if (R_FAILED(rc)) {
        st.last_rc.store(rc, std::memory_order_relaxed);
        st.bad.fetch_add(1, std::memory_order_relaxed);
        if (st.fails.fetch_add(1, std::memory_order_relaxed) + 1 >= 20 && st.ok.load(std::memory_order_relaxed) == 0)
            st.disabled.store(true, std::memory_order_relaxed);
        return 0;
    }
    st.fails.store(0, std::memory_order_relaxed);
    st.ok.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t off = ctx.pc.x - platform::module_base();   // offset in the NRO's ELF
    return off < 0xFFFFFFFFull ? static_cast<std::uint32_t>(off) : 0;
}
ngb::prof::PcSource nx_pc_source(Handle h) {
    return [h]() -> std::uint32_t { return nx_read_pc(h, g_nx_pc); };
}
// The render thread publishes its handle when it starts (GameFrames on_render_thread); 0 until then.
ngb::prof::PcSource nx_render_pc_source() {
    return []() -> std::uint32_t { return nx_read_pc(g_render_thread.load(std::memory_order_acquire), g_nx_rpc); };
}
// The display's vsync event (vi service, libnx services/vi.h): the presenter starts each frame right after a vsync so at
// most one frame waits in the FIFO queue (ADR 0031, vsync lock). Unverified on a console: whether an application may
// take the default display's vsync event next to the applet's own layer. Without it the presenter blocks on the
// swapchain's acquire as before (two frames queued, one display frame more latency).
struct VsyncEvent {
    ViDisplay disp{};
    Event ev{};
    bool vi = false, open = false, ok = false;
    void init() {
        vi = R_SUCCEEDED(viInitialize(ViServiceType_Default));
        open = vi && R_SUCCEEDED(viOpenDefaultDisplay(&disp));
        ok = open && R_SUCCEEDED(viGetDisplayVsyncEvent(&disp, &ev));
    }
    bool wait(u64 timeout_ns) {
        if (!ok || R_FAILED(eventWait(&ev, timeout_ns))) return false;
        eventClear(&ev);   // in case the event is not auto-clearing: one wake per vsync
        return true;
    }
    void close() {
        if (ok) eventClose(&ev);
        if (open) viCloseDisplay(&disp);
        if (vi) viExit();
        ok = open = vi = false;
    }
};
// GPU busy fraction from the GPU driver's PMU load (permille) on /dev/nvhost-ctrl-gpu, the counter system overlays read
// (NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD = 0x80044715, as used by Status-Monitor-Overlay,
// https://github.com/masagrator/Status-Monitor-Overlay, source/Utils.hpp; unverified here). It is the whole GPU's
// load, the compositor included, so it can only overstate this title's GPU time (safe for the Enhanced gate). -1 when
// the device or the ioctl is not available.
struct GpuLoad {
    u32 fd = 0;
    bool ok = false, nv = false;
    // `skip`: leave the meter off. Emulators without this ioctl abort the whole process on it (Ryubing 1.4.0:
    // NvIoctlNotImplementedException), so `<app folder>/no-gpu-load` turns it off for emulator test runs (ADR 0019).
    void open(bool skip = false) {
        if (skip) return;
        nv = R_SUCCEEDED(nvInitialize());
        ok = nv && R_SUCCEEDED(nvOpen(&fd, "/dev/nvhost-ctrl-gpu"));
    }
    double busy() {
        if (!ok) return -1;
        u32 permille = 0;
        if (R_FAILED(nvIoctl(fd, 0x80044715u, &permille)) || permille > 1000) return -1;
        return permille / 1000.0;
    }
    void close() {
        if (ok) nvClose(fd);
        if (nv) nvExit();
        ok = nv = false;
    }
};

// Boot progress (boot_progress.h): what the stall watchdog appends under a STALL line in boot-ui.log. Set by main().
std::atomic<boot::GameFrames*> g_frames{nullptr};
std::atomic<u64> g_used_peak{0};
u64 used_memory();

std::string stall_probe() {
    std::string s;
    char b[512];
    unsigned long long c[NGB_BOOT_LIVE_COUNTERS] = {};
    const bool running = ngb_boot_live_counters(c, NGB_BOOT_LIVE_COUNTERS) != 0;
    std::snprintf(b, sizeof b,
                  "guest running=%d kernel_calls=%llu exports=%llu threads=%llu/%llu exited files_opened=%llu nv2a_kicks=%llu "
                  "nv2a_flips=%llu vblanks=%llu guest_ms=%llu parked=%d\n",
                  running ? 1 : 0, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], ngb_boot_parked());
    s += b;
    char io[1600] = {};  // the whole IO line (512 cut the zpack counters off)
    s += ngb_boot_io_summary(io, sizeof io) ? std::string("io ") + io + "\n" : std::string("io not counted yet\n");
    if (boot::GameFrames* f = g_frames.load(std::memory_order_acquire)) {
        const boot::GameFrames::PipeCounters pc = f->pipe_counters();
        if (pc.valid)
            std::snprintf(b, sizeof b, "pipelines queue=%llu built=%llu ondemand=%llu prewarmed=%llu prewarm_ms=%.1f\n",
                          (unsigned long long)pc.queued, (unsigned long long)pc.built, (unsigned long long)pc.ondemand,
                          (unsigned long long)pc.prewarmed, pc.prewarm_ms);
        else
            std::snprintf(b, sizeof b, "pipelines not sampled yet (no frame rendered)\n");
        s += b;
        s += "renderer " + f->summary() + "\n";
    }
    const u64 used = used_memory();
    u64 peak = g_used_peak.load(std::memory_order_relaxed);
    if (used > peak) g_used_peak.store(peak = used, std::memory_order_relaxed);
    std::snprintf(b, sizeof b, "mem used_mib=%.1f used_peak_mib=%.1f\n", used / 1048576.0, peak / 1048576.0);
    s += b + mem::ledger().report() + "\n";
    {
        static char waits[8192];
        s += ngb_boot_wait_dump(waits, sizeof waits) ? std::string("open waits:\n") + waits : std::string("open waits: none\n");
    }
    if (running) {
        // Scheduler state: every guest thread, which one runs, what each waits on (racy; only read when stuck).
        static char dump[16384];
        ngb_boot_live_summary(dump, sizeof dump);
        s += "scheduler:\n";
        s += dump;
    }
    return s;
}

// The splash's view of the boot instrumentation (boot_progress.h).
present::SplashStage splash_stage(BootStage s) {
    switch (s) {
        case BootStage::Start: return present::SplashStage::Start;
        case BootStage::Files: return present::SplashStage::Files;
        case BootStage::Kernel: return present::SplashStage::Kernel;
        case BootStage::Graphics: return present::SplashStage::Graphics;
        case BootStage::Audio: return present::SplashStage::Audio;
        case BootStage::GuestStart: return present::SplashStage::GuestStart;
        case BootStage::FirstDraw: return present::SplashStage::FirstDraw;
        case BootStage::TitleFrame: return present::SplashStage::TitleFrame;
        case BootStage::Done: return present::SplashStage::Done;
        case BootStage::Failed: return present::SplashStage::Failed;
    }
    return present::SplashStage::Start;
}

// BootProgress::last_lines (the newest boot-ui.log lines) shows on the splash while stalled; older headers lack it.
template <class P>
auto copy_last_lines(present::BootInfo& bi, const P& p, int) -> decltype((void)p.last_lines, void()) {
    for (int i = 0; i < 3; ++i) bi.last_lines[i] = p.last_lines[i];
}
template <class P>
void copy_last_lines(present::BootInfo&, const P&, long) {}

// Runs fn on its own thread and waits for it at most `budget_ms`: a teardown step that hangs (a join on a stuck thread)
// is left behind, and the process exit reaps it. True when fn finished in time.
struct StepJob {
    std::function<void()> fn;
    std::atomic<bool> done{false};
};
void step_main(void* a) {
    StepJob* j = static_cast<StepJob*>(a);
    j->fn();
    j->done.store(true, std::memory_order_release);
}
bool run_bounded(const std::function<void()>& fn, u64 budget_ms) {
    StepJob* j = new StepJob{fn};   // leaked on timeout on purpose: the stuck thread may still use it
    Thread t;
    if (R_FAILED(threadCreate(&t, step_main, j, nullptr, 128u << 10, 0x2C, -2)) || R_FAILED(threadStart(&t))) {
        fn();   // no thread to bound it with: run it here
        delete j;
        return true;
    }
    const bool ok = boot::bounded_wait([j] { return j->done.load(std::memory_order_acquire); }, budget_ms, [] { return now_ms(); },
                                       [](std::uint64_t ms) { svcSleepThread(static_cast<s64>(ms) * 1000000); });
    if (ok) {
        threadWaitForExit(&t);
        threadClose(&t);
        delete j;
    }
    return ok;
}

constexpr size_t kBootStack = 8u << 20;   // the guest runs as fibers on this thread; size is a guess (unverified)

// Same-title relaunch (relaunch.hpp): asks the homebrew loader to start this NRO again after it exits. False when the
// loader cannot chain (no next-load support) or the path cannot be passed; the run's status stays on screen then.
bool set_next_load_self(const std::string& nro, int count) {
    if (!envHasNextLoad()) return false;
    const std::string args = boot::next_load_argv(nro, count);
    return !args.empty() && R_SUCCEEDED(envSetNextLoad(nro.c_str(), args.c_str()));
}

// Old behaviour, kept as the fallback when no display backend opens: console text. Without `running` the boot runs on
// this thread; with it (the guest boot thread already started in parallel with the display, BOOT_TIME.md section 11) the
// guest is waited for here instead, never booted a second time: it runs headless, its gates released by the caller.
int console_fallback(int argc, char** argv, const char* version, BootJob* running = nullptr) {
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
    if (running) {
        // The display failed while the guest was booting: wait for it (bounded when the user quits with '+').
        bool quit = false;
        while (appletMainLoop() && !running->done.load(std::memory_order_acquire)) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
                quit = true;
                break;
            }
            consoleUpdate(NULL);
            svcSleepThread(16'000'000);
        }
        if (quit || !running->done.load(std::memory_order_acquire)) {
            ngb_boot_request_stop();
            boot::bounded_wait([&] { return running->done.load(std::memory_order_acquire); }, boot::kJoinBudgetMs,
                               [] { return now_ms(); }, [](std::uint64_t ms) { svcSleepThread(static_cast<s64>(ms) * 1000000); });
            consoleExit(NULL);
            return 0;
        }
        std::snprintf(status, sizeof status, "%s", running->status);
    } else {
        ngb_boot_set_log_append(relaunches > 0);
        ngb_boot_runtime_init(argc > 0 ? argv[0] : "", status, sizeof status);
    }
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
           " applied=targets,textures advisory=rings,zpack";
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

// The renderer on the presenter's Vulkan device when there is one and the build has the shaders, else on the CPU. The
// caller installs its tap (GameFrames::install) and opens the renderer gate.
// `native`: an open deko3d backend (NGB_GFX_BACKEND=deko3d; the display is on the framebuffer presenter then), or null.
// The self-test chain's session (selftest_session.hpp) when ngb-env.txt has NGB_SELFTEST=1 and a mode runs, else null. Read on the
// render thread by the on_flip hook below.
platform::selftest::Session* g_selftest = nullptr;
// Removes keys from <root>/ngb-env.txt (Lab one-shot rows and the self-test chain clean up after themselves); best effort.
void env_file_clear(const std::string& path, std::initializer_list<const char*> keys) {
    platform::PosixFileOps fs;
    std::string err;
    for (const char* k : keys) platform::env_file_set(fs, path, k, "", &err);
}

boot::GameFrames* start_renderer(sw::DisplayStack& display, const std::function<void(const char*, const std::string&)>& ms,
                                 uint64_t target_budget, uint64_t texture_budget, const std::string& root,
                                 std::unique_ptr<pgraph::GpuBackend> native) {
    // Never destroyed: a guest thread may still be inside the tap when main returns (the process exits right after).
    boot::GameFrames* gf = new boot::GameFrames;
    boot::GameFrames::Options o;
    o.clock_ns = &now_ns;   // stamps each published frame (phase lock)
    if (g_selftest)   // self-test only: checkpoints read the frame back on the render thread
        o.on_flip = [](std::uint64_t flip, const boot::GameFrames::Options::FrameReader& rd) {
            g_selftest->on_flip(flip, static_cast<std::int64_t>(now_ms()), rd);
        };
    o.on_render_thread = [] {
        pin_off_guest(g_cores.ideal(platform::ThreadRole::Render));
        g_render_thread.store(threadGetCurHandle(), std::memory_order_release);   // CPU time for the frame-time readout
        u64 tid = 0;
        if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) platform::crash_context().render_tid.store(tid);
    };
    // rc8 render split (on by default; NGB_RENDER_SPLIT=0 in ngb-env.txt turns it off): Vulkan recording on a record thread
    // on the presenter's core (platform::record_core, kRecordThreadPriority), the Kelvin decode stays on the render core,
    // the guest keeps core 0. With fewer than 3 cores (no core for it beside the guest's and the decode's) it stays off:
    // the queue would only add work on the decode's core. It falls back to inline by itself when it makes a window worse.
    o.split = pgraph::render_split_from_env();
    if (o.split && !platform::split_has_own_core(g_cores)) {
        o.split = false;
        o.split_off = "cores";
        ms("RENDER_SPLIT", "on=0 reason=cores");
    }
    o.on_record_thread = [] {
        pin_off_guest(platform::record_core(g_cores));
        svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kRecordThreadPriority);
    };
    if (o.split) ms("RENDER_SPLIT", "on=1 record_core=" + std::to_string(platform::record_core(g_cores)) + " priority=0x2d");
    o.target_budget = target_budget;
    o.texture_budget = texture_budget;   // MEM-7: enforced by the texture cache
    // rc10: the recipe list the local build recorded on the Mac harness (game-derived: private builds only), in the
    // package's cache folder and in the all-in-one NSP's RomFS.
    o.shipped_recipes = {root + "/cache/shader-recipes.bin", "romfs:/ngb/shader-recipes.bin"};
    // rc10.1: an optional VkPipelineCache seed (a console's own pipelines.bin, `ngb install --pipeline-seed`): private packages.
    o.pipeline_seeds = {root + "/cache/pipeline-seed.bin", "romfs:/ngb/pipeline-seed.bin"};
    {   // rc10.1: the saved graphics profile's quality before the prewarm (its MSAA is part of every pipeline); the session
        // applies the same profile later (apply_quality), so this changes nothing on screen.
        const settings::OperationMode om = appletGetOperationMode() == AppletOperationMode_Console ? settings::OperationMode::Docked
                                                                                                    : settings::OperationMode::Handheld;
        static gfx::NvQuality initial;   // start_vulkan reads it below
        initial = gfx::nv_quality_for(settings::resolve(settings::load_from_file(root + "/settings.toml").settings, om));
        o.initial_quality = &initial;
        ms("PREWARM_QUALITY", "msaa=" + std::to_string(initial.msaa) + " source=settings");
    }
    o.memory_sample = [](uint64_t rings, uint64_t targets, uint64_t textures) {
        mem::ledger().set(mem::Sub::Rings, rings);
        mem::ledger().set(mem::Sub::Targets, targets);
        mem::ledger().set(mem::Sub::Textures, textures);
    };
    o.memory_blocks_sample = [](uint64_t cmd, uint64_t data) {   // deko3d's own blocks (GpuBackend::memory_blocks)
        mem::ledger().set(mem::Sub::GpuCmd, cmd);
        mem::ledger().set(mem::Sub::GpuData, data);
    };
    std::string why = "presenter is not Vulkan";
    if (native) {
        if (gf->start_gpu(std::move(native), o, &why)) {
            ms("RENDERER", "kind=deko3d present=readback-framebuffer");
            return gf;
        }
        why = "deko3d: " + why;
    }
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
        d.eds1 = vk->eds1_enabled();   // NGB_PGRAPH_DYNSTATE (off by default)
        d.texture_bc = vk->texture_bc_enabled();   // MEM-7: rc4 left it false (tex_bc=0)
        vk->set_queue_lock(d.queue_lock);   // both sides lock only around queue calls (R-06)
        if (gf->start_vulkan(&d, o, &why)) {
            ms("RENDERER", "kind=vulkan shared-device=nxvk");
            ms("TEXTURE_BC", gf->texture_bc_status());   // decision: DXT as BC1-3 on the GPU or decoded on the CPU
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
    ms("RENDERER", "kind=cpu reason=" + why + (boot::GameFrames::vulkan_built() ? " build=vulkan" : " build=cpu"));
    return gf;
}

}  // namespace

int main(int argc, char** argv) {
    char version[64];
    ngb_version_string(version, sizeof version);
    const std::string argv0 = argc > 0 ? argv[0] : "";
    const std::string root = platform::root_from_argv0(argv0.c_str());
    // Installed as a title (the all-in-one NSP): mount its RomFS before anything opens game files, so
    // platform::game_dir() finds romfs:/game. In an NRO without a RomFS this fails and the files stay on the SD card.
    const Result romfs_rc = romfsInit();
    const bool romfs_mounted = R_SUCCEEDED(romfs_rc);
    // ADR 0041: NGB_* switches from <root>/ngb-env.txt before anything reads them (the console has no environment).
    const platform::EnvFileResult env_file = platform::load_env_file(root + "/ngb-env.txt");

    {   // First run on a flat layout: settings.toml is optional on the card, so write the defaults when absent.
        struct stat sb;
        const std::string sp = root + "/settings.toml";
        if (::stat(sp.c_str(), &sb) != 0) settings::save_to_file(sp, settings::Settings());
    }
    // boot-ui.log: append mode, one handle (boot_progress.cpp) for the milestones and the boot stages, each line
    // flushed and fsynced, so a hang can be read from the SD card. MilestoneLog keeps stdout and the debug output.
    platform::crash_context_set_build(version);
    {
        u64 tid = 0;
        if (R_SUCCEEDED(svcGetThreadId(&tid, CUR_THREAD_HANDLE))) platform::crash_context().main_tid.store(tid);
    }
    sw::MilestoneLog ml;
    // The NRO's folder first, the documented absolute path as the fallback (INSTALL.txt); the status goes to the diag
    // log below, so a card without boot-ui.log still says why.
    boot_progress_open_log((root + "/boot-ui.log").c_str(), (std::string(platform::kFallbackRoot) + "/boot-ui.log").c_str());
    boot_progress_set_stall_probe(&stall_probe);
    boot_progress_set(BootStage::Start, version);
    boot_progress_start_watchdog();
    static platform::DiagLog diag_log;   // logs/diag-NNN.txt, opened below
    auto milestone = [&](const char* n, const std::string& d = std::string()) {
        ml.emit(n, d);
        boot_progress_log_line(present::milestone_line(n, d).c_str());
        // Failure milestones double as crash lines in the diag log (no-ops until the log is registered below).
        if (!std::strcmp(n, "FAIL")) {
            platform::diag_crash("FAIL " + d);
            boot_progress_set(BootStage::Failed, d.c_str());
        }
        else if (!std::strcmp(n, "RENDERER_FALLBACK")) platform::diag_crash("renderer lost, recovered on CPU/framebuffer: " + d);
        else if (!std::strcmp(n, "MEM_BUDGET_OVER")) diag_log.append("EVENT MEM_BUDGET_OVER " + d);
        else if (!std::strcmp(n, "GAME_FILES_BAD")) diag_log.append("EVENT GAME_FILES_BAD " + boot::fold_reason(d));
    };
    if (romfs_mounted) milestone("GAME_FILES_SOURCE", platform::game_dir_override(root).empty() ? "sdcard (romfs has no game/)" : "romfs");
    else {   // expected for a plain NRO; on an installed title the game files then come from the SD card and may be missing
        char b[64];
        std::snprintf(b, sizeof b, "sdcard (romfsInit rc=0x%x)", (unsigned)romfs_rc);
        milestone("GAME_FILES_SOURCE", b);
    }
    if (env_file.found)   // keys only, never values
        milestone("ENV_FILE", "applied=" + std::to_string(env_file.applied) + " skipped=" + std::to_string(env_file.skipped) +
                                  (env_file.keys.empty() ? std::string() : " keys=" + env_file.keys));
    namespace ms = present::milestone;
    const int relaunches = boot::relaunch_count(argc, argv);
    ngb_boot_set_log_append(relaunches > 0);   // boot.log keeps the boot that asked for the relaunch
    milestone(ms::kStart, std::string(version) + " game-build relaunch=" + std::to_string(relaunches));
    // The relaunch-pending marker (relaunch.hpp): written before a chained start, removed by the start it led to. A start
    // without the argument that finds it means the chain was dropped.
    const std::string marker_path = boot::relaunch_marker_path(root);
    const boot::StartCheck start_chk = boot::start_check(relaunches, boot::relaunch_marker_exists(marker_path));
    if (start_chk != boot::StartCheck::Normal) {
        boot::remove_relaunch_marker(marker_path);   // consumed either way: the next start boots normally
        milestone(start_chk == boot::StartCheck::ChainOk ? "RELAUNCH_OK" : "RELAUNCH_CHAIN_FAILED",
                  "count=" + std::to_string(relaunches));
    }
    const bool chain_failed = start_chk == boot::StartCheck::ChainFailed;
    auto arm_marker = [&](int next_count) {
        milestone("RELAUNCH_MARKER", boot::write_relaunch_marker(marker_path, next_count) ? "written" : "write-failed");
    };

    // Session diagnostics (logs/diag-NNN.txt): aggregated in memory, written on a ~60 s tick, at exit and by the crash
    // hooks (abort, CPU exception, out of memory, device lost). Static: the exception handler may run until the process ends.
    const std::string diag_name = platform::diag_open_session(diag_log, root + "/logs");
    platform::diag_crash_register(&diag_log);
    platform::install_crash_hooks();
    platform::FrameStatsTable frame_stats;
    auto diag_note = [&](const std::string& s) { diag_log.append(s); };
    milestone("DIAG_LOG", diag_name.empty() ? "unavailable" : "logs/" + diag_name);
    diag_log.append("BOOT_UI_LOG " + boot_progress_log_status());

    sw::LibnxClockBackend clocks;   // opt-in overclock (ADR2-Q6): nothing is changed until the user picks a profile in the menu
    // Overclock diagnostics (read-only): libnx result codes and the read-back of the real CPU/GPU/EMC rates, in boot-ui.log and the diag file.
    clocks.set_log([&](const std::string& s) { milestone("OC_DIAG", s); diag_note("OC_DIAG " + s); });
    clocks.diag_snapshot("boot");
    auto op_mode = [] { return appletGetOperationMode() == AppletOperationMode_Console ? platform::OpMode::Docked : platform::OpMode::Handheld; };
    // rc10.1 clock leak (console rc10: run 2 booted at CPU 1785 / GPU 614, the rates run 1's profile left in clkrst): the clocks
    // as this process found them, against the documented rates of the apm configuration in force. A leaked domain goes back to
    // the official configuration's rate BEFORE the official request and the boot boost, so those stay the latest writes.
    uint32_t boot_hz[platform::kClockDomains] = {0, 0, 0};
    uint32_t boot_conf = 0;
    platform::ClockLeak clock_leak;
    {
        static const platform::ClockDomain kD[platform::kClockDomains] = {platform::ClockDomain::Cpu, platform::ClockDomain::Gpu, platform::ClockDomain::Emc};
        for (int i = 0; i < platform::kClockDomains; ++i)
            if (!clocks.get_hz(kD[i], &boot_hz[i])) boot_hz[i] = 0;
        platform::ClockSensors sn;
        if (clocks.read_sensors(&sn) && sn.apm_conf != -1) boot_conf = static_cast<uint32_t>(sn.apm_conf);
        platform::ClockBaseline at_boot = platform::official_baseline(boot_conf);
        // Unknown configuration: nothing above the mode's best official one can be ours to keep.
        if (!at_boot.valid()) at_boot = platform::official_baseline(platform::official_perf_candidates(op_mode()).ids[0]);
        clock_leak = platform::check_boot_leak(boot_hz, at_boot);
        if (clock_leak.leaked) {
            const std::string l = platform::clock_leak_line(clock_leak, boot_conf);
            milestone("OC_LEAK", l);
            diag_note(l);
            std::vector<std::string> lines;
            platform::restore_clocks(clocks, platform::official_baseline(platform::official_perf_candidates(op_mode()).ids[0]), "boot-leak",
                                     clock_leak.dom, &lines);
            for (const std::string& r : lines) { milestone("OC_RESTORE", r); diag_note(r); }
        }
    }
    // rc10: the official performance configuration and CPU boost (platform/perf_config.hpp), as commercial games request them:
    // the highest official configuration for the mode now (and after each dock change), FastLoad until the first game frame.
    sw::LibnxPerfBackend perf_be;
    platform::PerfController perf(perf_be, [&](const std::string& s) { milestone("PERF", s); diag_note(s); });
    const bool boost_ingame = [] { const char* e = std::getenv("NGB_BOOST_INGAME"); return e && e[0] == '1'; }();   // off by default
    perf.apply_official(op_mode(), "boot");
    // The stock every overclock restore goes back to: the accepted official configuration (never a read-back after our sets).
    platform::ClockBaseline clock_base = platform::choose_baseline(perf.config(), boot_hz, clock_leak, boot_conf);
    diag_note(std::string("OC_BASELINE where=boot source=") + clock_base.source + " cpu_mhz=" + std::to_string(clock_base.hz[0] / 1000000u) +
              " gpu_mhz=" + std::to_string(clock_base.hz[1] / 1000000u) + " emc_mhz=" + std::to_string(clock_base.hz[2] / 1000000u) +
              " leak=" + (clock_leak.leaked ? "1" : "0"));
    {
        platform::BoostInputs bin;
        bin.booting = true;
        bin.official_cpu_khz = perf.official_cpu_khz();
        perf.update_boost(bin);
    }
    clocks.diag_snapshot("perf-applied");
    platform::FocusRegain focus_regain;
    u64 perf_snap_t0 = now_ms();   // OC_CLOCKS again 2 s and 10 s after the boot request and after each mode change
    int perf_snap_next = 0;
    std::string perf_snap_tag = "boot";
    {   // Read-only platform facts for the overclock investigation: possible clock rates per module and the SoC.
        const char* pe = std::getenv("NGB_OC_PROBE");   // opt-in one-shot probe of CPU rates above 1785 MHz (sets, reads back, restores)
        sw::log_clock_platform([&](const std::string& s) { milestone("OC_DIAG", s); diag_note("OC_DIAG " + s); }, pe && pe[0] == '1');
    }
    diag_log.flush();

    // Core layout (R-05): this (main, presenter) thread goes on its core now; the render thread pins itself on its
    // first method, the boot thread is created on its core below.
    g_cores = choose_cores();
    {
        const Result pr = pin_current_thread(platform::ThreadRole::Presenter);
        char b[128];
        std::snprintf(b, sizeof b, "guest=%d render=%d presenter=%d pusher=%d relocated=%d shared=%d rc=0x%x",
                      g_cores.core[0], g_cores.core[1], g_cores.core[2], platform::pusher_core(g_cores), g_cores.relocated,
                      g_cores.shared, (unsigned)pr);
        milestone("THREAD_CORES", b);
    }

    // ---- What the guest needs at boot, all cheap and all before its thread exists: save folders, the memory plan, the
    // input bridge (the guest's vblank hook samples the pad), the game's language, the I/O worker's placement, the game
    // file check. Display, renderer and audio are not here: they come up in parallel with the guest (below).
    {
        char saves[512];
        const int src = ngb_boot_prepare_saves(argv0.c_str(), saves, sizeof saves);
        milestone(src == 0 ? "SAVE_PATHS" : "SAVE_PATHS_FAIL", saves);
        boot_progress_tick(src == 0 ? "save folders ready" : "save folders failed");
    }
    std::string budget_warning, budget_how;
    mem::BudgetPlan budget;
    {
        std::string how;
        budget = plan_memory(&how);
        budget_how = how;
        milestone("MEM_BUDGET", how);
        if (!budget.fits) {
            milestone("MEM_BUDGET_OVER", budget.error);
            budget_warning = budget.error + "\n\n";
        }
    }
    static platform::XboxPadBridge pad_bridge;   // static: the guest may read it until the process exits
    platform::set_pad_source(&pad_bridge);
    // Late input (ADR 0031): the guest's vblank hook samples the pad right before each vblank; the vblank is anchored
    // to the wall clock so the guest's 60 Hz is real time. Static: the guest thread may call them until the process exits.
    static sw::PadBackend pad;
    pad.init();
    static platform::InputPump pump(
        pad_bridge, [](platform::SwitchPadState& s) { pad.poll(s); return pad.connected(); }, &now_ns);
    // NV2A pusher thread (ADR 0033; the default since ASYNC-2, ADR 0041 amendment 3; NGB_PUSHER=sync turns it off):
    // the render core (never the guest's, platform::pusher_core), priority 0x2C, one above the renderer.
    ngb_boot_set_pusher_thread_hook([](void*) {
        pin_off_guest(platform::pusher_core(g_cores));
        svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kPusherThreadPriority);
    }, nullptr);
    ngb_boot_set_vblank_pacing(1, [](void* u) { static_cast<platform::InputPump*>(u)->on_guest_vblank(); }, &pump);
    // Optional skip_intro (default off, OPEN_QUESTIONS BOOT-SKIP): Start is held twice at fixed guest times, the two
    // presses a player makes to get past the game's notice screens and intro movie. Controller input only.
    // The press times come from the game layer through platform::intro_skip_schedule() (game_ngb.cpp); null = this game has none.
    const platform::IntroSkipSchedule* skip_schedule = platform::intro_skip_schedule();
    if (skip_schedule && settings::load_from_file(root + "/settings.toml").settings.general.skip_intro) {
        pad_bridge.set_start_inject([](void* ctx) {
            return static_cast<const platform::IntroSkipSchedule*>(ctx)->start_down(static_cast<std::int64_t>(ngb_boot_guest_ms()));
        }, const_cast<platform::IntroSkipSchedule*>(skip_schedule));
        milestone("SKIP_INTRO", "on first_ms=" + std::to_string(skip_schedule->first_ms) +
                                    " second_ms=" + std::to_string(skip_schedule->second_ms));
    }
    {
        std::string how;
        ngb_boot_set_xbox_language(game_xbox_language(root, &how));
        milestone("GAME_LANGUAGE", how);
    }
    // Widescreen (rc4: the key never reached the game, which always booted 4:3 and was stretched to 16:9). The profile in use at
    // launch decides what the game is told (XC_VIDEO, read once at boot) and so how the picture is presented for the whole run.
    bool widescreen_booted = false;
    {
        const settings::LoadResult lr = settings::load_from_file(root + "/settings.toml");
        const settings::GraphicsProfile& gp = settings::profile_for(lr.settings, to_settings(console_mode()));
        widescreen_booted = gp.widescreen;
        ngb_boot_set_xbox_video_flags(settings::xbox_video_flags(gp));
        milestone("VIDEO_FLAGS", std::string("widescreen=") + (gp.widescreen ? "1" : "0") + " xc_video=0x" +
                                     [&] { char h[16]; std::snprintf(h, sizeof h, "%X", settings::xbox_video_flags(gp)); return std::string(h); }());
    }
    ngb::kshim::io_thread_start_hook = &pin_io_worker;  // before the kernel exists
    ngb::dev::apu_vp_thread_start_hook = &pin_apu_vp;     // before the boot thread starts the voice processor
#if NGB_HAVE_PGRAPH_VK
    ngb::pgraph::compile_thread_start_hook = &pin_compile_worker;  // before the renderer opens
    ngb::pgraph::compile_urgent_thread_start_hook = &pin_urgent_compile;
#endif
    BootJob job;
    job.argv0 = argv0;
    Thread boot_thread;
    const int boot_core = g_cores.ideal(platform::ThreadRole::Guest);
    char game_msg[512] = {};
    boot_progress_set(BootStage::Files, "checking the game files");
    // A dropped chain skips the guest like a bad game file does: the setup-finished message, then exit (below).
    const bool game_bad = chain_failed || ngb_boot_check_game(argv0.c_str(), game_msg, sizeof game_msg) != 0;
    if (chain_failed) {
        std::snprintf(game_msg, sizeof game_msg, "%s", boot::kSetupDoneMessage);
        milestone("SETUP_DONE", boot::kSetupDoneMessage);
    }
    if (game_bad) {
        // Missing or truncated part, bad header or index: say so on the boot screen and in boot-ui.log, no game start.
        // A dropped chain is the setup-finished notice instead (not a failure).
        if (!chain_failed) milestone("GAME_FILES_BAD", game_msg);
        boot_progress_set(chain_failed ? BootStage::Done : BootStage::Failed, game_msg);
        std::snprintf(job.status, sizeof job.status, "%s", game_msg);
        job.rc = 2;
        job.done.store(true, std::memory_order_release);
    }
    // ---- The guest boot thread starts now, before the display, the renderer and the audio engine (BOOT_TIME.md section
    // 11). Their cost on the console (libnx, the NXVK device, the pipeline-cache load, audout) overlaps the guest's XBE
    // load, kernel, scheduler and first code. The guest waits (bounded, logged "WAIT ready-gate") only where it first
    // needs a service: the renderer at the first push-buffer kick, the audio engine at the first audio frame.
    if (!game_bad) ngb_boot_gates_arm();
    const u64 overlap_t0 = now_ms();
    Result thread_rc = 0;   // logged when the thread cannot be created or started (resource limit, core, stack)
    bool threaded = false;
    if (!game_bad) {
        thread_rc = threadCreate(&boot_thread, boot_thread_main, &job, nullptr, kBootStack, 0x2C, boot_core >= 0 ? boot_core : -2);
        if (R_SUCCEEDED(thread_rc)) {
            thread_rc = threadStart(&boot_thread);
            threaded = R_SUCCEEDED(thread_rc);
        }
    }
    if (!threaded && !game_bad) {
        char why[96];
        std::snprintf(why, sizeof why, "boot-thread rc=0x%x core=%d stack=%zu", (unsigned)thread_rc, boot_core, kBootStack);
        milestone(ms::kFail, why);
        diag_log.flush();
        ngb_boot_gate_unavailable(NGB_GATE_RENDERER);
        ngb_boot_gate_unavailable(NGB_GATE_AUDIO);
        ml.close();
        return console_fallback(argc, argv, version);
    }
    if (threaded) milestone("BOOT_THREAD", "started before display, renderer and audio");
    // Self-profiler: off unless settings.toml has [general] profile = true or a file named `profile` sits next to the NRO
    // (its text may say hz=NNN). A sampling thread on the presenter's core at priority 0x2A (above audio: it runs about
    // 10 us per tick and sleeps otherwise, so it is never starved). PROF/HOT/WORST lines go to the diag log every 10 s.
    std::unique_ptr<ngb::prof::Profiler> profiler;
    std::unique_ptr<ngb::prof::Sampler> sampler;
    std::unique_ptr<ngb::etrace::Watchdog> stall_watch;
    if (threaded) {
        const settings::General pg = settings::load_from_file(root + "/settings.toml").settings.general;
        struct stat psb;
        const std::string pfile = root + "/profile";
        const bool has_file = ::stat(pfile.c_str(), &psb) == 0;
        if (pg.profile || has_file) {
            ngb::prof::Config pc;
            pc.hz = static_cast<unsigned>(pg.profile_hz);
            if (has_file) {
                char txt[64] = {};
                if (FILE* f = std::fopen(pfile.c_str(), "r")) {
                    const size_t n = std::fread(txt, 1, sizeof txt - 1, f);
                    txt[n] = 0;
                    std::fclose(f);
                    if (const char* h = std::strstr(txt, "hz=")) pc.hz = static_cast<unsigned>(std::atoi(h + 3) > 0 ? std::atoi(h + 3) : 500);
                }
            }
            profiler.reset(new ngb::prof::Profiler(pc));
            sampler.reset(new ngb::prof::Sampler(*profiler, nx_pc_source(boot_thread.handle), [] {
                const int core = platform::audio_core(g_cores);
                if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
                svcSetThreadPriority(CUR_THREAD_HANDLE, platform::kProfilerThreadPriority);
            }));
            sampler->set_render_source(nx_render_pc_source());
            // RC12 event trace and the 100 ms stall watchdog ride on the profiler toggle: the rings are allocated here
            // (8 MiB, once), the watchdog runs on the sampler thread, STALL_* lines go to the diag log with PROF.
            // NGB_EVENT_TRACE=0 keeps the profiler without them (A/B of the trace's own cost).
            const char* et = std::getenv("NGB_EVENT_TRACE");
            if (!(et && et[0] == '0') && ngb::etrace::enable()) {
                g_trace_guest_thread = boot_thread.handle;
                ngb::etrace::g_guest_cpu_ns.store(&trace_guest_cpu_ns, std::memory_order_release);
                stall_watch.reset(new ngb::etrace::Watchdog());
                ngb::etrace::Watchdog* w = stall_watch.get();
                sampler->set_tick_hook([w](std::int64_t t, std::uint32_t pc) { w->feed(ngb::etrace::sample_now(t, pc)); });
            }
            const bool started = sampler->start();
            milestone("PROFILER", std::string(started ? "on" : "thread failed") + " hz=" + std::to_string(profiler->config().hz) +
                                      (has_file ? " (profile file)" : " (settings)"));
            diag_note(std::string("PROF_START ") + (started ? "on" : "failed") + " hz=" + std::to_string(profiler->config().hz));
            if (started && stall_watch) diag_note("EVENT_TRACE on rings=16x16384 stall_ms=100");
            if (!started) { sampler.reset(); profiler.reset(); stall_watch.reset(); ngb::etrace::disable(); }
        }
    }
    auto prof_flush = [&] {
        if (!profiler) return;
        const std::string s = profiler->take_output();
        if (!s.empty()) diag_note(s);
        if (stall_watch) {
            const std::string st = stall_watch->take_output();
            if (!st.empty()) diag_note(st);
        }
    };
    auto services_failed = [&](const char* why) {   // the guest must never wait for a service that will not come
        ngb_boot_gate_unavailable(NGB_GATE_RENDERER);
        ngb_boot_gate_unavailable(NGB_GATE_AUDIO);
        milestone("GATES_RELEASED", why);
    };

    boot_progress_set_background(BootStage::Graphics, "opening the display");
    sw::DisplayStack display;
    present::OutputMode mode = console_mode();
    // The GPU backend (RC12 spec 7.4, RC13 Renderer row): the built-in default is Vulkan on NXVK. deko3d is used when
    // NGB_GFX_BACKEND=deko3d (ngb-env.txt, Lab) or, with no variable, settings.toml's general.renderer asks for it, and it
    // opens (platform::decide_renderer also covers the crash-loop guard). deko3d is opened first and alone: when it fails it
    // is closed again and the display opens on NXVK as if it had not been asked for (GFX_BACKEND says so). With the default
    // nothing here runs or logs. If the built-in default ever changes, this comment and Lab's "Default" entry (which only
    // removes the NGB_GFX_BACKEND line: the setting decides again) are the places to update.
    // Self-test chain (RC13, src/platform/selftest_session.hpp): everything below is OFF unless ngb-env.txt has NGB_SELFTEST=1.
    // begin() picks this launch's mode and sets its env (NGB_GFX_BACKEND, ...), so it runs before the backend is chosen. Static: the
    // render thread may still call it while main returns.
#if NGB_HAVE_DEKO3D
    static platform::selftest::BuildHost st_host(true);
#else
    static platform::selftest::BuildHost st_host(false);
#endif
    static platform::selftest::StdioSessionIo st_io;
    static platform::selftest::Session st_session(platform::selftest::config_from([](const char* k) { return std::getenv(k); }),
                                                  platform::selftest::default_modes(), st_host, st_io, root + "/selftest");
    bool st_on = false;
    {
        ::mkdir((root + "/selftest").c_str(), 0777);
        st_session.set_route_fallback("romfs:/ngb/test/route.txt");   // the package's own route when the card has none
        st_on = st_session.begin(static_cast<std::int64_t>(now_ms()));
        if (!st_on && st_session.chain_done()) {   // every mode ran: the next start is a normal one, no hand clean-up
            env_file_clear(root + "/ngb-env.txt", {"NGB_SELFTEST", "NGB_SELFTEST_MODES", "NGB_SELFTEST_FLIPS", "NGB_SELFTEST_MODE_MS"});
            milestone("SELFTEST", "chain=done env=cleared");
        }
        if (st_on) {
            setenv("NGB_PUSHER", "sync", 0);   // deterministic pusher unless the file chose one (ADR 0033)
            g_selftest = &st_session;
            milestone("SELFTEST", "mode=" + st_session.mode_id());
        }
    }
    bool st_ended = false;
    if (st_on && st_session.has_route())   // self-test route (after the session exists; the bridge is only published from this thread, later in the main loop): its scripted pad merged into the real one (never while the menu is open)
        pad_bridge.set_pad_inject([](void* u, int port) {
            return static_cast<platform::selftest::Session*>(u)->pad(static_cast<unsigned>(port), static_cast<std::int64_t>(ngb_boot_guest_ms()));
        }, &st_session);
    std::unique_ptr<pgraph::GpuBackend> native_gpu;
#if NGB_HAVE_DEKO3D
    const bool dk_built = true;
#else
    const bool dk_built = false;
#endif
    // RC13 Renderer row: settings.toml (general.renderer) chooses the backend unless NGB_GFX_BACKEND is set (an explicit test
    // override: no guard, no settings rewrite). deko3d from the settings is guarded: a marker lives from here to the first game
    // frame; a launch that finds it knows the last deko3d launch ended early and goes back to Vulkan (settings rewritten, a
    // notice in the menu). A deko3d that cannot open does the same.
    const char* env_backend = std::getenv("NGB_GFX_BACKEND");
    const bool backend_forced = env_backend && *env_backend;
    platform::RendererGuard renderer_guard(root + "/settings.toml.renderer-active");
    bool renderer_fell_back = false;
    auto renderer_fall_back = [&](const std::string& why) {
        renderer_fell_back = true;
        std::string err;
        if (!settings::fall_back_to_vulkan(root + "/settings.toml", &err)) milestone("GFX_BACKEND", "settings not rewritten: " + err);
        milestone("GFX_BACKEND", "requested=deko3d fallback=vulkan reason=\"" + why + "\" source=settings");
    };
    {
        const bool settings_deko3d =
            settings::load_from_file(root + "/settings.toml").settings.general.renderer == settings::RendererBackend::Deko3d;
        // The crash-loop guard covers deko3d however it was asked for (setting or the NGB_GFX_BACKEND override): see decide_renderer.
        const platform::RendererDecision rd = platform::decide_renderer(env_backend, settings_deko3d, renderer_guard.marker_present());
        if (rd.consume_marker) renderer_guard.previous_launch_crashed();
        if (rd.fell_back) {
            if (rd.env_ignored) {
                renderer_fell_back = true;   // the menu notice too
                milestone("GFX_BACKEND", "requested=deko3d fallback=vulkan reason=\"the last deko3d launch ended before the first game frame\" "
                                         "source=env NGB_GFX_BACKEND ignored for this boot (remove the line or set Lab > Renderer to Default)");
            } else
                renderer_fall_back("the last deko3d launch ended before the first game frame");
        }
        const pgraph::GpuBackendChoice choice =
            pgraph::choose_gpu_backend(rd.deko3d ? "deko3d" : (backend_forced && !rd.env_ignored && !rd.fell_back) ? env_backend : nullptr, dk_built);
        if (rd.guarded && choice.kind == pgraph::GpuBackendKind::Deko3d) renderer_guard.arm();
        const char* ff = std::getenv("NGB_GFX_DEKO3D_FAIL");
        // Lab "deko3d forced fallback test" is one launch: its two lines leave ngb-env.txt as soon as this start has read them.
        if (ff && ff[0] == '1' && !st_on) env_file_clear(root + "/ngb-env.txt", {"NGB_GFX_DEKO3D_FAIL", "NGB_GFX_BACKEND"});
        std::string line;
        native_gpu = pgraph::open_native_backend(choice, ff && ff[0] == '1', [&](std::string* err) -> std::unique_ptr<pgraph::GpuBackend> {
#if NGB_HAVE_DEKO3D
            auto dk = std::make_unique<sw::DkNvRenderer>();
            if (!dk->open()) {
                *err = dk->error();
                return nullptr;   // ~DkNvRenderer closes what open() left
            }
            // Specialised combiners built with the package (gen-combiner-dksh-pack.py); without a pack the uber
            // combiner draws everything.
            std::size_t programs = 0;
            for (const std::string& p : {root + "/cache/combiner-pack-dk.bin", std::string("romfs:/ngb/combiner-pack-dk.bin")})
                if (!programs) programs = dk->load_combiner_pack(p.c_str());
            milestone("GFX_DEKO3D", "device=open combiner_programs=" + std::to_string(programs) +
                                      " scratch_per_warp=" + std::to_string(dk->scratch_per_warp()) +
                                      " queue_mb=" + std::to_string((dk->queue_bytes() + (1u << 19)) >> 20) +
                                      " device_mb=" + std::to_string((dk->device_bytes() + (1u << 19)) >> 20) +
                                      " cmd_mb=" + std::to_string(sw::DkNvRenderer::kCmdBytes >> 20));
            return dk;
#else
            *err = "not built in";
            return nullptr;
#endif
        }, &line);
        if (!line.empty()) milestone("GFX_BACKEND", line);
        if (rd.guarded && !native_gpu) {   // not built in, or the open failed (open_native_backend already fell back at runtime)
            renderer_guard.disarm();
            renderer_fall_back("deko3d did not start");
        }
        if (st_on) st_session.on_backend(line);   // M0 checks the fallback with it (also when the line is empty)
    }
    present::Presenter* active =
        display.open(mode, [&](const char* n, const std::string& d) { milestone(n, d); }, native_gpu != nullptr);
    if (!active) {
        milestone(ms::kFail, "display-open, console fallback");
        services_failed("display-open failed");
        ml.close();
        return console_fallback(argc, argv, version, threaded ? &job : nullptr);
    }
    present::Presenter* pres = active;   // R-06 may switch it to the framebuffer presenter mid-run
#if NGB_HAVE_DEKO3D
    // RC13: with the deko3d renderer the presenter that records on its device replaces the framebuffer one (zero-copy present).
    // Either factory returning null keeps the framebuffer presenter: nothing else changes. Before the renderer starts, so its
    // snapshot path is chosen with the consumer active.
    if (native_gpu) {
        if (present::Presenter* dk = display.open_deko3d(static_cast<sw::DkNvRenderer&>(*native_gpu), nwindowGetDefault(), mode,
                                                         [&](const char* n, const std::string& d) { milestone(n, d); }))
            pres = dk;
        else {
            milestone(ms::kFail, "display-open after deko3d, console fallback");
            ml.close();
            return console_fallback(argc, argv, version, threaded ? &job : nullptr);
        }
    }
#endif
    milestone(ms::kDisplayOk, std::string("backend=") + pres->backend_name() + " guest_ms=" + std::to_string(ngb_boot_guest_ms()));
    // Fresh card: the first process only formats the title's cache partition and asks to reboot into itself (about 7 ms
    // of guest time in). The guest is long done by now (the display took far longer), so the renderer and audio would be
    // set up for nothing: relaunch from here (BOOT_TIME.md section 10 rank 1, now free with the overlap).
    if (threaded && job.done.load(std::memory_order_acquire) && ngb_boot_relaunch_requested() &&
        boot::should_relaunch(true, relaunches) && set_next_load_self(argv0, relaunches)) {
        milestone("BOOT_DONE", "rc=" + std::to_string(job.rc));
        milestone("RELAUNCH", "count=" + std::to_string(relaunches + 1) + " early=1 renderer and audio skipped");
        arm_marker(relaunches + 1);
        {   // Say so on the (black) boot screen for a few seconds before chaining.
            present::BootInfo notice;
            notice.banner = boot::kRelaunchMessage;
            overlay::DrawList ndl;
            const u64 shown0 = now_ms();
            milestone("RELAUNCH_NOTICE", "ms=" + std::to_string(boot::kRelaunchShowMs) + " early=1");
            while (appletMainLoop() && now_ms() - shown0 < boot::kRelaunchShowMs) {
                ndl.clear();
                present::build_boot_view(ndl, pres->extent(), notice, present::BootView::Notice);
                if (!pres->present(ndl, present::kBootClear)) break;
                svcSleepThread(16'000'000);
            }
        }
        run_bounded([&] { pres->close(); }, boot::kJoinBudgetMs);
        {   // rc10.1: stock state before the chained start (no profile can be on yet; the boost and any leftover are undone).
            platform::BoostInputs bin;
            bin.failed = true;
            perf.update_boost(bin);
            perf.apply_official(op_mode(), "relaunch");
            std::vector<std::string> lines;
            platform::restore_clocks(clocks, clock_base, "relaunch", nullptr, &lines);
            for (const std::string& r : lines) { milestone("OC_RESTORE", r); diag_note(r); }
        }
        ngb_boot_runtime_exit();
        diag_log.close();
        ml.close();
        boot_progress_stop();
        return 0;
    }
    // The renderer: its tap goes to the NV2A model; the guest picks it up at its first kick (ready gate), not when it
    // attaches guest RAM. A guest that already gave up waiting (30 s budget) is not handed a half-ready tap.
    boot_progress_tick("starting the renderer");
    boot::GameFrames& frames = *start_renderer(display, milestone, budget.caps.targets, budget.caps.textures, root, std::move(native_gpu));
    g_frames.store(&frames, std::memory_order_release);
    {   // rc10.1: did the shipped pipeline-cache seed load (first launch), or was it rejected (other driver build)?
        const std::string seed = std::string("status=") + frames.pipeline_seed_status() +
                                 " cache_bytes=" + std::to_string(frames.pipeline_cache_bytes());
        milestone("PIPELINE_CACHE_SEED", seed);
        diag_note("PIPELINE_CACHE_SEED " + seed);
    }
    boot_progress_tick((std::string("renderer ") + boot::GameFrames::kind_name(frames.kind())).c_str());
#if NGB_HAVE_PGRAPH_VK
    {   // rc10 first-launch shader prewarm (NGB_PREWARM_PHASE=0 in ngb-env.txt turns the screen off): every recipe not yet
        // built on this console is compiled now, on every core but the guest's, before the guest's first draw (it waits at
        // the renderer gate, held so its 30 s budget does not run out). B or + skips at once: the rest is built while the
        // game runs, as before. What is built is recorded (prewarmed.bin) so a later launch resumes.
        const char* pe = std::getenv("NGB_PREWARM_PHASE");
        const bool phase_on = !(pe && pe[0] == '0');
        const std::size_t n = phase_on ? frames.begin_prewarm_phase(prewarm_helpers(), &pin_prewarm_helper) : 0;
        if (n > 0) {
            ngb_boot_gate_hold(1);
            boot::GameFrames::PrewarmPhase ph = frames.prewarm_phase();
            milestone("PREWARM_START", "recipes=" + std::to_string(ph.recipes) + " builds=" + std::to_string(ph.total) +
                                           " resumed=" + std::to_string(ph.recipes_resumed) + " shipped=" + std::to_string(ph.shipped) +
                                           " threads=" + std::to_string(ph.threads));
            bool skipped = false, skip_armed = false;
            overlay::DrawList pdl;
            const u64 phase_t0 = now_ms();
            bool phase_clocks = false;
            while (appletMainLoop()) {
                ph = frames.prewarm_phase();
                if (ph.finished) break;
                if (!phase_clocks && now_ms() - phase_t0 >= 2000) {   // rc10.1: is the FastLoad boost in effect while compiling?
                    phase_clocks = true;
                    clocks.diag_snapshot(("prewarm+2s boost=" + std::string(platform::cpu_boost_name(perf.boost()))).c_str());
                }
                bool connected = false;
                const platform::SwitchPadState ps = pump.latest(20'000'000, &connected);
                const bool down = (ps.buttons & (platform::SW_B | platform::SW_PLUS)) != 0;
                if (down && skip_armed) {   // a fresh press (one held from before the screen does not count)
                    skipped = true;
                    break;
                }
                if (!down) skip_armed = true;
                present::ShaderPrewarmView v;
                v.done = ph.done;
                v.total = ph.total;
                v.eta_ms = static_cast<std::uint64_t>(ph.eta_ms);
                v.measuring = ph.done < 4;
                pdl.clear();
                present::build_shader_prewarm(pdl, pres->extent(), v);
                if (!pres->present(pdl, present::kBootClear)) svcSleepThread(16'000'000);
            }
            frames.end_prewarm_phase(skipped);
            ph = frames.prewarm_phase();
            ngb_boot_gate_hold(0);
            char b[320];
            std::snprintf(b, sizeof b,
                          "PREWARM total=%llu done=%llu ms=%.0f build_ms=%.1f per_build_ms=%.1f recipes=%llu resumed=%llu "
                          "shipped=%llu threads=%u skipped=%d",
                          (unsigned long long)ph.total, (unsigned long long)ph.done, ph.elapsed_ms, ph.build_ms,
                          ph.done ? ph.build_ms / static_cast<double>(ph.done) : 0.0, (unsigned long long)ph.recipes,
                          (unsigned long long)ph.recipes_resumed, (unsigned long long)ph.shipped, ph.threads, skipped ? 1 : 0);
            milestone("PREWARM", b + 8);
            diag_note(b);
        }
    }
#endif
    if (ngb_boot_gate_state(NGB_GATE_RENDERER) != 3) {
        frames.install();
        ngb_boot_gate_open(NGB_GATE_RENDERER);
    } else {
        milestone("GATE_LATE", "renderer ready after the guest gave up waiting: not installed, the guest runs without it");
    }
    // Audio: the APU picks the voice tap up at its first voice-processor frame (ready gate).
    static GameAudio audio;   // static: the guest may report voices until the process exits
    {
        boot_progress_set_background(BootStage::Audio, "starting audio");
        std::string how;
        const settings::Settings boot_st = settings::load_from_file(root + "/settings.toml").settings;
        audio.gain.set_percent(boot_st.audio.master_volume);   // before the first sample
        const bool ok = audio.start(&how);
        audio.set_room_reverb(boot_st.audio.room_reverb);
        if (audio.room_reverb) how += ", room reverb on";
        milestone(ok ? "AUDIO" : "AUDIO_FAIL", how);
        boot_progress_tick(ok ? "audio running" : "audio failed, continuing without sound");
        if (ok) ngb_boot_gate_open(NGB_GATE_AUDIO);
        else ngb_boot_gate_unavailable(NGB_GATE_AUDIO);
    }
    milestone("SERVICES_UP", "display+renderer+audio ready " + std::to_string(now_ms() - overlap_t0) +
                                 " ms after the guest thread started, guest_ms=" + std::to_string(ngb_boot_guest_ms()) +
                                 " gpu_gate=" + std::to_string(ngb_boot_gate_state(NGB_GATE_RENDERER)) +
                                 " audio_gate=" + std::to_string(ngb_boot_gate_state(NGB_GATE_AUDIO)));

    overlay::SessionConfig sc;
    sc.build_id = version;
    sc.settings_path = root + "/settings.toml";
    sc.mode = to_settings(mode);
    sc.caps.two_tick = true;   // ADR 0040: the game-speed controller forces the title's 2-tick mode ("30 (full speed)")
    sc.allow_exit = true;   // Exit entry in the menu, '+'+'-' hold, boot abort (src/platform/quit_policy.hpp); a short '+' never quits
    sc.renderer_fell_back = renderer_fell_back;
    bool restart_wanted = false;   // the Renderer row's "Save and restart": chain-load this NRO after the normal exit
    sc.restart = [&restart_wanted] {
        restart_wanted = true;
        return static_cast<bool>(envHasNextLoad());
    };
    sc.caps.renderer_choice = dk_built;   // the Renderer row only where deko3d is built in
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
    sc.clock_backend = clocks.ok() ? &clocks : nullptr;   // constructed right after the diag log opened (above)
    overlay::Session session(sc);
    if (session.boot_safe_mode()) diag_note("BOOT_SAFE graphics reset to defaults: two launches in a row ended before the first game frame (old file: settings.toml.crashed)");
    sw::ClockFocusGuard clock_guard;  // sleep / HOME / exit request: stock clocks
    session.set_clock_baseline(clock_base);
    session.set_cpu_boost(perf.boost() == platform::CpuBoost::FastLoad);
    g_oc_diag = &diag_log;            // OC_RESTORE lines of the applet hook, abort and crash paths
    // RC13 Cheats (docs/architecture/CHEATS.md). Off at every launch: the engine is made once the game image is known, with the rows
    // of the user's own <root>/cheats.toml for it; the master switch starts off and is never stored. Applied through the guest
    // memory window; while any cheat has been applied and "block saves" is on, the kshim gate makes the save folders read-only.
    const cheats::Table cheat_table = cheats::load_file(root + "/cheats.toml");
    for (const std::string& w : cheat_table.warnings) milestone("CHEATS", "table warning: " + w);
    static cheats::FnPatcher cheat_patcher([](std::uint32_t va, std::uint32_t len) { return ngb_boot_guest_ptr(va, len); });
    std::unique_ptr<cheats::Engine> cheat_engine;
    bool cheat_gate_on = false;
    auto cheat_sync = [&] {   // the save gate and the badge follow the engine (any change of master, rows or the preference)
        const bool block = cheat_engine && cheat_engine->save_blocked(session.applied().cheats.block_saves);
        if (block != cheat_gate_on) {
            cheat_gate_on = block;
            ngb_boot_set_saves_blocked(block ? 1 : 0);
            milestone("CHEATS", block ? "saves blocked (a cheat was applied)" : "saves unblocked");
        }
        session.set_cheat_badge(cheat_engine && cheat_engine->active_count() > 0);
    };
    session.menu().hooks.cheat_master = [&](bool on) {
        if (!cheat_engine) return false;
        const bool ok = cheat_engine->set_master(on);
        milestone("CHEATS", std::string("master=") + (on ? "on" : "off") + " active=" + std::to_string(cheat_engine->active_count()));
        cheat_sync();
        return ok;
    };
    session.menu().hooks.cheat_row = [&](int i, bool on) {
        if (!cheat_engine) return false;
        const bool ok = cheat_engine->set_row(static_cast<std::size_t>(i), on);
        cheat_sync();
        return ok;
    };
    platform::overclock_set_restore_log([](const std::string& l) { if (g_oc_diag) g_oc_diag->crash(l); });
    // After apm accepted another official configuration (dock change, focus back): that configuration is the stock now.
    auto rebase = [&](const char* where) {
        const platform::ClockBaseline b = platform::official_baseline(perf.config());
        if (!b.valid()) return;
        clock_base = b;
        session.set_clock_baseline(b);
        diag_note(std::string("OC_BASELINE where=") + where + " source=official cpu_mhz=" + std::to_string(b.hz[0] / 1000000u) +
                  " gpu_mhz=" + std::to_string(b.hz[1] / 1000000u) + " emc_mhz=" + std::to_string(b.hz[2] / 1000000u));
    };
    session.on_saved = [&](const std::string& p) { milestone(ms::kSettingsSaved, "path=" + p); };
    std::function<std::string()> capture_state;   // Lab capture context (preset, dock, overclock); set once preset_label / oc_name exist; main thread only
    {   // Settings > Experiments (Lab tab): the A/B switches of ngb-env.txt and Export logs (src/platform/env_edit.hpp, log_bundle.hpp).
        std::vector<std::string> launch;
        for (const overlay::Experiment& e : overlay::experiments()) {
            launch.emplace_back(overlay::experiment_launch_value(e, [](const char* k) { return std::getenv(k); }));
        }
        session.menu().set_experiment_values(launch);
        const std::string env_path = root + "/ngb-env.txt";
        session.menu().hooks.experiment = [&, env_path](const std::string& key, const std::string& value, bool live, std::string* err) {
            platform::PosixFileOps fs;
            if (!platform::env_file_set(fs, env_path, key, value, err)) {
                diag_note("EXPERIMENT_FAIL key=" + key + " reason=" + (err ? *err : std::string()));
                return false;
            }
            if (key == "NGB_SELFTEST") {   // a new or cancelled chain starts from a clean state file
                platform::PosixFileOps sfs;
                platform::save_atomic(sfs, root + "/selftest/state.txt", reinterpret_cast<const std::uint8_t*>(""), 0);
            }
            if (live && key == "NGB_APU_REVERB") {
                audio.reverb_ab_set = true;
                audio.reverb_ab_live = value;
                audio.set_room_reverb(session.applied().audio.room_reverb);
            }
            diag_note("EXPERIMENT key=" + key + " value=" + (value.empty() ? std::string("default") : value) +
                      (live ? " applied=now" : " applied=restart"));
            return true;
        };
        session.menu().hooks.export_logs = [&](std::string* r) {
            diag_log.flush();   // the newest counters go into the bundle
            char stamp[32];
            const std::time_t t = std::time(nullptr);
            std::tm tmv{};
            if (localtime_r(&t, &tmv)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv);
            else std::snprintf(stamp, sizeof stamp, "%llu", static_cast<unsigned long long>(t));
            platform::PosixFileOps fs;
            std::string path, err;
            const bool ok = platform::export_logs(fs, root, stamp, std::string("ngb-switch logs ") + version + " exported " + stamp,
                                                  &path, &err);
            *r = ok ? path : err;
            diag_note(ok ? "LOGS_EXPORTED path=" + path : "LOGS_EXPORT_FAIL reason=" + err);
            return ok;
        };
#if NGB_HAVE_DEKO3D
        {   // Lab "Replay check" / "Probe check" (RC13 console visit, src/switch/dktest/dk_selftest.hpp): each opens its own offscreen deko3d
            // device, writes its log under <root>/logs and blocks until done, with the Lab menu open (the game is paused).
            // Captures: the card's <root>/captures when it exists, else the package's romfs:/ngb/test/captures; the combiner pack likewise.
            auto exists = [](const std::string& p) { struct stat sb; return ::stat(p.c_str(), &sb) == 0; };
            session.menu().hooks.replay_check = [&, exists](std::string* d) {
                ::mkdir((root + "/logs").c_str(), 0777);
                const std::string caps = exists(root + "/captures") ? root + "/captures" : std::string("romfs:/ngb/test/captures");
                const std::string pack = exists(root + "/cache/combiner-pack-dk.bin") ? root + "/cache/combiner-pack-dk.bin"
                                                                                       : std::string("romfs:/ngb/combiner-pack-dk.bin");
                const sw::dktest::ReplaySummary r = sw::dktest::run_replay(caps, root + "/logs/dkreplay.log", pack);
                *d = r.opened ? std::to_string(r.passed) + "/" + std::to_string(r.captures) + " frames" + (r.fatal ? ", device error" : "")
                              : "deko3d did not open: " + r.error;
                diag_note("DKREPLAY_CHECK pass=" + std::to_string(r.pass ? 1 : 0) + " captures=" + std::to_string(r.captures) +
                          " passed=" + std::to_string(r.passed) + " programs=" + std::to_string(r.combiner_programs) +
                          " fatal=" + std::to_string(r.fatal ? 1 : 0));
                return r.pass;
            };
            session.menu().hooks.probe_check = [&](std::string* d) {
                ::mkdir((root + "/logs").c_str(), 0777);
                const sw::dktest::ProbeSummary r = sw::dktest::run_probe(root + "/logs/dkprobe.log");
                if (!r.opened) *d = "deko3d did not open: " + r.error;
                else if (r.pass) *d = "winding, depth, no-vb, ts_unit ok";
                else {
                    *d = "failed:";
                    if (!r.winding) *d += " winding";
                    if (!r.depth_tex) *d += " depth_tex";
                    if (!r.no_vb) *d += " no_vb";
                    if (!r.ts_unit) *d += " ts_unit";
                    if (r.fatal) *d += " (device error)";
                }
                diag_note("DKPROBE_CHECK pass=" + std::to_string(r.pass ? 1 : 0) + " winding=" + std::to_string(r.winding ? 1 : 0) +
                          " depth_tex=" + std::to_string(r.depth_tex ? 1 : 0) + " no_vb=" + std::to_string(r.no_vb ? 1 : 0) +
                          " ts_unit=" + std::to_string(r.ts_unit ? 1 : 0) + " fatal=" + std::to_string(r.fatal ? 1 : 0));
                return r.pass;
            };
        }
#endif
        // Lab "Capture next frame" (RENDERER.md 16.4): the frame after the menu closes goes to
        // <root>/capture/frame-<stamp>.ngbcap.zst. The file holds game data (guest RAM): it stays on the SD card.
        session.menu().hooks.capture_frame = [&](std::string* r) {
            const std::string dir = root + "/capture";
            if (::mkdir(dir.c_str(), 0777) != 0 && errno != EEXIST) {
                *r = "cannot create " + dir;
                return false;
            }
            char stamp[32];
            const std::time_t t = std::time(nullptr);
            std::tm tmv{};
            if (localtime_r(&t, &tmv)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv);
            else std::snprintf(stamp, sizeof stamp, "%llu", static_cast<unsigned long long>(t));
            const std::string path = dir + "/frame-" + stamp + ".ngbcap.zst";
            if (capture_state) { frames.set_capture_context([s = capture_state()] { return s; }); }   // snapshot on this thread
            const bool ok = frames.arm_capture(path, std::string("ngb-switch ") + version + " " + stamp + " renderer=" +
                                                         boot::GameFrames::kind_name(frames.kind()));
            *r = ok ? path : "a capture is pending or the renderer is not running";
            diag_note(ok ? "CAPTURE_ARMED path=" + path : "CAPTURE_FAIL reason=" + *r);
            return ok;
        };
    }
    // OC-2: apply / re-assert / failure lines with stock, target and effective (read-back) MHz.
    session.on_overclock_event = [&](const std::string& l) { milestone("OC_EVENT", l); diag_note(l); };
    // F2: the renderer's quality follows the active graphics profile (internal resolution as a scale of the title's
    // 480-line surface, anisotropic filtering). Applied by the render thread at the next flip.
    // Dynamic resolution (docs/perf/QUALITY_KNOBS.md section 4): the preset's scale is the ceiling and the measured GPU ms
    // per flip picks a lower step when the GPU is over the frame budget, never below 1.0 (native). On by default since rc7
    // (DECISIONS_LOG 2026-12-19); NGB_DYN_RES=0 in ngb-env.txt keeps the preset's scale fixed.
    const bool dyn_res_on = [] { const char* e = std::getenv("NGB_DYN_RES"); return !(e && e[0] == '0'); }();
    // rc10.1: per-preset floor and start, budget capped by the GPU knee (gfx::dyn_res_plan_for). NGB_DYN_RES_LEGACY=1 is the
    // rc10 controller (start at the ceiling, floor 1.0, 1000 / fps cap); NGB_DYN_RES_KNEE_MS moves the knee (0 = no cap).
    const bool dyn_res_legacy = [] { const char* e = std::getenv("NGB_DYN_RES_LEGACY"); return e && e[0] == '1'; }();
    // rc11c (default on, supervisor 2026-12-23): dynamic resolution also steps down while the render thread waits on the
    // GPU fence gfx::kDynResFenceMs per flip (gfx::DynResConfig::fence_at_ms). NGB_DYN_RES_FENCE_MS=<ms> moves it, =0 is
    // off (rc11b). NGB_DYN_RES_HEADROOM=0 restores the rc11b thresholds (step down at 95 % of the budget, no panic step).
    const double dyn_res_fence = [] {
        const char* e = std::getenv("NGB_DYN_RES_FENCE_MS");
        const double v = e ? std::atof(e) : gfx::kDynResFenceMs;
        return v > 0 ? v : 0.0;
    }();
    const bool dyn_res_headroom = [] { const char* e = std::getenv("NGB_DYN_RES_HEADROOM"); return !(e && e[0] == '0'); }();
    const double dyn_res_knee = [] {
        const char* e = std::getenv("NGB_DYN_RES_KNEE_MS");
        return e ? std::atof(e) : gfx::kDynResGpuKneeMs;
    }();
    // rc11 FSR1 upscaler (gfx::fsr_active): the Performance preset with Settings "Upscaling" on; NGB_PGRAPH_FSR=0 in
    // ngb-env.txt forces it off, =1 forces it on (still Performance only). Off: the compositor's linear blit, as before.
    const gfx::FsrOverride fsr_override = gfx::fsr_override_from(std::getenv("NGB_PGRAPH_FSR"));
    bool fsr_on = false, fsr_logged = false;
    // Movie upscaling (settings v14 movie_upscaling, default on, any preset; gfx::movie_fsr_active): the renderer upscales
    // each movie frame to the render target with FSR1 (NvQuality::movie_fsr). NGB_PGRAPH_FSR_MOVIE=0 / =1 forces it.
    const gfx::FsrOverride movie_fsr_override = gfx::fsr_override_from(std::getenv("NGB_PGRAPH_FSR_MOVIE"));
    int movie_fsr_logged = -1;
    std::string fsr_failure;   // set once when the compositor's FSR objects failed (linear from then on)
    gfx::DynResController dyn_res;
    // rc13 fix 2 (gfx/dyn_res_cadence.hpp, opt-in NGB_DYN_RES_CADENCE): restart at the floor after a Stable 30 pin, and a
    // budget that follows the game's ticks per frame. Off: never touches dyn_res.
    gfx::DynResCadence dyn_cadence;
    double dyn_plan_budget = 16.7;
    gfx::NvQuality quality_base;
    // Stable 30 (settings v16 `stable30`, opt-in; NGB_STABLE30=1 / =0 in ngb-env.txt forces it): a graded controller on the
    // measured game-frame time (gfx::Stable30Controller). While gameplay frames miss the 30 fps slot it steps the
    // renderer's quality down one level at a time (scale floor, MSAA off, one-tap shadows, sub-native + FSR1, filtering
    // 1x) and back up with headroom. Off: none of this runs and the quality is the preset's, as before.
    const char* stable30_env = std::getenv("NGB_STABLE30");
    gfx::Stable30Controller stable30;
    bool stable30_on = false, stable30_fsr = false, stable30_msaa_ready = false;
    int stable30_logged = -1;
    double stable30_floor = 1.0;
    std::int64_t s30_ready_ns = 0;
    struct { std::int64_t take_ns = 0; double cpu_ms = 0; u64 flips = 0, gpu_us = 0; } s30_acc;
    // The quality in force: the preset's knobs, the scale dynamic resolution picked, then the Stable 30 level on top.
    // rc12 (default on; NGB_PGRAPH_MOVIE_SCALE_CAP=0 turns it off): while a movie plays the render scale is at most the
    // panel's (gfx::MovieCap: 1.5 on the 720-line screen, 2.25 docked). A movie frame is 720x480; rendering it above the
    // screen's size and scaling it down again only costs GPU time (rc11b console: the prologue at 2.25 x, GPU-bound).
    gfx::MovieCap movie_cap;
    movie_cap.set_enabled([] { const char* e = std::getenv("NGB_PGRAPH_MOVIE_SCALE_CAP"); return !(e && e[0] == '0'); }());
    u64 movie_prev = 0;
    bool movie_binds = false;   // the cap, not dynamic resolution, set the scale in force
    auto quality_now = [&] {
        gfx::NvQuality q = quality_base;
        if (dyn_res_on) q.scale = dyn_res.scale();
        {
            const double capped = movie_cap.apply(q.scale, static_cast<int>(pres->extent().h));
            movie_binds = capped < q.scale - 1e-9;
            q.scale = capped;
        }
        stable30_fsr = false;
        if (stable30_on) {
            q = gfx::stable30_apply(q, stable30.level(), stable30_floor, &stable30_fsr);
            q.keep_other_msaa_warm = true;   // recipes first drawn in this session get their twin at the other MSAA count
        }
        gfx::stable30_publish_level(stable30_on, stable30.level());   // UNDER30 level= (every level change comes through here)
        return q;
    };
    struct { u64 at_ms = 0, flips = 0, gpu_us = 0, fence_ns = 0; } dyn_prev;
    auto apply_quality = [&](const settings::ResolvedGraphics& g) {
        gfx::NvQuality q = gfx::nv_quality_for(g);
        q.movie_fsr = gfx::movie_fsr_active(g, movie_fsr_override);
        if (static_cast<int>(q.movie_fsr) != movie_fsr_logged) {
            movie_fsr_logged = q.movie_fsr ? 1 : 0;
            milestone("MOVIE_UPSCALER", std::string(q.movie_fsr ? "fsr1 easu+rcas sharpness=0.25" : "linear") +
                                            (movie_fsr_override == gfx::FsrOverride::None ? "" : " env=NGB_PGRAPH_FSR_MOVIE"));
        }
        quality_base = q;
        if (dyn_res_on) {
            const gfx::DynResPlan plan = gfx::dyn_res_plan_for(g, dyn_res_knee, dyn_res_legacy, dyn_res_headroom);
            dyn_res.reset(plan.ceiling, plan.floor, plan.start);
            dyn_res.set_budget_ms(plan.budget_ms);
            dyn_plan_budget = plan.budget_ms;
            dyn_res.set_fence_at_ms(dyn_res_legacy ? 0.0 : dyn_res_fence);
            dyn_res.set_down_at(plan.down_at);
            dyn_res.set_panic_at(plan.panic_at);
            q.scale = dyn_res.scale();   // the starting step (Quality: native until the GPU shows headroom)
        }
        stable30_on = gfx::stable30_enabled(g.profile.stable30, stable30_env);
        if (stable30_on || stable30_logged > 0) {
            // Its first step is the preset's dynamic-resolution floor, whether or not dynamic resolution itself runs.
            stable30_floor = gfx::dyn_res_plan_for(g, dyn_res_knee, false).floor;
            stable30.reset();
            stable30_msaa_ready = false;   // checked again at the next game frame
            s30_ready_ns = 0;
            stable30.set_available(stable30_on ? gfx::stable30_available(quality_base, stable30_floor, stable30_msaa_ready) : 1u);
            q = quality_now();
        }
        if (static_cast<int>(stable30_on) != stable30_logged) {
            if (stable30_on || stable30_logged >= 0) {
                char sb[96];
                std::snprintf(sb, sizeof sb, "%s avail=0x%x floor=%.3f%s", stable30_on ? "on" : "off", stable30.available(),
                              stable30_floor, stable30_env && (stable30_env[0] == '0' || stable30_env[0] == '1') ? " env=NGB_STABLE30" : "");
                milestone("STABLE30_MODE", sb);
            }
            stable30_logged = stable30_on ? 1 : 0;
        }
        frames.set_quality(q);
        const bool f = gfx::fsr_active(g, fsr_override);
        if (f != fsr_on || !fsr_logged) {
            fsr_on = f;
            fsr_logged = true;
            const std::string how = f ? "fsr1 easu+rcas sharpness=0.25" : "linear";
            milestone("UPSCALER", how + (fsr_override == gfx::FsrOverride::None ? "" : " env=NGB_PGRAPH_FSR"));
        }
        char b[128];
        std::snprintf(b, sizeof b, "scale=%.3f anisotropy=%d msaa=%d lod_bias=%.1f renderer=%s", q.scale, q.anisotropy, q.msaa,
                      static_cast<double>(q.lod_bias), boot::GameFrames::kind_name(frames.kind()));
        milestone("RENDER_QUALITY", b);
    };
    // What the settings in force really turn into (src/gfx/effective_state.hpp): logged on every change and whenever the renderer's
    // frame size changes, shown on the overlay's Info page. `actual` is the frame the renderer last produced.
    int actual_w = 0, actual_h = 0;
    auto effective_now = [&] {
        return gfx::effective_display(settings::resolve(session.applied(), to_settings(pres->mode())), gfx::kGuestSurfaceW,
                                      gfx::kGuestSurfaceH, pres->extent().w, pres->extent().h, widescreen_booted);
    };
    auto log_effective = [&](const char* why) {
        const std::string line = std::string(why) + " " + gfx::describe(effective_now(), actual_w, actual_h);
        milestone("EFFECTIVE", line);
        diag_note("EFFECTIVE " + line);
    };
    // Frame pacing (ADR 0031): the fps target of the active profile -> the display's swap interval and the pacer.
    present::PresentPacer pacer;
    present::PacingPlan plan;
    // rc6 pacing review: the phase lock (present::PhaseLock) steers the guest's vblank phase so each frame is ready
    // about 8 ms before the vsync that presents it, instead of an arbitrary phase where timing noise alternates repeats
    // and skips. Opt-in (NGB_PACE_PHASE_LOCK=1 in ngb-env.txt) until the console confirms it: it changes when frames
    // reach the display, not what they show.
    const bool phase_lock_on = [] { const char* e = std::getenv("NGB_PACE_PHASE_LOCK"); return e && e[0] == '1'; }();
    present::PhaseLock phase_lock;
    // Grace window (present::GraceWindow), opt-in: NGB_PACE_GRACE_MS=1..8 in ngb-env.txt. A game frame that finishes up
    // to that many ms after the vsync wake is still presented for the same vblank instead of waiting a whole cadence
    // behind a repeat. 0 or unset: off, the loop below is unchanged. PACING_STATS carries the grace_* counters when on.
    present::GraceWindow grace;
    grace.configure(present::grace_ms_from_env(std::getenv("NGB_PACE_GRACE_MS")));
    if (grace.enabled()) milestone("PACE_GRACE", "ms=" + std::to_string(grace.grace_ms()) + " env=NGB_PACE_GRACE_MS");
    std::uint64_t grace_hits_mark = 0, grace_mark_ms = 0;
    std::int64_t vsync_start_ns = 0;   // when the current present started (the vsync it follows)
    VsyncEvent vsync;
    vsync.init();
    milestone("VSYNC_EVENT", vsync.ok ? "ok" : std::string("unavailable vi=") + (vsync.vi ? "1" : "0") +
                                              " display=" + (vsync.open ? "1" : "0"));
    bool plan_set = false;
    // rc12, opt-in (NGB_PACE_FOLLOW=1 in ngb-env.txt): with a 60 fps target the presenter follows the game's own cadence
    // (present::CadenceFollow): swap interval two while the game holds 30 flips a second, one again when it is back at 60.
    // Unset or 0: off, the interval is the profile's and nothing below changes.
    present::CadenceFollow follow;
    follow.set_enabled([] { const char* e = std::getenv("NGB_PACE_FOLLOW"); return e && e[0] == '1'; }());
    if (follow.enabled()) milestone("PACE_FOLLOW", "on env=NGB_PACE_FOLLOW");
    int profile_interval = 1;      // the profile's own swap interval (what the follower starts from)
    // rc12, opt-in (NGB_PRESENT_SCHED=1 in ngb-env.txt): one presentation scheduler (present::PresentScheduler,
    // docs/perf/FRAME_PACING.md). The display stays at swap interval one and the scheduler decides on every vsync wake
    // whether to present, with which frame, and at which cadence (it owns the 60 / 30 hand-over and the 30 grid's phase,
    // so NGB_PACE_FOLLOW is ignored with it). Settings v17 "Even 30 pacing" (per profile, off by default) turns it on;
    // NGB_PRESENT_SCHED=1 / =0 forces it. Off: the loop below is unchanged.
    // Not proven on the console: PRESENT_SCHED lines carry what one run needs to judge it (see the doc).
    const int sched_env = [] { const char* e = std::getenv("NGB_PRESENT_SCHED"); return e && e[0] == '1' ? 1 : e && e[0] == '0' ? 0 : -1; }();
    bool sched_on = false;   // decided in apply_pacing (the env, else the profile's even30)
    present::PresentScheduler sched;
    struct SchedLoop {
        bool active = false, fresh = true;        // this cycle was decided by the scheduler; it allows a new game frame
        unsigned long long taken_flips = 0;       // the guest flip count when the last frame was taken
        std::int64_t last_fresh_ns = 0;           // when the last present with a new frame returned
        unsigned long long wall_held[6] = {};     // new frames by the wall time since the previous one, in vblanks (1..4, 5+)
        unsigned long long denied = 0;            // presents where the scheduler allowed a new frame and none could be taken
        double present_ms_max = 0, present_ms_sum = 0;
        unsigned long long present_n = 0;
        std::int64_t present_start_ns = 0;
    } sl;
    unsigned long long follow_flips = 0;
    auto apply_pacing = [&](const settings::ResolvedGraphics& g, bool force) {
        present::PacingPlan p = present::plan_pacing(g.profile.fps_mode);
        profile_interval = p.swap_interval;
        const bool sched_want = sched_env >= 0 ? sched_env == 1 : g.profile.even30;
        const bool sched_changed = sched_want != sched_on;
        if (sched_changed) {
            sched_on = sched_want;
            sl.active = false;
            follow.reset();   // the follower is not used with the scheduler; it starts clean when the scheduler goes
            milestone("PRESENT_SCHED", std::string(sched_on ? "on" : "off") + (sched_env >= 0 ? " env=NGB_PRESENT_SCHED" : " setting=even30"));
        }
        if (!sched_on && follow.enabled() && p.swap_interval == 1 && follow.interval() == 2) {   // the follower holds 30 under a 60 target
            p.swap_interval = 2;
            p.target_fps = 30;
            p.label = "30 (following the game)";
        }
        if (!force && !sched_changed && plan_set && p.swap_interval == plan.swap_interval) return;
        plan = p;
        plan_set = true;
        // ADR 0040: the game's ticks per frame follow the wall clock (auto); "30 (full speed)" holds at least two.
        ngb_boot_set_game_speed(p.two_tick_requested ? 3 : 2);
        // With the scheduler the display takes a frame on any vsync and the scheduler skips the ones between two slots.
        const int display_interval = sched_on ? 1 : p.swap_interval;
        const bool hw = pres->set_swap_interval(display_interval);
        pacer.configure(display_interval, hw);
        if (sched_on) {
            present::PresentSchedulerConfig sc;
            sc.profile_interval = present::plan_pacing(g.profile.fps_mode).swap_interval;
            sc.grace_ns = static_cast<std::int64_t>(grace.grace_ms()) * 1'000'000;
            sched = present::PresentScheduler(sc);
        }
        pacer.set_vsync_locked(hw && vsync.ok);
        phase_lock.configure(present::kVblankNs * p.swap_interval, 8'000'000);
        char b[192];
        std::snprintf(b, sizeof b, "fps=%d label=%s swap_interval=%d hold=%s vsync_lock=%d guest_vblank_hz=%d backend=%s",
                      p.target_fps, p.label, p.swap_interval, hw ? "display" : "software", pacer.vsync_locked() ? 1 : 0,
                      p.guest_hz, pres->backend_name());
        milestone("PACING", b);
    };
    apply_quality(settings::resolve(session.applied(), to_settings(mode)));
    apply_pacing(settings::resolve(session.applied(), to_settings(mode)), true);
    // The preset the player is on (detected from the active profile; "Custom" after single-option changes), for the
    // frame-time histograms. Refreshed whenever settings apply or the dock state changes, not per frame.
    const char* preset_label = "Custom";
    auto refresh_preset = [&] {
        const settings::ResolvedGraphics r = settings::resolve(session.applied(), to_settings(pres->mode()));
        preset_label = settings::to_string(
            settings::detect_quality_preset(r.profile, r.mode == settings::OperationMode::Docked, false));
    };
    refresh_preset();
    const char* const oc_names[] = {"off", "mild", "boosted", "high"};
    auto oc_name = [&] {
        const int o = static_cast<int>(session.overclock_profile());
        return oc_names[o >= 0 && o < 4 ? o : 0];
    };
    capture_state = [&] {
        return std::string("preset=") + preset_label + "\ndock=" + present::mode_name(pres->mode()) + "\noverclock=" + oc_name() + "\n";
    };
    {
        char fw[32];
        const u32 hv = hosversionGet();
        std::snprintf(fw, sizeof fw, "%u.%u.%u", (unsigned)HOSVER_MAJOR(hv), (unsigned)HOSVER_MINOR(hv),
                      (unsigned)HOSVER_MICRO(hv));
        diag_note("DIAG ngb-switch diagnostics, one file per run; counters only, no game data");
        diag_note(std::string("BUILD ") + version);
        diag_note(std::string("SYSTEM firmware=") + fw + " launch=" + mem::to_string(launch_mode()) +
                  " dock=" + present::mode_name(pres->mode()) + " preset=" + preset_label + " overclock=" + oc_name() +
                  " relaunch=" + std::to_string(relaunches));
        diag_note("MEM_BUDGET " + budget_how);
        diag_note(std::string("RENDERER ") + boot::GameFrames::kind_name(frames.kind()) + " backend=" + pres->backend_name());
        diag_log.flush();
    }
    session.on_apply = [&](const settings::Settings& st, const settings::ResolvedGraphics& g) {
        audio.gain.set_percent(st.audio.master_volume);
        audio.set_room_reverb(st.audio.room_reverb);
        apply_quality(g);
        apply_pacing(g, false);
        refresh_preset();
        log_effective("applied");
        diag_note(std::string("SETTINGS_APPLIED preset=") + preset_label + " mode=" +
                  (g.mode == settings::OperationMode::Docked ? "docked" : "handheld") + " overclock=" + oc_name());
        char b[128];
        // render= is the settings' nominal size (height x aspect); internal= is what the renderer's targets really are.
        const gfx::EffectiveDisplay ed = gfx::effective_display(g, gfx::kGuestSurfaceW, gfx::kGuestSurfaceH, pres->extent().w,
                                                                pres->extent().h, widescreen_booted);
        std::snprintf(b, sizeof b, "mode=%s render=%dx%d internal=%dx%d output=%dx%d",
                      g.mode == settings::OperationMode::Docked ? "docked" : "handheld", g.render_width, g.render_height,
                      ed.internal_w, ed.internal_h, g.output_width, g.output_height);
        milestone(ms::kSettingsApplied, b);
    };
    {
        char b[256];
        std::snprintf(b, sizeof b, "path=%s ok=%d warnings=%u corrupt_kept=%d", session.path().c_str(),
                      session.load_diag().ok() ? 1 : 0, static_cast<unsigned>(session.load_diag().warnings.size()),
                      session.corrupt_file_kept() ? 1 : 0);
        milestone(ms::kSettingsLoaded, b);
    }

    bool oc_boot_done = false;
    u64 last_frame_ms = 0;   // the last new game frame (in-game load hint for the opt-in boost)
    present::BootInfo bi;
    present::BootUi boot_ui(session.applied().general.show_boot_details,
                            static_cast<std::uint64_t>(session.applied().general.boot_text_after_s) * 1000u);
    bi.version = version;
    overlay::DrawList dl;
    overlay::Image game_frame;
    bool have_game_frame = false;
#if NGB_HAVE_PGRAPH_VK
    // Zero-copy present (ADR 0025 amendment 6): the renderer's snapshot is blitted into the swapchain image and the
    // overlay drawn on the GPU, on the shared device and queue. The CPU readback path stays as the fallback.
    std::unique_ptr<pgraph::Compositor> compositor;   // the seam (src/pgraph/compositor.hpp); Vulkan here, deko3d plugs in later
    boot::GpuFrameRef gpu_frame;
    bool have_gpu_frame = false;
    if (std::unique_ptr<pgraph::Compositor> dkc = display.take_deko3d_compositor()) {   // RC13: made with the deko3d presenter
        compositor = std::move(dkc);
        milestone("PRESENT_PATH", "zero-copy deko3d");
    } else if (frames.kind() == boot::GameFrames::Kind::Vulkan && display.vulkan()) {
        sw::VkBackend* vk = display.vulkan();
        pgraph::VkShared d;
        d.gipa = sw::VkBackend::instance_proc_addr();
        d.instance = vk->instance();
        d.phys = vk->physical_device();
        d.device = vk->device();
        d.queue_family = vk->queue_family();
        d.queue = vk->queue();
        d.queue_lock = &boot::GameFrames::queue_lock();
        auto vkc = std::make_unique<pgraph::VkCompositor>();
        if (vkc->open(d)) {
            compositor = std::move(vkc);
            milestone("PRESENT_PATH", "zero-copy");
        } else {
            milestone("PRESENT_PATH", "readback reason=" + vkc->error());
            frames.set_gpu_present(false);
        }
    } else {
        frames.set_gpu_present(false);
    }
#endif
    GpuLoad gpu_load;
    struct stat gl_sb;
    const bool gpu_load_off = boot::gpu_load_meter_off(::stat((root + "/no-gpu-load").c_str(), &gl_sb) == 0,
                                                       (int)hosversionGet() >> 16);
    gpu_load.open(gpu_load_off);
    milestone("WORK_METER", std::string("gpu_load=") + (gpu_load.ok ? "nvhost-ctrl-gpu" : gpu_load_off ? "off(no-gpu-load)" : "unavailable") +
                                " cpu=thread-ticks");
    present::WorkMeter work;
    const Handle main_thread = threadGetCurHandle();
    std::vector<std::int64_t> cpu_now(3);
    std::uint64_t stats_mark = 0;
    // The game's own frame rate (guest flips per wall second), apart from the presenter's: fed once a second by
    // poll_progress, shown on the HUD, a 10 s window timeline in the diag log (GUEST_FPS).
    platform::GuestRateTimeline guest_rate;
    platform::GuestRateTimeline game_ticks("GAME_SPEED");   // ADR 0040: logic ticks per wall second (60 = real time)
    struct {
        std::uint64_t t_ms = 0, flips = 0, flip_wait_us = 0, full_wait_us = 0, reanchors = 0, ticks = 0;
        std::int64_t waited_ns = 0, cpu[3] = {-1, -1, -1};
    } gs_mark;   // GUEST_STATS: values at the previous PACING_STATS line
    struct { std::int64_t cpu[2] = {-1, -1}; double wait_ms = 0; long long vblank_ns = 0; unsigned long long flips = 0; double since_flip_ms = 0; } pf;   // profiler: values at the previous frame
    u64 prof_next = 0;
    bool was_open = false, was_done = false;
    // Set when the first-boot restart cannot chain (or the chain was dropped): exit then (relaunch.hpp).
    std::uint64_t setup_exit_at = chain_failed ? now_ms() + boot::kSetupDoneShowMs : 0;
    std::uint64_t relaunch_exit_at = 0;   // set when the restart is chained: the notice shows until then, then exit
    u64 used_peak = 0;
    u64 last = now_ms();
    const u64 diag_t0 = last;
    u64 diag_next = last + 60000;   // periodic block every 60 s
    // Hitch attribution (docs/perf/HITCHES.md): every presented frame of 50 ms or more is tied to what moved since the
    // previous frame: render-thread compiles, worker compiles, draws skipped for a compiling twin, texture uploads, pacer
    // reanchors. Counters only; HITCH lines for the first 30 hitches and then the first kHitchLinesPerBlock of each diag
    // block, totals in the HITCHES line of each diag block.
    struct HitchTrack {
        unsigned long long n50 = 0, n100 = 0, by_sync = 0, by_compile = 0, by_upload = 0, by_reanchor = 0, by_none = 0;
        // rc11: the causes the rc10 logs left "unexplained" (79 of 116 in diag-004): draw waits for a compiling twin, full
        // GPU drains and render-target creation (scene surfaces, resolution changes), guest blocked in file reads, guest
        // waiting on the render split (render thread behind).
        unsigned long long by_wait = 0, by_target = 0, by_io = 0, by_split = 0;
        // rc11b: the causes the rc11 console log still left "unexplained" (749 of 1441 in diag-006): GPU time (the frame's
        // GPU work took half the frame), render-thread CPU (the consumer was busy half the frame) and the guest itself
        // (it was not blocked on flips, vblanks, the split or file reads for a quarter of the frame: game code).
        unsigned long long by_gpu = 0, by_render = 0, by_guest = 0;
        double max_ms = 0, sum_ms = 0;
        unsigned long long sync = 0, uber_built = 0, built = 0, skipped = 0, uploads = 0, reanchors = 0;
        double wait_ms = 0, idle_ms = 0, io_ms = 0, split_ms = 0;
        double gpu_ms = 0, busy_ms = 0, flip_wait_ms = 0, vblank_wait_ms = 0;
        unsigned long long targets = 0, waits = 0;
        unsigned long long shadow = 0, blended = 0, uber_draws = 0;   // GPU_SPIKES attribution: cumulative at the previous frame
        double scale_prev = 0;
        unsigned logged = 0, block_logged = 0;
        unsigned spike_logged = 0, spike_block_logged = 0;   // 33.3-50 ms frames the GPU explains (SPIKE lines)
    } hitch;
    constexpr unsigned kHitchLinesFirst = 30, kHitchLinesPerBlock = 4;
    // rc12 (RC12-SPEC 6.1): presents that showed a new game frame against presents that repeated the previous one, so a
    // frozen image (loading, a stalled guest) never reads as a steady frame rate in FRAMES. Counted on the GPU present
    // path only, cumulative; dup_run_max is the longest run of repeats, in presents. Counters only.
    struct PresentCount {
        unsigned long long total = 0, unique = 0, dup = 0, dup_run = 0, dup_run_max = 0, runs_ge3 = 0;
    } present_count;
    auto hitch_frame = [&](double ms) {
        const boot::GameFrames::PipeCounters pc = frames.pipe_counters();
        const boot::GameFrames::TexCounters tc = frames.tex_counters();
        unsigned long long vb = 0, rean = 0;
        long long lw = 0, nw = 0, waited = 0;
        ngb_boot_vblank_clock(&vb, &lw, &nw, &rean, &waited);
        const unsigned long long d_sync = pc.sync_compiles - hitch.sync, d_comp = (pc.built + pc.uber_built) - (hitch.built + hitch.uber_built),
                                 d_skip = pc.skipped_draws - hitch.skipped, d_up = tc.misses - hitch.uploads, d_rean = rean - hitch.reanchors;
        hitch.sync = pc.sync_compiles;
        hitch.built = pc.built;
        hitch.uber_built = pc.uber_built;
        hitch.skipped = pc.skipped_draws;
        hitch.uploads = tc.misses;
        hitch.reanchors = rean;
        const boot::GameFrames::RenderPhases rph = frames.render_phases();
        const double io_now = ngb_boot_io_blocked_ms();
        const double d_wait = pc.draw_wait_ms - hitch.wait_ms, d_idle = rph.idle_ns / 1e6 - hitch.idle_ms, d_io = io_now - hitch.io_ms,
                     d_split = rph.parse_stall_us / 1e3 - hitch.split_ms;
        const unsigned long long d_tgt = rph.targets_created - hitch.targets, d_waits = pc.draw_waits - hitch.waits;
        hitch.wait_ms = pc.draw_wait_ms;
        hitch.waits = pc.draw_waits;
        hitch.idle_ms = rph.idle_ns / 1e6;
        hitch.targets = rph.targets_created;
        hitch.io_ms = io_now;
        hitch.split_ms = rph.parse_stall_us / 1e3;
        const double gpu_now = rph.gpu_us / 1e3, busy_now = rph.busy_us / 1e3, fw_now = rph.flip_wait_us / 1e3,
                     vw_now = waited / 1e6;
        const double d_gpu = gpu_now - hitch.gpu_ms, d_busy = busy_now - hitch.busy_ms,
                     d_guest_wait = (fw_now - hitch.flip_wait_ms) + (vw_now - hitch.vblank_wait_ms) + d_io + d_split;
        hitch.gpu_ms = gpu_now;
        hitch.busy_ms = busy_now;
        hitch.flip_wait_ms = fw_now;
        hitch.vblank_wait_ms = vw_now;
        // GPU_SPIKES attribution (docs/perf/GPU_SPIKES.md): what the GPU frame held, as deltas since the previous presented frame.
        const unsigned long long d_shadow = rph.shadow_stages - hitch.shadow, d_blend = rph.blended_draws - hitch.blended,
                                 d_uber = pc.uber_draws - hitch.uber_draws;
        hitch.shadow = rph.shadow_stages;
        hitch.blended = rph.blended_draws;
        hitch.uber_draws = pc.uber_draws;
        const boot::GameFrames::QualityNow qn = frames.quality_requested();
        const double scale_now = qn.scale;
        const bool scale_changed = hitch.scale_prev > 0 && std::fabs(scale_now - hitch.scale_prev) > 1e-9;
        hitch.scale_prev = scale_now;
        auto spike_fields = [&](char* out, std::size_t cap) {
            uint32_t gmhz = 0;
            const bool gok = clocks.ok() && clocks.get_hz(platform::ClockDomain::Gpu, &gmhz);
            std::snprintf(out, cap, " shadow_stages=%llu blended=%llu uber_draws=%llu scale_changed=%d scale=%.3f msaa=%d gpu_mhz=%d",
                          d_shadow, d_blend, d_uber, scale_changed ? 1 : 0, scale_now, qn.msaa, gok ? static_cast<int>(gmhz / 1000000u) : -1);
        };
        if (ms < 50.0) {
            // A 33.3-50 ms frame whose GPU time alone was over 33.3 ms: the spikes the 50 ms HITCH threshold never shows.
            if (d_gpu > 33.3 && (hitch.spike_logged < kHitchLinesFirst || hitch.spike_block_logged < kHitchLinesPerBlock)) {
                if (hitch.spike_logged >= kHitchLinesFirst) ++hitch.spike_block_logged;
                ++hitch.spike_logged;
                char b[448], f[160];
                spike_fields(f, sizeof f);
                std::snprintf(b, sizeof b, "SPIKE ms=%.1f t=%.1f gpu_ms=%.1f render_busy_ms=%.1f guest_wait_ms=%.1f tex_uploads=%llu targets=%llu",
                              ms, (now_ms() - diag_t0) / 1000.0, d_gpu, d_busy, d_guest_wait, d_up, d_tgt);
                diag_note(std::string(b) + f);
            }
            return;
        }
        ++hitch.n50;
        if (ms >= 100.0) ++hitch.n100;
        hitch.max_ms = std::max(hitch.max_ms, ms);
        hitch.sum_ms += ms;
        // The first cause that explains a quarter of the frame wins (time-based causes first, then counts).
        const double q = ms * 0.25;
        if (d_sync) ++hitch.by_sync;
        else if (d_wait >= q || d_skip) ++hitch.by_wait;
        else if (d_idle >= q || d_tgt) ++hitch.by_target;
        else if (d_io >= q) ++hitch.by_io;
        else if (d_split >= q) ++hitch.by_split;
        else if (d_gpu >= 2 * q) ++hitch.by_gpu;
        else if (d_busy >= 2 * q) ++hitch.by_render;
        else if (d_comp) ++hitch.by_compile;
        else if (d_up) ++hitch.by_upload;
        else if (d_guest_wait < q) ++hitch.by_guest;
        else if (d_rean) ++hitch.by_reanchor;
        else ++hitch.by_none;
        if (hitch.logged < kHitchLinesFirst || hitch.block_logged < kHitchLinesPerBlock) {
            if (hitch.logged >= kHitchLinesFirst) ++hitch.block_logged;
            ++hitch.logged;
            char b[448];
            std::snprintf(b, sizeof b,
                          "HITCH ms=%.1f t=%.1f sync_compiles=%llu worker_builds=%llu skipped_draws=%llu tex_uploads=%llu reanchors=%llu "
                          "queue=%llu draw_waits=%llu draw_wait_ms=%.1f drain_ms=%.1f targets=%llu io_blocked_ms=%.1f split_wait_ms=%.1f "
                          "gpu_ms=%.1f render_busy_ms=%.1f guest_wait_ms=%.1f",
                          ms, (now_ms() - diag_t0) / 1000.0, d_sync, d_comp, d_skip, d_up, d_rean, (unsigned long long)pc.queued,
                          d_waits, d_wait, d_idle, d_tgt, d_io, d_split, d_gpu, d_busy, d_guest_wait);
            char f[160];
            spike_fields(f, sizeof f);
            diag_note(std::string(b) + f);
        }
    };
    // One memory/texture-cache/I-O block. Counters only; the same block is written at the periodic tick and at exit.
    auto diag_block = [&](const char* tag) {
        sample_memory();
        used_peak = std::max<u64>(used_peak, used_memory());
        char b[512];
        std::snprintf(b, sizeof b, "== %s t=%llus dock=%s preset=%s overclock=%s ==", tag,
                      (unsigned long long)((now_ms() - diag_t0) / 1000), present::mode_name(pres->mode()), preset_label, oc_name());
        diag_note(b);
        std::snprintf(b, sizeof b, " used_mib=%.1f", used_memory() / 1048576.0);
        diag_note("MEM " + mem::ledger().report() + b + " used_peak_mib=" + std::to_string(used_peak / 1048576));
        std::snprintf(b, sizeof b, "RENDER_SCALE scale=%.3f ceiling=%.3f dyn_res=%s changes=%d lockout_ms=%.0f floor=%.3f budget_ms=%.1f time_s=",
                      dyn_res_on ? dyn_res.scale() : quality_base.scale, dyn_res_on ? dyn_res.ceiling() : quality_base.scale,
                      dyn_res_on ? "on" : "off", dyn_res_on ? dyn_res.changes() : 0, dyn_res_on ? dyn_res.lockout_ms() : 0.0,
                      dyn_res_on ? dyn_res.floor() : quality_base.scale, dyn_res_on ? dyn_res.budget_ms() : 0.0);
        // Time spent at each scale (scale:seconds), so a log shows whether a preset really ran at its own resolution.
        diag_note(std::string(b) + (dyn_res_on ? dyn_res.time_at_summary() : "fixed"));
        // Stable 30 (only when the mode is or was on): the level in force, seconds at each level, steps down / up, windows.
        if (stable30_logged > 0 || stable30.windows()) diag_note("STABLE30 " + std::string(stable30_on ? "on " : "off ") + stable30.diag_fields());
        const boot::GameFrames::TexCounters tc = frames.tex_counters();
        if (tc.valid) {
            std::snprintf(b, sizeof b,
                          "GPU tex_mb=%.1f tex_peak_mb=%.1f tex_budget_mb=%.1f tex_evicted=%llu device_peak_mb=%.1f ",
                          tc.bytes / 1048576.0, tc.peak / 1048576.0, tc.budget / 1048576.0, (unsigned long long)tc.evicted,
                          tc.device_peak / 1048576.0);
            // rc11b: the shadow PCF budget's frames, only once it has shed one (the line is unchanged otherwise).
            std::string shed;
            if (tc.shadow_pcf_shed) shed = " shadow_pcf_shed_frames=" + std::to_string(tc.shadow_pcf_shed);
            diag_note(b + platform::format_hit_rate(tc.hits, tc.misses) + shed);
            // TEXTURES: one compact line per diag block (cheap: counters sampled by the render thread). cap_fill is the
            // texture cache's bytes over its cap; cpu_dxt counts DXT textures decoded on the CPU (no BC), reuploads
            // textures uploaded again after an eviction, evicted_dead the evictions of entries whose texels the guest
            // had already replaced.
            std::snprintf(b, sizeof b, "TEXTURES bc=%s uploads=%llu evicted=%llu evicted_dead=%llu reuploads=%llu cpu_dxt=%llu "
                          "bytes_mb=%.1f cap_fill_pct=%.0f",
                          tc.bc_on ? "on" : "off", (unsigned long long)tc.misses, (unsigned long long)tc.evicted,
                          (unsigned long long)tc.evicted_dead, (unsigned long long)tc.reuploads, (unsigned long long)tc.cpu_dxt, tc.bytes / 1048576.0,
                          tc.budget ? 100.0 * static_cast<double>(tc.bytes) / static_cast<double>(tc.budget) : 0.0);
            diag_note(b);
            diag_note("UNSUPPORTED " + (tc.unsupported.empty() ? std::string("none") : tc.unsupported));
        } else {
            diag_note("GPU texture counters unavailable (CPU renderer or none sampled yet)");
        }
        {
            const boot::GameFrames::PipeCounters pc = frames.pipe_counters();
            platform::PipelineCounters d;
            d.valid = pc.valid;
            d.recipes_loaded = pc.recipes_loaded;
            d.recipes_skipped = pc.recipes_skipped;
            d.prewarmed = pc.prewarmed;
            d.prewarm_ms = pc.prewarm_ms;
            d.ondemand = pc.ondemand;
            d.built = pc.built;
            d.spec_draws = pc.spec_draws;
            d.uber_draws = pc.uber_draws;
            d.fallback_frames = pc.fallback_frames;
            d.uber_built = pc.uber_built;
            d.skipped_draws = pc.skipped_draws;
            d.sync_compiles = pc.sync_compiles;
            d.saves = pc.saves;
            d.compile_ms = pc.compile_ms;
            d.compile_max_ms = pc.compile_max_ms;
            d.sync_ms = pc.sync_ms;
            d.sync_max_ms = pc.sync_max_ms;
            d.draw_waits = pc.draw_waits;
            d.draw_wait_ms = pc.draw_wait_ms;
            d.draw_wait_max_ms = pc.draw_wait_max_ms;
            d.draw_wait_timeouts = pc.draw_wait_timeouts;
            d.urgent_built = pc.urgent_built;
            d.urgent_ms = pc.urgent_ms;
            d.prewarm_left = pc.prewarm_left;
            d.cache_loaded = pc.cache_loaded;
            d.cache_hits = pc.cache_hits;
            d.cache_misses = pc.cache_misses;
            d.recipes_status = pc.recipes_status;
            d.stage_pipelines = pc.stage_pipelines;
            d.stage_vs = pc.stage_vs;
            d.stage_fs = pc.stage_fs;
            d.stage_classes = pc.stage_classes;
            diag_note(platform::format_pipeline_counters(d));
        }
        char io[1600] = {};  // the whole IO line (512 cut the zpack counters off)
        const bool io_counted = ngb_boot_io_summary(io, sizeof io) != 0;
        diag_note(io_counted ? std::string("IO ") + io : std::string("IO not counted yet"));
        {   // RC13 LOAD_IO: this block's share of the IO summary, per scene (boot stage or zpack scene switch). Log only;
            // NGB_LOAD_IO=0 turns it off.
            static ngb::loadio::Scenes load_io_scenes = [] {
                ngb::loadio::Scenes sc;
                sc.set_enabled(ngb::loadio::enabled_from_env(std::getenv("NGB_LOAD_IO")));
                return sc;
            }();
            if (io_counted)
                for (const std::string& l : load_io_scenes.sample(io, boot_stage_name(boot_progress_get().stage),
                                                                  boot_progress_now_ms()))
                    diag_note(l);
        }
        {
            char ic[96] = {};
            if (ngb_boot_icall_summary(ic, sizeof ic)) diag_note(std::string("ICALL ") + ic);
        }
        {
            char pl[384] = {};
            if (ngb_boot_pusher_summary(pl, sizeof pl)) diag_note(std::string("PUSHER ") + pl);
            {   // Lab "Capture next frame": the result of each finished capture, once ("path=... bytes=..." or "fail=...")
                static std::uint64_t captures_seen = 0;
                const std::uint64_t n = frames.captures_finished();
                if (n != captures_seen) {
                    captures_seen = n;
                    diag_note("CAPTURE " + frames.capture_result());
                }
            }
        }
        diag_note(frames.split_line());   // rc8 render split: queue depth, stalls per stage, flip lag
        {
            char hb[512];
            std::snprintf(hb, sizeof hb,
                          "HITCHES n50=%llu n100=%llu max_ms=%.1f sum_ms=%.1f with_sync_compile=%llu with_worker_compile=%llu with_tex_upload=%llu "
                          "with_reanchor=%llu unexplained=%llu with_draw_wait=%llu with_target=%llu with_io=%llu with_split=%llu "
                          "with_gpu=%llu with_render=%llu with_guest=%llu",
                          hitch.n50, hitch.n100, hitch.max_ms, hitch.sum_ms, hitch.by_sync, hitch.by_compile, hitch.by_upload,
                          hitch.by_reanchor, hitch.by_none, hitch.by_wait, hitch.by_target, hitch.by_io, hitch.by_split,
                          hitch.by_gpu, hitch.by_render, hitch.by_guest);
            diag_note(hb);
        }
        hitch.block_logged = 0;   // the next block logs its own first kHitchLinesPerBlock hitches
        hitch.spike_block_logged = 0;
        diag_note(audio.diag_line());
        diag_note(audio.device_line());
        diag_note(audio.voices_line());
        diag_note(audio.rt_line());
        {  // ADR 0047: one APU_I3DL2 line per change of the title's reverb environment since the last report
            std::vector<std::string> ll;
            if (audio.engine) audio.engine->listener_lines(&ll);
            for (const std::string& l : ll) diag_note(l);
        }
        const std::string f = frame_stats.format();
        diag_note(f.empty() ? std::string("FRAMES none yet") : f.substr(0, f.size() - 1));
        diag_note(guest_rate.format());
        {   // ADR 0041: where the render thread's time per flip goes, since the previous diag block.
            static boot::GameFrames::RenderPhases phases_prev;
            const boot::GameFrames::RenderPhases now = frames.render_phases();
            diag_note(boot::GameFrames::format_render_phases(now, phases_prev));
            // GPU_SPIKES: presented frames whose GPU time was over 33.3 / 50 ms, per scene class (cumulative + blk_* since the last block)
            for (std::string sp = frames.gpu_spikes_lines("GPU_SPIKES "); !sp.empty();) {
                const std::size_t nl = sp.find('\n');
                diag_note(sp.substr(0, nl));
                sp.erase(0, nl == std::string::npos ? sp.size() : nl + 1);
            }
            if (now.valid) phases_prev = now;
            // NGB_PGRAPH_GPU_PASSES=1 only; once per refresh (the table is cumulative: a block without a new one skips it)
            static std::string gp_prev;
            std::string gp = frames.gpu_passes_report();
            if (gp == gp_prev) gp.clear();
            else gp_prev = gp;
            for (std::size_t at = 0; at < gp.size();) {
                const std::size_t nl = gp.find('\n', at);
                diag_note("GPU_PASSES " + gp.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
                if (nl == std::string::npos) break;
                at = nl + 1;
            }
        }
        diag_note(game_ticks.format() + " (ticks/s; speed = ticks/s / 60)");
        {
            char bl[200];
            if (ngb_boot_game_speed_backoff_line(bl, sizeof bl) > 0) diag_note(bl);
        }
        {
            // Where the guest thread waited, in wall ms since boot: at flips and on a full ring for the render thread
            // (PgraphTap), and for the wall clock at its vblank (the real-time anchor: a guest ahead of 60 Hz).
            pgraph::PgraphTap::Counters tc;
            if (pgraph::PgraphTap* tap = frames.tap()) tc = tap->counters();
            unsigned long long vb = 0, rean = 0;
            long long lw = 0, nw = 0, waited = 0;
            ngb_boot_vblank_clock(&vb, &lw, &nw, &rean, &waited);
            std::snprintf(b, sizeof b,
                          "WAITS flip_wait_ms=%llu flip_waits=%llu flip_timeouts=%llu full_wait_ms=%llu full_waits=%llu "
                          "vblank_waited_ms=%lld reanchors=%llu guest_vblanks=%llu",
                          (unsigned long long)(tc.flip_wait_us / 1000), (unsigned long long)tc.flip_waits,
                          (unsigned long long)tc.flip_timeouts, (unsigned long long)(tc.full_wait_us / 1000),
                          (unsigned long long)tc.full_waits, waited / 1000000, rean, vb);
            diag_note(b);
            // RC12 3.1: where guest time came from, so a slow guest (reanchors with little flip or vblank wait) splits
            // into guest-thread CPU, idle jumps and device waits (the idle dispatcher waiting for a busy pusher while
            // guest time stands still, ADR 0033). Cumulative, like WAITS; wall time is the block's t.
            long long gc[NGB_BOOT_GUEST_CLOCK] = {};
            ngb_boot_guest_clock(gc);
            const std::int64_t gcpu = thread_cpu_ns(boot_thread.handle);
            std::snprintf(b, sizeof b,
                          "GUEST_CLOCK guest_ms=%lld guest_cpu_ms=%lld idle_jump_ms=%lld device_wait_ms=%lld device_waits=%lld "
                          "device_wait_timeouts=%lld hold_releases=%lld",
                          gc[0], gcpu >= 0 ? (long long)(gcpu / 1000000) : -1LL, gc[1], gc[2], gc[3], gc[4], gc[5]);
            diag_note(b);
            {   // RC13 C2: device_wait_ms above split by what the pusher was doing (same cadence, cumulative, log only)
                long long dw[NGB_BOOT_DEV_WAIT] = {};
                ngb_boot_dev_wait(dw);
                std::snprintf(b, sizeof b,
                              "DEV_WAIT decode_ms=%lld lock_ms=%lld reserve_ms=%lld idle_ms=%lld flip_ms=%lld uber_ms=%lld "
                              "submit_ms=%lld run_wall_ms=%lld run_cpu_ms=%lld",
                              dw[0], dw[4], dw[5], dw[6], dw[1], dw[2], dw[3], dw[7], dw[8]);
                diag_note(b);
            }
            {   // RC12 diagnostic, NGB_ENTRY_GAPS=1 only: lifted-code stretches the guest clock never saw (cumulative)
                char eg[1200];
                if (ngb_boot_entry_gaps(eg, sizeof eg)) diag_note(eg);
            }
            // rc11: the game's flip spacing in vblanks (cumulative). 30 fps = n2; n3 with as many n1 = judder.
            if (sched_on) {
                // sched_held: vsync wakes the frame before each new one stayed (the scheduler's count); wall_held: the
                // same from the wall clock at the present's return. They agree when the display shows each present at
                // the next vblank; wall_held shifted towards longer holds, or present_ms_max near a vblank or more, means
                // the display queue is holding frames (the open question of docs/perf/FRAME_PACING.md).
                const present::PresentSchedulerStats& ss = sched.stats();
                std::snprintf(b, sizeof b,
                              "PRESENT_SCHED interval=%d vsyncs=%llu presents=%llu unique=%llu repeats=%llu dropped=%llu "
                              "sched_held=%llu,%llu,%llu,%llu,%llu wall_held=%llu,%llu,%llu,%llu,%llu rephases=%llu "
                              "cadence_changes=%llu grace=%llu/%llu repeat_run_max=%llu denied=%llu present_ms_avg=%.2f "
                              "present_ms_max=%.2f",
                              sched.interval(), (unsigned long long)ss.vsyncs, (unsigned long long)ss.presents,
                              (unsigned long long)ss.unique, (unsigned long long)ss.repeats, (unsigned long long)ss.dropped,
                              (unsigned long long)ss.held[1], (unsigned long long)ss.held[2], (unsigned long long)ss.held[3],
                              (unsigned long long)ss.held[4], (unsigned long long)ss.held[5], sl.wall_held[1], sl.wall_held[2],
                              sl.wall_held[3], sl.wall_held[4], sl.wall_held[5], (unsigned long long)ss.rephases,
                              (unsigned long long)ss.cadence_changes, (unsigned long long)ss.grace_hits,
                              (unsigned long long)ss.grace_offers, (unsigned long long)ss.repeat_run_max, sl.denied,
                              sl.present_n ? sl.present_ms_sum / static_cast<double>(sl.present_n) : 0.0, sl.present_ms_max);
                diag_note(b);
            }
            std::snprintf(b, sizeof b, "GFRAME_VBL n1=%llu n2=%llu n3=%llu n4=%llu n5p=%llu", (unsigned long long)tc.flip_vbl[0],
                          (unsigned long long)tc.flip_vbl[1], (unsigned long long)tc.flip_vbl[2], (unsigned long long)tc.flip_vbl[3],
                          (unsigned long long)tc.flip_vbl[4]);
            diag_note(b);
            if (present_count.total) {
                std::snprintf(b, sizeof b, "PRESENTS total=%llu unique=%llu dup=%llu unique_pct=%.1f dup_run_max=%llu dup_runs_ge3=%llu",
                              present_count.total, present_count.unique, present_count.dup,
                              100.0 * static_cast<double>(present_count.unique) / static_cast<double>(present_count.total),
                              present_count.dup_run_max, present_count.runs_ge3);
                diag_note(b);
            }
            // rc11: UNDER30 per scene class (src/gfx/under30.hpp, docs/perf/UNDER30.md), cumulative since boot.
            if (pgraph::PgraphTap* tap = frames.tap()) {
                const std::string u30 = tap->under30().lines("UNDER30 ", ngb::prof::g_prof_active.load(std::memory_order_relaxed));
                for (std::size_t at = 0; at < u30.size();) {
                    const std::size_t nl = u30.find('\n', at);
                    diag_note(u30.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
                    if (nl == std::string::npos) break;
                    at = nl + 1;
                }
            }
        }
        diag_log.flush();
    };
    bool game_frame_ever = false;   // latches on the first game frame; unlike have_game_frame it never resets (a path switch clears that one)
    boot::ExitMachine exit_sm;
    present::SplashStage exit_stage = present::SplashStage::Start;
    platform::QuitReason exit_reason = platform::QuitReason::None;
    int rc = 0;
    // Boot progress from the presenter (boot_progress.h): guest counters polled once a second become ticks when they
    // move (files, threads, flips, pipelines; not kernel calls or vblanks, which move even in a wait loop); the first
    // guest or renderer flip is FirstDraw, kTitleFlips presented renderer flips are TitleFrame, 5 s more is Done.
    struct {
        unsigned long long c[NGB_BOOT_LIVE_COUNTERS] = {};
        u64 next_ms = 0, title_ms = 0, pipes = 0, rflips = 0;
        unsigned long long frozen_guest_ms = ~0ull;
        u64 frozen_since = 0, frozen_logged = 0;
    } bp;
    // The Info page's "Effective values" (src/gfx/effective_state.hpp plus the live numbers): rebuilt once a second and when the menu opens.
    // Live numbers are kept from the last moment the game was running: the menu parks the game, so a paused reading would say 0.
    struct { double game_fps = -1, speed_pct = -1, pres_fps = -1, cpu_ms = -1, gpu_ms = -1; u64 wall_ms = 0; long long guest_ms = -1; } live;
    auto refresh_effective = [&](u64 t) {
        if (!ngb_boot_parked() && have_game_frame) {
            live.game_fps = guest_rate.rate_fps();
            const long long gm = ngb_boot_guest_ms();
            if (live.wall_ms && t > live.wall_ms && live.guest_ms >= 0 && gm >= live.guest_ms)
                live.speed_pct = 100.0 * static_cast<double>(gm - live.guest_ms) / static_cast<double>(t - live.wall_ms);
            live.wall_ms = t;
            live.guest_ms = gm;
            const double fm = session.ctl().hud.mean(30);
            live.pres_fps = fm > 0 ? 1000.0 / fm : -1;
            live.cpu_ms = session.ctl().hud.mean_cpu(30);
            live.gpu_ms = session.ctl().hud.mean_gpu(30);
        } else {
            live.wall_ms = 0;   // a paused stretch must not count as slow game speed
        }
        const gfx::EffectiveDisplay e = effective_now();
        overlay::Menu::InfoRows r;
        char b[96];
        auto add = [&](const char* k, const std::string& v) { r.emplace_back(k, v); };
        auto num = [&](double v, const char* f) { if (v < 0) return std::string("n/a"); std::snprintf(b, sizeof b, f, v); return std::string(b); };
        std::snprintf(b, sizeof b, "%.2f x (%dp)%s", e.scale, e.internal_h, e.scale_clamped ? " clamped" : "");
        add("Render scale", b);
        std::snprintf(b, sizeof b, "%dx%d", e.internal_w, e.internal_h);
        add("Internal resolution", b + std::string(actual_w > 0 && (actual_w != e.internal_w || actual_h != e.internal_h) ? " MISMATCH" : ""));
        std::snprintf(b, sizeof b, "%dx%d", e.swapchain_w, e.swapchain_h);
        add("Output / swapchain", b);
        std::snprintf(b, sizeof b, "%dx%d at %d,%d", e.picture.w(), e.picture.h(), e.picture.x0, e.picture.y0);
        add("Picture", b + std::string(e.widescreen_booted ? " (16:9)" : " (4:3 bars)") + (e.widescreen_restart ? " restart pending" : ""));
        add("Frame-rate lock", std::to_string(e.fps_cap) + " fps (" + settings::to_string(e.fps_mode) + ")");
        add("Preset", settings::to_string(e.preset));
        add("Anti-aliasing", e.msaa > 1 ? std::to_string(e.msaa) + "x MSAA" : std::string("off"));
        add("Anisotropy", std::to_string(e.aniso) + "x");
        add("Upscaler", !(fsr_on || stable30_fsr) ? std::string("linear") : fsr_failure.empty() ? std::string("FSR 1 (EASU + RCAS)")
                                                                                                          : "linear (FSR failed)");
        add("Stable 30 (EXPERIMENTAL)", !stable30_on ? std::string("off")
                                      : "level " + std::to_string(stable30.level()) + " (" + stable30.level_name() + ")");
        add("Movie upscaler", quality_base.movie_fsr ? std::string("FSR 1 (EASU + RCAS)") : std::string("linear"));
        add("Master volume", std::to_string(audio.gain.percent()) + " %");
        add("Room reverb", audio.room_reverb ? "on" : "off");
        add("Camera", std::to_string(session.applied().input.camera_sensitivity) + " %" + (session.applied().input.invert_camera_y ? ", Y inverted" : ""));
        add("Game fps (guest flips/s)", num(live.game_fps, "%.1f"));
        add("Game speed", num(live.speed_pct, "%.0f %%"));
        add("Presenter fps", num(live.pres_fps, "%.1f"));
        add("CPU ms / GPU ms", num(live.cpu_ms, "%.1f") + " / " + num(live.gpu_ms, "%.1f"));
        if (clocks.ok() && session.menu().is_open()) {
            uint32_t c = 0, g = 0, em = 0;
            const bool oc = clocks.get_hz(platform::ClockDomain::Cpu, &c), og = clocks.get_hz(platform::ClockDomain::Gpu, &g);
            const bool oe = clocks.get_emc_hz(&em);
            std::snprintf(b, sizeof b, "CPU %s / GPU %s / EMC %s MHz", oc ? std::to_string(c / 1000000).c_str() : "n/a",
                          og ? std::to_string(g / 1000000).c_str() : "n/a", oe ? std::to_string(em / 1000000).c_str() : "n/a");
            add("Clocks (read back)", b);
        }
        session.set_effective_rows(std::move(r));
    };
    auto poll_progress = [&](u64 t) {
        if (t < bp.next_ms) return;
        bp.next_ms = t + 1000;
        unsigned long long c[NGB_BOOT_LIVE_COUNTERS] = {};
        if (ngb_boot_live_counters(c, NGB_BOOT_LIVE_COUNTERS)) {
            char b[96];
            if (c[4] != bp.c[4]) { std::snprintf(b, sizeof b, "files opened %llu", c[4]); boot_progress_tick(b); }
            if (c[2] != bp.c[2]) { std::snprintf(b, sizeof b, "guest threads %llu", c[2]); boot_progress_tick(b); }
            if (c[6] != bp.c[6]) { std::snprintf(b, sizeof b, "guest flips %llu", c[6]); boot_progress_tick(b); }
            guest_rate.sample(t, c[6]);
            unsigned long long gs_frames = 0, gs_ticks = 0;
            unsigned gs_now = 1;
            ngb_boot_game_speed(&gs_frames, &gs_ticks, &gs_now);
            game_ticks.sample(t, gs_ticks);
            // The HUD's game line: only while the game draws and is not parked by the menu (a parked guest is 0 fps by design).
            const bool live = have_game_frame && !ngb_boot_parked();
            session.ctl().hud.set_game_fps(live ? guest_rate.rate_fps() : -1);
            session.ctl().hud.set_game_speed(live && gs_ticks ? game_ticks.rate_fps() / 60.0 : -1);
            session.ctl().hud.set_render_scale(dyn_res_on ? dyn_res.scale() : quality_base.scale);
            refresh_effective(t);
            std::memcpy(bp.c, c, sizeof c);
            // A guest clock that does not move while the boot runs: the guest host thread is blocked in host code (a
            // read, a decode, a host wait) or spins in lifted code that never reaches a checkpoint. Logged after 5 s,
            // then every 30 s (wait watch below names the open waits).
            if (c[8] != bp.frozen_guest_ms || ngb_boot_parked()) {
                bp.frozen_guest_ms = c[8];
                bp.frozen_since = t;
                bp.frozen_logged = 0;
            } else if (t - bp.frozen_since >= 5000 && (!bp.frozen_logged || t - bp.frozen_logged >= 30000)) {
                bp.frozen_logged = t;
                unsigned th = 0;
                char last[48] = {};
                ngb_boot_guest_position(&th, last, sizeof last);
                char l[224];
                std::snprintf(l, sizeof l, "WAIT guest-clock frozen at %llu ms by thread t%u for %llu s (last kernel call returned: %s; kernel_calls=%llu)",
                              c[8], th, (unsigned long long)((t - bp.frozen_since) / 1000), last, c[0]);
                boot_progress_log_line(l);
            }
        }
        ngb_boot_wait_report(5000, 30000, [](const char* l) { boot_progress_log_line(l); });
        const u64 rf = frames.flips();
        const boot::GameFrames::PipeCounters pc = frames.pipe_counters();
        if (pc.valid && pc.built != bp.pipes) {
            bp.pipes = pc.built;
            char b[96];
            std::snprintf(b, sizeof b, "pipelines built %llu queue %llu", (unsigned long long)pc.built, (unsigned long long)pc.queued);
            boot_progress_tick(b);
        }
        const BootStage st = boot_progress_get().stage;
        if (st == BootStage::Done || st == BootStage::Failed) return;
        char b[96];
        if ((c[6] > 0 || rf > 0) && (st == BootStage::GuestStart || st == BootStage::Kernel)) {
            std::snprintf(b, sizeof b, "guest flips %llu renderer flips %llu", c[6], (unsigned long long)rf);
            boot_progress_set(BootStage::FirstDraw, b);
        } else if (rf != bp.rflips && st == BootStage::FirstDraw) {
            std::snprintf(b, sizeof b, "renderer flips %llu presented=%d", (unsigned long long)rf, have_game_frame ? 1 : 0);
            boot_progress_tick(b);
        }
        bp.rflips = rf;
        if (have_game_frame && rf >= kTitleFlips && boot_progress_get().stage == BootStage::FirstDraw) {
            std::snprintf(b, sizeof b, "renderer flips %llu", (unsigned long long)rf);
            boot_progress_set(BootStage::TitleFrame, b);
            bp.title_ms = t;
        } else if (bp.title_ms && t >= bp.title_ms + 5000 && boot_progress_get().stage == BootStage::TitleFrame) {
            std::snprintf(b, sizeof b, "renderer flips %llu", (unsigned long long)rf);
            boot_progress_set(BootStage::Done, b);
        }
    };
    while (appletMainLoop()) {
        // Vsync lock (ADR 0031): start the frame right after a display vsync, on every swap-interval-th one, so the
        // newest guest frame and the newest pad state go into a frame that waits at most one vsync in the queue.
        // A timeout (no vsync for 50 ms) presents anyway; PresentPacer::kVsyncSilentLimit timeouts in a row mean the
        // event never fires for us: the lock turns off for good (queue depth 2, blocking on the acquire as before).
        bool vsync_woke = false;   // this cycle starts on a real display vsync (not a timeout, not unlocked)
        sl.active = false;         // set again below when the scheduler decides this cycle
        if (pacer.vsync_locked()) {
            for (;;) {
                if (!vsync.wait(50'000'000ull)) {
                    if (pacer.on_vsync_timeout()) {
                        vsync.close();   // apply_pacing locks again only while the event is open
                        milestone("VSYNC_EVENT", "silent: lock off, queue depth 2");
                    }
                    break;
                }
                if (pacer.on_vsync(now_ns())) {
                    vsync_woke = true;
#if NGB_HAVE_PGRAPH_VK
                    sl.active = false;
                    if (sched_on) {
                        // Gameplay frames only: with the menu open, a parked guest or no GPU frames the loop presents on
                        // every vsync as before and the scheduler starts clean afterwards.
                        if (!frames.gpu_present() || ngb_boot_parked() || session.menu().is_open()) {
                            sched.reset();
                        } else {
                            auto done_now = [&] {   // a new finished frame waits: the guest's flip count, else the last taken one
                                unsigned long long c[NGB_BOOT_LIVE_COUNTERS] = {};
                                ngb_boot_live_counters(c, NGB_BOOT_LIVE_COUNTERS);
                                if (frames.gpu_fresh() && c[6] > sl.taken_flips) return c[6];
                                return frames.gpu_fresh() ? sl.taken_flips + 1 : sl.taken_flips;
                            };
                            present::PresentDecision sd = sched.on_vsync(now_ns(), done_now());
                            if (sd.act == present::PresentDecision::Act::Skip) continue;   // not a slot: the next vsync
                            if (sd.act == present::PresentDecision::Act::Wait) {
                                const std::int64_t w0 = now_ns();
                                while (!frames.gpu_fresh() && now_ns() - w0 < sd.grace_ns) svcSleepThread(250'000);
                                sd = sched.after_grace(now_ns(), done_now());
                            }
                            sl.active = true;
                            sl.fresh = sd.fresh;
                        }
                    }
#endif
                    break;
                }
            }
        }
        vsync_start_ns = now_ns();
#if NGB_HAVE_PGRAPH_VK
        if (grace.enabled() && !sched_on) {   // the scheduler does its own bounded wait
            // No fresh game frame at the wake although the game was keeping the cadence: wait up to the grace for it,
            // counted from the wake, so it is shown at the coming vblank and not one cadence later.
            const bool live = vsync_woke && have_gpu_frame && frames.gpu_present() && !ngb_boot_parked();
            bool fresh = live && frames.gpu_fresh();
            if (grace.begin(live, fresh)) {
                for (std::int64_t left; !fresh && (left = grace.left_ns(now_ns() - vsync_start_ns)) > 0;) {
                    svcSleepThread(std::min<std::int64_t>(left, 250'000));
                    fresh = frames.gpu_fresh();
                }
                grace.end(fresh);
            }
        }
#else
        (void)vsync_woke;
#endif
        const u64 t = now_ms();
        poll_progress(t);
        {
            // Memory peaks (ADR 0030 item n): the process's used memory and the heap, about once a second.
            static unsigned n = 0;
            if (n++ % 60 == 0) {
                sample_memory();
                used_peak = std::max<u64>(used_peak, used_memory());
                if (used_peak > g_used_peak.load(std::memory_order_relaxed)) g_used_peak.store(used_peak, std::memory_order_relaxed);
            }
        }
        if (profiler && t >= prof_next) {
            prof_next = t + 10000;
            prof_flush();
            diag_log.flush();
        }
        if (t >= diag_next) {
            diag_next = t + 60000;
            diag_block("periodic");
        }
        // UNDER30: the first flip after a park (menu, HOME) closes an interval that is not a frame (docs/perf/UNDER30.md).
        if (pgraph::PgraphTap* tap = ngb_boot_parked() ? frames.tap() : nullptr) tap->under30().note_gap();
        const int dt = static_cast<int>(t - last > 100 ? 100 : t - last);
        last = t;
        {
            // Frame-time readout (ADR 0029, 0031): the pacer's present-to-present interval (the same number PACING_STATS
            // reports, so the HUD and the log agree), one sample per presented frame, plus the busiest thread's CPU time
            // (guest, render, presenter) and the GPU's busy time over the same interval, kept apart. A loop pass that did
            // not present (a dropped frame, a mode change) adds no sample.
            double frame_ms = 0;
            if (pacer.take_interval_ms(&frame_ms)) {
                cpu_now[0] = thread_cpu_ns(boot_thread.handle);
                cpu_now[1] = thread_cpu_ns(g_render_thread.load(std::memory_order_acquire));
                cpu_now[2] = thread_cpu_ns(main_thread);
                const present::WorkSample ws = work.on_frame(cpu_now, gpu_load.busy(), frame_ms);
                session.ctl().push_frame_split(frame_ms, ws.cpu_ms, ws.gpu_ms);
                // Stable 30: the busiest thread's CPU time between two new game frames (summed over the presents between).
                if (stable30_on && ws.cpu_ms > 0) s30_acc.cpu_ms += ws.cpu_ms;
                if (have_game_frame) {
                    frame_stats.add(preset_label, pres->mode() == present::OutputMode::Docked, frame_ms);
                    {   // RC12 event trace / stall watchdog: a frame presented (the host harness counts it in host_frames)
                        const std::uint32_t np = ngb::prof::g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
                        ngb::etrace::event(ngb::etrace::kPresent, 0, np, 0);
                    }
                    if (profiler && sampler) {
                        // Per-frame breakdown for the profiler: CPU of the guest and render threads, the guest's waits on the
                        // renderer (flip and full ring) and on the wall clock at vblank, all as differences since the last frame.
                        pgraph::PgraphTap::Counters ptc;
                        if (pgraph::PgraphTap* tap = frames.tap()) ptc = tap->counters();
                        unsigned long long pvb = 0, prean = 0;
                        long long plw = 0, pnw = 0, pwaited = 0;
                        ngb_boot_vblank_clock(&pvb, &plw, &pnw, &prean, &pwaited);
                        const double wait_ms = (ptc.flip_wait_us + ptc.full_wait_us) / 1000.0;
                        ngb::prof::FrameTimes ft;
                        ft.frame = frame_ms;
                        ft.guest_cpu = (cpu_now[0] >= 0 && pf.cpu[0] >= 0) ? (cpu_now[0] - pf.cpu[0]) / 1e6 : 0;
                        ft.render = (cpu_now[1] >= 0 && pf.cpu[1] >= 0) ? (cpu_now[1] - pf.cpu[1]) / 1e6 : 0;
                        ft.gpu_wait = wait_ms - pf.wait_ms;
                        ft.vblank_wait = (pwaited - pf.vblank_ns) / 1e6;   // the sync pusher runs inside guest_cpu
                        pf.cpu[0] = cpu_now[0];
                        pf.cpu[1] = cpu_now[1];
                        pf.wait_ms = wait_ms;
                        pf.vblank_ns = pwaited;
                        profiler->frame(sampler->now_ms(), ft);
                        // The game's own frames: ms between guest flips (a flip seen during this presented frame; two in one
                        // presented frame share its time).
                        unsigned long long plc[NGB_BOOT_LIVE_COUNTERS] = {};
                        ngb_boot_live_counters(plc, NGB_BOOT_LIVE_COUNTERS);
                        pf.since_flip_ms += frame_ms;
                        if (plc[6] > pf.flips && pf.flips) {
                            const unsigned long long nf = plc[6] - pf.flips;
                            for (unsigned long long k = 0; k < nf && k < 8; ++k)
                                profiler->guest_flip(sampler->now_ms(), pf.since_flip_ms / static_cast<double>(nf));
                            pf.since_flip_ms = 0;
                        }
                        pf.flips = plc[6];
                    }
                    hitch_frame(frame_ms);
                }
                if ((dyn_res_on || movie_cap.enabled()) && t - dyn_prev.at_ms >= 500) {
                    const boot::GameFrames::RenderPhases rp = frames.render_phases();
                    if (rp.valid && dyn_prev.at_ms && rp.flips >= dyn_prev.flips) {
                        if (movie_cap.update(rp.movie_frames - movie_prev, rp.flips - dyn_prev.flips)) {
                            const gfx::NvQuality q = quality_now();
                            frames.set_quality(q);
                            char mb[128];
                            std::snprintf(mb, sizeof mb, "MOVIE_SCALE_CAP %s scale=%.3f panel_lines=%d changes=%llu",
                                          movie_cap.active() ? "on" : "off", q.scale, static_cast<int>(pres->extent().h),
                                          (unsigned long long)movie_cap.changes());
                            milestone("MOVIE_SCALE_CAP", mb + 16);
                            diag_note(mb);
                        }
                    }
                    if (rp.valid) movie_prev = rp.movie_frames;
                    // While a Stable 30 level holds the scale at the floor, dynamic resolution is not fed (the GPU time it
                    // would see is the floor's): it resumes from its own step when the mode is back at level 0.
                    const bool s30_holds = stable30_on && stable30.level() > 0;
                    // The same while the movie cap sets the scale: the GPU time is the cap's, not the controller's step.
                    if (dyn_res_on && rp.valid && rp.flips > dyn_prev.flips && dyn_prev.at_ms && !s30_holds && !movie_binds) {
                        const double gpu = (rp.gpu_us - dyn_prev.gpu_us) / 1000.0 / static_cast<double>(rp.flips - dyn_prev.flips);
                        const double fence = (rp.fence_ns - dyn_prev.fence_ns) / 1e6 / static_cast<double>(rp.flips - dyn_prev.flips);
                        if (dyn_cadence.on()) {   // rc13 fix 2 (b): the budget of the game's own cadence
                            unsigned long long gcf = 0, gct = 0;
                            unsigned gcn = 1;
                            ngb_boot_game_speed(&gcf, &gct, &gcn);
                            dyn_cadence.apply(dyn_res, dyn_plan_budget, gcn);
                        }
                        if (dyn_res.feed(gpu, static_cast<double>(t), fence)) {
                            const gfx::NvQuality q = quality_now();
                            frames.set_quality(q);
                            char b[256];
                            int bn = std::snprintf(b, sizeof b, "DYN_RES t_s=%.1f scale=%.3f ceiling=%.3f gpu_ms=%.2f budget_ms=%.1f changes=%d lockout_ms=%.0f",
                                                   (now_ms() - diag_t0) / 1000.0, q.scale, dyn_res.ceiling(), gpu, dyn_res.budget_ms(), dyn_res.changes(), dyn_res.lockout_ms());
                            if (dyn_res.fence_at_ms() > 0 && bn > 0 && bn < static_cast<int>(sizeof b))
                                std::snprintf(b + bn, sizeof b - static_cast<std::size_t>(bn), " fence_ms=%.2f fence_at_ms=%.1f fence_downs=%d",
                                              fence, dyn_res.fence_at_ms(), dyn_res.fence_downs());
                            milestone("DYN_RES", b + 8);
                            diag_note(b);
                        }
                    }
                    if (rp.valid) dyn_prev = {t, rp.flips, rp.gpu_us, rp.fence_ns};
                    else dyn_prev.at_ms = t;
                }
            }
        }

        if (focus_regain.update(appletGetFocusState() == AppletFocusState_InFocus)) {
            // Back from HOME, a library applet or sleep: the system may have dropped the performance configuration meanwhile.
            perf.apply_official(op_mode(), "focus-regain");
            rebase("focus-regain");
            perf_snap_t0 = now_ms();
            perf_snap_next = 0;
            perf_snap_tag = "focus-regain";
        }
        const present::OutputMode m = console_mode();
        if (m != pres->mode()) {
            const std::uint64_t retries0 = pres->stats().recreate_retries, fallbacks0 = pres->stats().recreate_fallbacks;
            const bool mode_ok = pres->set_mode(m);
            if (pres->stats().recreate_retries != retries0 || pres->stats().recreate_fallbacks != fallbacks0)
                milestone("SWAPCHAIN_RETRY", std::string("mode=") + present::mode_name(m) + " fallback=" +
                                                 (pres->stats().recreate_fallbacks != fallbacks0 ? "1" : "0") + " ok=" + (mode_ok ? "1" : "0"));
            if (!mode_ok) {
                milestone(ms::kFail, "swapchain-recreate");
                rc = 1;
                break;
            }
            // The official configuration of the new mode first, then the overclock's own mode change on top (a user profile wins).
            perf.apply_official(m == present::OutputMode::Docked ? platform::OpMode::Docked : platform::OpMode::Handheld, "mode-change");
            rebase("mode-change");
            session.set_mode(to_settings(m));
            clocks.diag_snapshot("perf mode-change");
            perf_snap_t0 = now_ms();
            perf_snap_next = 0;
            perf_snap_tag = "mode-change";
            apply_quality(settings::resolve(session.applied(), to_settings(m)));   // the profile follows the mode
            refresh_preset();
            log_effective("dock-change");
            diag_note(std::string("DOCK_CHANGE mode=") + present::mode_name(m) + " preset=" + preset_label);
            session.set_surface(pres->extent().w, pres->extent().h);
            milestone(ms::kModeChange, std::string("mode=") + present::mode_name(m));
        }

        // The newest pad sample: the guest's vblank hook keeps it fresh; this loop polls itself only when it is older
        // than a vblank and a bit (guest parked by the menu, not started yet, or running below 60).
        bool pad_connected = false;
        const platform::SwitchPadState ps = pump.latest(20'000'000, &pad_connected);
        overlay::PadFrame pf;
        pf.buttons = ps.buttons;
        pf.lx = ps.lx;
        pf.ly = ps.ly;
        {
            // Quit policy: the boot context as of the previous pass (stalled watchdog, details view, first game frame).
            platform::BootContext bc;
            bc.have_game_frame = game_frame_ever;
            bc.stalled = present::splash_stalled(bi);
            bc.details_on = boot_ui.view() == present::BootView::Full;
            session.set_boot_context(bc);
        }
        if (!cheat_engine) {   // RC13: once the image hash is known (the boot loads it early), the table's rows for it
            char h[48];
            if (ngb_boot_game_image_hash(h, sizeof h) > 0) {
                const std::string disc_hash = h;
                const std::vector<cheats::Row>& rows = cheats::rows_for(cheat_table, disc_hash);
                cheat_engine.reset(new cheats::Engine(cheat_patcher, rows));
                std::vector<overlay::CheatText> texts;
                const std::string wanted = "," + session.applied().cheats.rows + ",";
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    texts.push_back({rows[i].id, rows[i].label, rows[i].help});
                    if (wanted.find("," + rows[i].id + ",") != std::string::npos) cheat_engine->set_row(i, true);   // a wish until the master is on
                }
                session.menu().set_cheat_rows(std::move(texts));
                milestone("CHEATS", "rows=" + std::to_string(rows.size()) + " master=off");   // the hash itself is not logged
            }
        }
        const overlay::OverlayOutput out = session.update(dt, pf);
        if (session.take_cheat_kill() && cheat_engine) {   // ZL+ZR+Minus held for a second, menu open or not
            cheat_engine->kill();
            session.menu().cheats_killed();
            milestone("CHEATS", "killed by chord: every patch reverted, master off");
            cheat_sync();
        }
        session.set_cheat_kill_armed(cheat_engine && cheat_engine->master());   // takes effect from the next frame
        if (session.menu().is_open() != was_open) {
            was_open = session.menu().is_open();
            if (was_open) refresh_effective(now_ms());
            milestone(was_open ? ms::kOverlayOpen : ms::kOverlayClose, "");
            milestone(ms::kGamePause, std::string("requested=") + (session.pause_requested() ? "1" : "0") +
                                          " parked=" + (ngb_boot_parked() ? "1" : "0"));
        }
        // Game input (F5): the overlay's verdict (neutral while the menu is open, chord stripped, held-at-close buttons
        // swallowed) becomes the pump's filter; the pump publishes every sample through it to the Xbox pad the USB/XID
        // model reads (and re-publishes the newest one now). Its rumble comes back to the pad.
        {
            platform::InputPump::Filter f;
            f.block = out.block_game_input;
            f.chord = out.chord;
            f.swallow = out.swallow;
            f.kill_chord = cheat_engine && cheat_engine->master() ? platform::kCheatKillChord : 0;   // RC13: hidden from the game while held
            f.cfg = platform::input_config_from(session.applied().input);
            pump.set_filter(f);
            platform::RumbleValue rv;
            pump.take_rumble(f.cfg.rumble_strength, rv, [](const platform::RumbleValue& v) { pad.rumble(v); });
        }
        (void)pad_connected;
        const bool done = job.done.load(std::memory_order_acquire);
        if (done && !was_done) {
            was_done = true;
            milestone("BOOT_DONE", "rc=" + std::to_string(job.rc));
            {
                // The guest run ended (time limit, error, relaunch, unimplemented service): before a title frame that is a
                // failed boot; the status's first line says why.
                const BootStage st = boot_progress_get().stage;
                if (ngb_boot_relaunch_requested()) {
                    boot_progress_tick("the title asked to restart itself (first boot)");
                } else if (st != BootStage::Done && st != BootStage::Failed) {
                    std::string first(job.status);
                    first = "run ended rc=" + std::to_string(job.rc) + ": " + first.substr(0, first.find('\n'));
                    boot_progress_set(have_game_frame ? BootStage::Done : BootStage::Failed, first.c_str());
                }
            }
            if (ngb_boot_relaunch_requested()) {
                // First boot on a fresh root: the title set up its cache partition and quick-reboots into itself.
                if (boot::should_relaunch(true, relaunches) && set_next_load_self(argv0, relaunches)) {
                    milestone("RELAUNCH", "count=" + std::to_string(relaunches + 1));
                    arm_marker(relaunches + 1);
                    // Keep drawing with the restart notice for a few seconds, then leave (the loader starts us again).
                    relaunch_exit_at = now_ms() + boot::kRelaunchShowMs;
                    milestone("RELAUNCH_NOTICE", "ms=" + std::to_string(boot::kRelaunchShowMs));
                } else {
                    milestone("RELAUNCH_SKIPPED", "count=" + std::to_string(relaunches) +
                                                      " next_load=" + (envHasNextLoad() ? "1" : "0"));
                    // No chained start (forwarder, emulator, limit reached): say so and exit instead of waiting forever.
                    if (boot::relaunch_action(true, false) == boot::RelaunchAction::ExitWithMessage) {
                        milestone("SETUP_DONE", boot::kSetupDoneMessage);
                        boot_progress_set(BootStage::Done, boot::kSetupDoneMessage);   // a notice, not the failure screen
                        setup_exit_at = now_ms() + boot::kSetupDoneShowMs;
                    }
                }
            }
        }
        if (relaunch_exit_at && now_ms() >= relaunch_exit_at) {
            milestone("RELAUNCH_NOTICE_DONE", "chaining");
            break;
        }
        if (setup_exit_at && now_ms() >= setup_exit_at) {
            milestone("EXIT", "reason=first-boot-setup-done");
            break;
        }
        // Self-test: the mode is over (checkpoints done, watchdog, or its time): write the result, then leave through the normal quit
        // path below (saves flush); the next mode starts by chain-loading this NRO again.
        if (st_on && !st_ended) {
            const std::string why = st_session.should_end(static_cast<std::int64_t>(now_ms()));
            if (!why.empty()) {
                st_ended = true;
                const bool more = st_session.end(st_session.verdict(why));
                milestone("SELFTEST_END", "why=" + why + " more=" + (more ? "1" : "0"));
                if (more && !set_next_load_self(argv0, 0)) milestone("SELFTEST_END", "relaunch=unavailable");
                session.request_exit();
            }
        }
        // Quitting is deliberate (quit_policy.hpp): the menu's Exit entry, '+' and '-' held 3 s, or '+' held 2 s on a stalled or
        // detailed boot before the first game frame. A short '+' is the game's Start and never gets here.
        if (exit_sm.update(session.quit_reason() != platform::QuitReason::None, now_ms())) {
            exit_stage = bi.stage;
            exit_reason = session.quit_reason();
            milestone(ms::kExitRequested, std::string("reason=") + platform::quit_reason_name(exit_reason));
            milestone("EXIT", boot::ExitMachine::log_detail(platform::quit_reason_name(exit_reason), present::splash_stage_name(exit_stage)));
            break;
        }

        // The newest flipped game frame, if the renderer produced one; the last one is re-presented while the guest
        // is parked or between flips.
        bool gpu_path = false;
#if NGB_HAVE_PGRAPH_VK
        gpu_path = compositor && compositor->is_open() && frames.gpu_present() && frames.kind() == boot::GameFrames::Kind::Vulkan &&
                   pres->gpu_capable();
        // The scheduler (when it decided this cycle) says whether a new game frame goes in; a repeat leaves it queued.
        const bool took_gpu = gpu_path && (!sl.active || sl.fresh) && frames.take_gpu(&gpu_frame);
        if (sl.active) {
            if (took_gpu) {
                unsigned long long c[NGB_BOOT_LIVE_COUNTERS] = {};
                ngb_boot_live_counters(c, NGB_BOOT_LIVE_COUNTERS);
                sl.taken_flips = std::max(sl.taken_flips + 1, c[6]);
            } else if (sl.fresh) {
                ++sl.denied;
            }
            sl.present_start_ns = now_ns();
        }
        if (took_gpu) last_frame_ms = now_ms();
        if (gpu_path) {
            ++present_count.total;
            if (took_gpu) {
                ++present_count.unique;
                if (present_count.dup_run >= 3) ++present_count.runs_ge3;
                present_count.dup_run = 0;
            } else {
                ++present_count.dup;
                present_count.dup_run_max = std::max(present_count.dup_run_max, ++present_count.dup_run);
            }
        }
        if (stable30_on) {
            // One sample per new game frame shown: the time since the previous one (a multiple of the display's vblank
            // under the vsync lock: 33.3 ms on time at 30, 50 ms when the frame missed its slot). A parked guest (menu
            // open, HOME) and the first frame after one are not gameplay.
            const std::int64_t s30_now = now_ns();
            if (took_gpu) {
                // GPU ms per flip since the previous sample: the renderer's timestamp queries, the number dynamic
                // resolution and the 20 ms knee are based on (0 when the device has none: the gate then passes).
                const boot::GameFrames::RenderPhases rp30 = frames.render_phases();
                const double gpu30 = rp30.valid && rp30.flips > s30_acc.flips && s30_acc.flips
                                         ? (rp30.gpu_us - s30_acc.gpu_us) / 1000.0 / static_cast<double>(rp30.flips - s30_acc.flips) : 0.0;
                if (s30_acc.take_ns && !ngb_boot_parked() && !session.menu().is_open())
                    stable30.frame({(s30_now - s30_acc.take_ns) / 1e6, s30_acc.cpu_ms, gpu30});
                s30_acc = {s30_now, 0, rp30.valid ? rp30.flips : 0, rp30.valid ? rp30.gpu_us : 0};
            } else if (ngb_boot_parked()) {
                s30_acc.take_ns = 0;
            }
            // An MSAA step (off at level 2, back on above it) only while every known pipeline recipe is built at the
            // other sample count too (#298 prewarm of both preset counts, kept current by keep_other_msaa_warm), so a
            // step never compiles in play. Checked twice a second.
            if (quality_base.msaa > 1 && s30_now - s30_ready_ns >= 500'000'000) {
                s30_ready_ns = s30_now;
                const boot::GameFrames::PipeCounters spc30 = frames.pipe_counters();
                const bool ready = spc30.valid && spc30.prewarm_other_ready && spc30.prewarm_left == 0 && spc30.queued == 0;
                stable30.set_up_blocked(!ready && stable30.level() >= 2);
                const bool offer = ready || stable30.level() >= 2;
                if (offer != stable30_msaa_ready) {
                    stable30_msaa_ready = offer;
                    stable30.set_available(gfx::stable30_available(quality_base, stable30_floor, offer));
                    milestone("STABLE30_MSAA_READY", offer ? "1" : "0");
                }
            }
            const int s30_before = stable30.level(), s30_reverts = stable30.reverts();
            if (stable30.tick(static_cast<double>(s30_now) / 1e6)) {
                // rc13 fix 2 (a), opt-in: the pin released, dynamic resolution climbs from its floor (not its stale step).
                if (dyn_res_on) dyn_cadence.on_stable30_step(s30_before, stable30.level(), dyn_res, static_cast<double>(now_ms()));
                const gfx::NvQuality q = quality_now();
                frames.set_quality(q);
                char sb[512];
                std::snprintf(sb, sizeof sb, "STABLE30 step=%s level=%d (%s) from=%d scale=%.3f msaa=%d pcf=%d aniso=%d fsr=%d %s",
                              stable30.level() > s30_before ? "down" : stable30.reverts() > s30_reverts ? "revert" : "up",
                              stable30.level(), stable30.level_name(), s30_before,
                              q.scale, q.msaa, q.shadow_pcf ? 1 : 0, q.anisotropy, stable30_fsr ? 1 : 0, stable30.diag_fields().c_str());
                milestone("STABLE30", sb + 9);
                diag_note(sb);
            }
        }
        if (took_gpu && phase_lock_on && pacer.vsync_locked() && gpu_frame.ready_ns > 0)
            ngb_boot_vblank_phase_nudge(phase_lock.on_frame(gpu_frame.ready_ns, vsync_start_ns));
        if (took_gpu && !have_gpu_frame) {
            have_gpu_frame = true;
            milestone("FIRST_GAME_FRAME", std::to_string(gpu_frame.w) + "x" + std::to_string(gpu_frame.h) + " gpu");
        }
        if (have_gpu_frame && (gpu_frame.w != actual_w || gpu_frame.h != actual_h)) {   // the renderer's real output size changed
            actual_w = gpu_frame.w;
            actual_h = gpu_frame.h;
            log_effective("frame-size");
        }
        if (have_gpu_frame) have_game_frame = game_frame_ever = true;
#endif
        if (!gpu_path && frames.take(game_frame) && !have_game_frame) {
            have_game_frame = game_frame_ever = true;
            milestone("FIRST_GAME_FRAME", std::to_string(game_frame.w) + "x" + std::to_string(game_frame.h));
        }
        if (game_frame_ever) { session.game_frame_seen(); renderer_guard.disarm(); }   // ends a crash loop before the first game frame (Session::boot_safe_mode)
        {   // Overclock read-back (diagnostics only): clocks as the system reports them right after a profile change, then 2 / 10 / 30 s
            // later, to show whether the rates moved at all and whether the system took them back (apm reasserting its own).
            static settings::OverclockProfile oc_seen = settings::OverclockProfile::Off;
            static u64 oc_change_ms = 0;
            static int oc_settle = 0;
            static const u64 kSettleMs[3] = {2000, 10000, 30000};
            const settings::OverclockProfile cur = session.overclock_profile();
            const u64 tn = now_ms();
            if (cur != oc_seen) {
                oc_seen = cur;
                clocks.diag_snapshot((std::string("profile=") + oc_name() + " just-applied").c_str());
                oc_change_ms = tn;
                oc_settle = 0;
            } else if (oc_change_ms && oc_settle < 3 && tn - oc_change_ms >= kSettleMs[oc_settle]) {
                clocks.diag_snapshot((std::string("profile=") + oc_name() + " settle+" + std::to_string(kSettleMs[oc_settle] / 1000) + "s").c_str());
                ++oc_settle;
            }
            // rc11b: OC_SAMPLE once a minute, always on (three clock reads and the sensors: cheap), so the log shows whether
            // something outside the game pulls the clocks down during play.
            static platform::OcSampleTimer oc_sample;
            static const u64 oc_sample_t0 = tn;   // rc11b: boot_start_ms is on another time base (every sample said t_s=0)
            if (oc_sample.due(tn)) {
                static const platform::ClockDomain kDom[3] = {platform::ClockDomain::Cpu, platform::ClockDomain::Gpu, platform::ClockDomain::Emc};
                uint32_t hz[3] = {0, 0, 0};
                for (int i = 0; i < 3; ++i) if (!clocks.get_hz(kDom[i], &hz[i])) hz[i] = 0;
                ngb::etrace::event(ngb::etrace::kClock, 0, hz[0] / 1000000u, (hz[1] / 1000000u) | (std::uint64_t(hz[2] / 1000000u) << 32));
                platform::ClockSensors sn;
                const bool have_sn = clocks.read_sensors(&sn);
                const std::string line = platform::oc_sample_line(tn - oc_sample_t0, session.overclock_status(), hz, sn, have_sn);
                milestone("OC_SAMPLE", line.substr(sizeof("OC_SAMPLE")));
                diag_note(line);
            }
        }
        {   // rc10: official CPU boost (FastLoad) while the game boots; Normal from the first game frame, before the remembered
            // overclock below reads its stock clocks. In game only with NGB_BOOST_INGAME=1 (the GPU drops to 76.8 MHz while boosted).
            platform::BoostInputs bin;
            bin.booting = !have_game_frame;
            bin.failed = done && !have_game_frame;
            const boot::GameFrames::PipeCounters bpc = frames.pipe_counters();
            const u64 tb = now_ms();
            bin.ingame_load = have_game_frame && ((bpc.valid && bpc.prewarm_left > 0) || (last_frame_ms && tb - last_frame_ms >= 500));
            bin.allow_ingame = boost_ingame;
            bin.user_overclock = session.overclock_profile() != settings::OverclockProfile::Off;
            bin.menu_open = session.menu().is_open();
            bin.official_cpu_khz = perf.official_cpu_khz();
            perf.update_boost(bin);
            session.set_cpu_boost(perf.boost() == platform::CpuBoost::FastLoad);
            static const u64 kPerfSnapMs[2] = {2000, 10000};
            if (perf_snap_next < 2 && tb - perf_snap_t0 >= kPerfSnapMs[perf_snap_next]) {
                clocks.diag_snapshot(("perf " + perf_snap_tag + "+" + std::to_string(kPerfSnapMs[perf_snap_next] / 1000) + "s boost=" +
                                      platform::cpu_boost_name(perf.boost()) + " conf=" + platform::perf_config_text(perf.config())).c_str());
                ++perf_snap_next;
            }
        }
        if (have_game_frame && !oc_boot_done) {
            // OC-1 (founder 2026-12-17): the title is up; apply the overclock profile the player chose and remembered earlier
            // (not when L+R+Minus was held at boot, nor after an unclean last session; the footer says which).
            oc_boot_done = true;
            session.apply_remembered_overclock();
            diag_note(std::string("OC_BOOT remembered_applied=") + (session.overclock_profile() != settings::OverclockProfile::Off ? "1" : "0") +
                      " skipped=" + (session.overclock_skipped() ? "1" : "0") + " safe_mode=" + (session.overclock_safe_mode() ? "1" : "0") +
                      " oc_crashes=" + std::to_string(session.overclock_crashes()) + " last_crashed=" + (session.overclock_marker_crash() ? "1" : "0") +
                      " crash_loop=" + (session.crash_loop() ? "1" : "0") + " overclock=" + oc_name() +
                      " extmgr=" + (session.overclock_status().ext_name.empty() ? std::string("none") : session.overclock_status().ext_name +
                      " extmgr_api=" + std::to_string(session.overclock_status().ext_api)));
        }
        dl.clear();
        {
            // The splash: stage, elapsed and stall from the boot instrumentation; gone once the game's first frame is up.
            const u64 tn = boot_progress_now_ms();   // the clock BootProgress's times use
            const BootProgress bp = boot_progress_get();
            bi.stage = splash_stage(bp.stage);
            bi.elapsed_ms = tn > bp.boot_start_ms ? tn - bp.boot_start_ms : 0;
            bi.stall_ms = tn > bp.last_progress_ms ? tn - bp.last_progress_ms : 0;
            bi.stalled = bp.stalled;
            copy_last_lines(bi, bp, 0);
            const bool setup_done = setup_exit_at != 0;   // first-time setup finished, the player starts the game again
            const bool failed = boot::splash_failed(done && job.rc != 0, false, setup_done);
            if (failed) bi.stage = present::SplashStage::Failed;
            if (setup_done && bi.stage == present::SplashStage::Failed) bi.stage = present::SplashStage::Done;
            static bool fail_logged = false;   // once: why the splash says "could not start", before it waits or exits
            if (bi.stage == present::SplashStage::Failed && !fail_logged) {
                fail_logged = true;
                const char* where = "boot-stage";   // a FAIL milestone (present, swapchain) or a stage set elsewhere
                if (chain_failed) where = "setup-chain-dropped";
                else if (game_bad) where = "game-files";
                else if (ngb_boot_relaunch_requested()) where = "setup-restart";   // the first-boot restart with no loader to chain
                else if (failed) where = "guest-setup";
                else if (done) where = "guest-run-ended";
                std::string reason = std::string("stage_detail=") + bp.detail;
                if (done) reason += " status=" + std::string(job.status);
                const std::string line = boot::boot_fail_line(where, job.rc, reason);
                boot_progress_log_line(line.c_str());
                diag_note(line);
                diag_log.flush();
            }
            // rc4: black unless a trigger fires (8 s without a game frame, stall, Y held, show_boot_details); the pad is polled above on every pass.
            present::BootUiInput ui_in;
            ui_in.elapsed_ms = bi.elapsed_ms;
            ui_in.stage = bi.stage;
            ui_in.stalled = present::splash_stalled(bi);
            ui_in.y_held = (ps.buttons & platform::SW_Y) != 0;
            ui_in.have_game_frame = have_game_frame;
            ui_in.notice = !budget_warning.empty();
            if (relaunch_exit_at) {   // the restart notice, over the black screen and over everything else
                ui_in.banner = true;
                bi.banner = boot::kRelaunchMessage;
            } else if (setup_done) {   // "First-time setup finished: start Ninja Gaiden Black again", until the exit
                ui_in.banner = true;
                bi.banner = boot::kSetupDoneMessage;
            }
            const present::BootView bview = boot_ui.update(ui_in);
            if (bview != present::BootView::Hidden) {
                bi.running = !done;
                bi.status = budget_warning + (failed ? std::string(job.status) : bi.stage == present::SplashStage::Failed ? std::string(bp.detail) : std::string());
                bi.mode = pres->mode();
                bi.pause_requested = session.pause_requested();
                bi.paused = ngb_boot_parked() != 0;
                bi.frame = pres->stats().frames;   // not drawn on the splash; kept for the diagnostics
                present::build_boot_view(dl, pres->extent(), bi, bview);
            }
        }
        {   // rc7: "Preparing shaders... N" while pipelines compile or recipes wait (NGB_SHADER_PROGRESS=0 hides it).
            static const bool shader_line = [] { const char* e = std::getenv("NGB_SHADER_PROGRESS"); return !(e && e[0] == '0'); }();
            static present::ShaderProgress shader_progress;
            const boot::GameFrames::PipeCounters spc = frames.pipe_counters();
            if (shader_line && spc.valid && shader_progress.update(spc.queued + spc.prewarm_left, boot_progress_now_ms()))
                present::build_shader_progress(dl, pres->extent(), shader_progress.shown_left());
        }
        session.draw(dl);
        // Software hold only when the display cannot hold frames itself (no swap interval): never present earlier than
        // the previous present plus the cadence (PresentPacer). With FIFO interval N the display does it.
        if (const std::int64_t w = pacer.wait_before_present(now_ns())) svcSleepThread(w);
        bool presented = false;
#if NGB_HAVE_PGRAPH_VK
        bool recorded = true;   // false only when the compositor itself failed (not a dropped or out-of-date frame)
        if (gpu_path) {
            presented = pres->present_gpu([&](const present::GpuTarget& t, present::GpuTargetState* st) {
                pgraph::GpuFrameHandle f;
                f.kind = gpu_frame.kind;
                f.aux[0] = gpu_frame.aux[0];
                f.aux[1] = gpu_frame.aux[1];
                f.image = gpu_frame.image;
                f.view = gpu_frame.view;
                f.format = gpu_frame.format;
                f.layout = gpu_frame.layout;
                f.w = gpu_frame.w;
                f.h = gpu_frame.h;
                const gfx::PicRect pr = gfx::picture_rect(t.extent.w, t.extent.h, widescreen_booted);
                const pgraph::Compositor::Picture pic{pr.x0, pr.y0, pr.x1, pr.y1};
                compositor->set_fsr_prewarm(stable30_on);   // Stable 30: the FSR objects before the level that needs them
                recorded = compositor->record(t, have_gpu_frame ? &f : nullptr, dl, present::kBootClear,
                                             fsr_on || stable30_fsr ? pgraph::Compositor::Filter::Fsr : pgraph::Compositor::Filter::Linear,
                                             st, &pic);
                if ((fsr_on || stable30_fsr) && fsr_failure.empty() && !compositor->fsr_error().empty()) {   // once: FSR failed, linear from now on
                    fsr_failure = compositor->fsr_error();
                    milestone("UPSCALER", "linear reason=" + fsr_failure);
                }
                return recorded;
            });
            if (!presented && !recorded && !display.gpu_fatal()) {
                // Not a device loss: the GPU path itself failed. Back to readback per flip, CPU composition.
                milestone("PRESENT_PATH", "readback reason=gpu-present-failed " + compositor->error());
                frames.set_gpu_present(false);
                gpu_path = false;
                have_gpu_frame = false;
                have_game_frame = false;
                continue;
            }
        }
#endif
        if (!gpu_path)
        {
            const gfx::PicRect pr = gfx::picture_rect(pres->extent().w, pres->extent().h, widescreen_booted);
            presented = have_game_frame ? pres->present_over(&game_frame, dl, present::kBootClear,
                                                             present::Presenter::Picture{pr.x0, pr.y0, pr.x1, pr.y1})
                                        : pres->present(dl, present::kBootClear);
        }
        // R-06: Vulkan failed mid-run. The renderer switches to the CPU on its own thread (GameFrames::gpu_lost);
        // the presenter switches to the framebuffer here, and the device goes once the renderer has released it.
        bool lost = frames.gpu_lost();
        if (!presented && display.gpu_fatal()) lost = true;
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
            apply_pacing(settings::resolve(session.applied(), to_settings(pres->mode())), true);   // the new backend's interval
            continue;
        }
        if (frames.gpu_lost()) {
            frames.release_lost_gpu();
#if NGB_HAVE_PGRAPH_VK
            if (compositor) compositor->close();   // its objects live on the lost device
            have_gpu_frame = false;
#endif
            display.release_vulkan();
        }
        // Acquire timeout or OUT_OF_DATE at present: the frame was dropped and the next one recreates the swapchain.
        if (!presented && !lost && display.frame_dropped()) continue;
        if (!presented) {
            milestone(ms::kFail, "present");
            rc = 1;
            break;
        }
        pacer.on_presented(now_ns());
#if NGB_HAVE_PGRAPH_VK
        if (sl.active) {
            // What the display really did: the wall time between two presents that carried a new frame, in vblanks, and
            // how long this cycle took from the take to the present's return (a FIFO queue that backs up shows here).
            const std::int64_t pn = now_ns();
            const double pms = (pn - sl.present_start_ns) / 1e6;
            sl.present_ms_max = std::max(sl.present_ms_max, pms);
            sl.present_ms_sum += pms;
            ++sl.present_n;
            if (took_gpu) {
                if (sl.last_fresh_ns) {
                    const long vb = std::lround(static_cast<double>(pn - sl.last_fresh_ns) / static_cast<double>(present::kVblankNs));
                    ++sl.wall_held[std::min<long>(std::max<long>(vb, 1), 5)];
                }
                sl.last_fresh_ns = pn;
            }
        } else {
            sl.last_fresh_ns = 0;   // menu, park: the next interval is not a frame
        }
#endif
        if (follow.enabled() && !sched_on) {
            // The game's flips since the previous present decide the presenter's interval (60 target only; a 30 profile,
            // an open menu or a parked guest keep the profile's own).
            unsigned long long flc[NGB_BOOT_LIVE_COUNTERS] = {};
            ngb_boot_live_counters(flc, NGB_BOOT_LIVE_COUNTERS);
            const unsigned long long d_flips = follow_flips && flc[6] > follow_flips ? flc[6] - follow_flips : 0;
            follow_flips = flc[6];
            const int f_before = follow.interval();
            if (profile_interval != 1 || session.menu().is_open() || ngb_boot_parked()) follow.reset();
            else follow.update(static_cast<double>(now_ns()) / 1e6, d_flips);
            if (follow.interval() != f_before) {
                apply_pacing(settings::resolve(session.applied(), to_settings(pres->mode())), false);
                char fb[160];
                std::snprintf(fb, sizeof fb, "PACE_FOLLOW interval=%d game_fps=%.1f changes=%llu bounces=%llu need_one_windows=%d",
                              follow.interval(), follow.last_fps(), (unsigned long long)follow.changes(),
                              (unsigned long long)follow.bounces(), follow.need_one_windows());
                diag_note(fb);
            }
        }
        // Every 10 s at the target rate: the cadence (jitter = standard deviation of the present intervals), the guest
        // vblank's real-time anchor and where the pad was sampled. Shareable numbers only (no guest data).
        if (pacer.stats().count() >= stats_mark + 600u / static_cast<unsigned>(plan.swap_interval)) {
            stats_mark = pacer.stats().count();
            const present::FrameTimeStats& st = pacer.stats();
            const std::uint64_t* h = st.vblank_histogram();
            unsigned long long vb = 0, rean = 0;
            long long lw = 0, nw = 0, waited = 0;
            ngb_boot_vblank_clock(&vb, &lw, &nw, &rean, &waited);
            const platform::InputPump::Stats is = pump.stats();
            char b[400];
            std::snprintf(b, sizeof b,
                          "fps=%d n=%llu mean_ms=%.3f sd_ms=%.3f p99_ms=%.3f max_ms=%.3f late=%llu early=%llu "
                          "vblanks_1..6=%llu,%llu,%llu,%llu,%llu,%llu guest_vblanks=%llu reanchors=%llu waited_ms=%lld "
                          "pad_guest=%llu pad_presenter=%llu pad_skips=%llu",
                          plan.target_fps, (unsigned long long)st.count(), st.mean(), st.stddev(), st.percentile(99),
                          st.max(), (unsigned long long)st.late(), (unsigned long long)st.early(),
                          (unsigned long long)h[1], (unsigned long long)h[2], (unsigned long long)h[3],
                          (unsigned long long)h[4], (unsigned long long)h[5], (unsigned long long)h[6], vb, rean,
                          waited / 1000000, (unsigned long long)is.guest_polls, (unsigned long long)is.presenter_polls,
                          (unsigned long long)is.guest_busy_skips);
            std::string pacing_line = b;
            if (phase_lock_on) {
                char pl[128];
                std::snprintf(pl, sizeof pl, " phase_lock=1 locked=%d slack_ms=%.2f nudge_ms=%.2f",
                              phase_lock.locked() ? 1 : 0, phase_lock.last_slack_ns() / 1e6,
                              phase_lock.total_nudge_ns() / 1e6);
                pacing_line += pl;
            }
            if (grace.enabled()) {
                // Since the previous line: frames saved by the grace per second; totals: waits = hits + misses.
                const std::uint64_t gnow = now_ms();
                const double secs = grace_mark_ms && gnow > grace_mark_ms ? static_cast<double>(gnow - grace_mark_ms) / 1000.0 : 0;
                char gl[160];
                std::snprintf(gl, sizeof gl, " grace_ms=%d grace_hits_s=%.1f grace_hits=%llu grace_misses=%llu grace_waits=%llu",
                              grace.grace_ms(), secs > 0 ? static_cast<double>(grace.hits() - grace_hits_mark) / secs : 0.0,
                              (unsigned long long)grace.hits(), (unsigned long long)grace.misses(),
                              (unsigned long long)grace.waits());
                grace_hits_mark = grace.hits();
                grace_mark_ms = gnow;
                pacing_line += gl;
            }
            milestone("PACING_STATS", pacing_line);
            {
                // The game's side of the same 10 s: its flips per wall second and frame time, where its thread waited
                // (render thread at flips / full ring, wall clock at the vblank), anchor re-anchors, and each thread's
                // CPU share (guest, render, presenter; thread tick counts, -1 when unreadable).
                unsigned long long lc[NGB_BOOT_LIVE_COUNTERS] = {};
                ngb_boot_live_counters(lc, NGB_BOOT_LIVE_COUNTERS);
                pgraph::PgraphTap::Counters tc;
                if (pgraph::PgraphTap* tap = frames.tap()) tc = tap->counters();
                const std::uint64_t tnow = now_ms();
                std::int64_t cpu[3] = {thread_cpu_ns(boot_thread.handle),
                                       thread_cpu_ns(g_render_thread.load(std::memory_order_acquire)), thread_cpu_ns(main_thread)};
                if (gs_mark.t_ms) {
                    const double secs = (tnow - gs_mark.t_ms) / 1000.0;
                    const std::uint64_t df = lc[6] >= gs_mark.flips ? lc[6] - gs_mark.flips : 0;
                    const double gfps = secs > 0 ? df / secs : 0;
                    double pct[3];
                    for (int i = 0; i < 3; ++i)
                        pct[i] = (cpu[i] >= 0 && gs_mark.cpu[i] >= 0 && secs > 0) ? (cpu[i] - gs_mark.cpu[i]) / (secs * 1e7) : -1;
                    unsigned long long gsf = 0, gst = 0;
                    unsigned gsn = 1;
                    ngb_boot_game_speed(&gsf, &gst, &gsn);
                    const double speed = secs > 0 && gst >= gs_mark.ticks ? (gst - gs_mark.ticks) / (60.0 * secs) : 0;
                    char g[480];
                    std::snprintf(g, sizeof g,
                                  "guest_fps=%.1f guest_frame_ms=%.1f speed_pct=%.0f ticks_per_frame=%u flips=%llu flip_wait_ms=%llu full_wait_ms=%llu "
                                  "vblank_waited_ms=%lld reanchors=%llu cpu_pct_guest=%.0f cpu_pct_render=%.0f cpu_pct_presenter=%.0f",
                                  gfps, gfps > 0 ? 1000.0 / gfps : 0.0, speed * 100.0, gsn, (unsigned long long)df,
                                  (unsigned long long)((tc.flip_wait_us - gs_mark.flip_wait_us) / 1000),
                                  (unsigned long long)((tc.full_wait_us - gs_mark.full_wait_us) / 1000),
                                  (long long)((waited - gs_mark.waited_ns) / 1000000), (unsigned long long)(rean - gs_mark.reanchors),
                                  pct[0], pct[1], pct[2]);
                    milestone("GUEST_STATS", g);
                }
                gs_mark.t_ms = tnow;
                {
                    unsigned long long f0 = 0, t0 = 0;
                    unsigned n0 = 1;
                    ngb_boot_game_speed(&f0, &t0, &n0);
                    gs_mark.ticks = t0;
                }
                gs_mark.flips = lc[6];
                gs_mark.flip_wait_us = tc.flip_wait_us;
                gs_mark.full_wait_us = tc.full_wait_us;
                gs_mark.reanchors = rean;
                gs_mark.waited_ns = waited;
                for (int i = 0; i < 3; ++i) gs_mark.cpu[i] = cpu[i];
            }
        }
    }
    // Shutdown (also the '+' path during the boot): restore what we changed first, then stop the threads, each join with a
    // time budget; a step that does not finish is logged and left behind (the process exit reaps it), and after the hard
    // deadline the remaining joins are skipped. Nothing here waits without a limit.
    const u64 shutdown_t0 = now_ms();
    auto over_deadline = [&] { return now_ms() - shutdown_t0 >= boot::kHardDeadlineMs; };
    auto step = [&](const char* name, const std::function<void()>& fn) -> bool {
        if (over_deadline()) {
            milestone("SHUTDOWN_SKIPPED", name);
            return false;
        }
        const bool ok = run_bounded(fn, boot::kJoinBudgetMs);
        if (!ok) milestone("SHUTDOWN_TIMEOUT", std::string(name) + " budget_ms=" + std::to_string(boot::kJoinBudgetMs));
        return ok;
    };
    renderer_guard.disarm();
    session.mark_clean_exit();                         // the loop ended by a planned path: not a crash, even if a shutdown step hangs
    {   // rc10.1: nothing of ours outlives the process (quit, HOME close, setup restart, a failed present): the CPU boost back to
        // Normal, the official configuration asked again, then every clock off its documented rate written back (OC_RESTORE where=exit).
        platform::BoostInputs bin;
        bin.failed = true;   // "boot-ended": Normal
        perf.update_boost(bin);
        session.set_cpu_boost(perf.boost() == platform::CpuBoost::FastLoad);   // a refused Normal keeps the boost's CPU legitimate
        perf.apply_official(op_mode(), "exit");
        rebase("exit");
        session.clocks_to_stock("exit", true);
        clocks.diag_snapshot("exit");
    }
    ngb_boot_set_vblank_pacing(0, nullptr, nullptr);   // the guest may still raise vblanks while the process exits
    pad.rumble_stop();
    gpu_load.close();
    vsync.close();
    ngb_boot_pause(0);   // never leave the guest parked at exit
    if (threaded && !job.done.load(std::memory_order_acquire)) {
        // The guest is still running (user quit during the boot, or the loop ended early): ask it to stop, wait a little.
        ngb_boot_request_stop();
        const bool stopped = boot::bounded_wait([&] { return job.done.load(std::memory_order_acquire); }, boot::kJoinBudgetMs,
                                                [] { return now_ms(); },
                                                [](std::uint64_t ms) { svcSleepThread(static_cast<s64>(ms) * 1000000); });
        milestone(stopped ? "GUEST_STOPPED" : "SHUTDOWN_TIMEOUT", stopped ? "" : "guest budget_ms=" + std::to_string(boot::kJoinBudgetMs));
    }
    if (sampler && profiler) {
        sampler->stop();
        profiler->finish(sampler->now_ms());
        if (stall_watch) {
            stall_watch->finish(ngb::etrace::now_ns());
            ngb::etrace::disable();
        }
        prof_flush();
        diag_note(sampler->cost_line());
        char pcs[240];
        std::snprintf(pcs, sizeof pcs, "PROF_SRC pc_ok=%llu pc_failed=%llu last_rc=0x%x mode=%s render_ok=%llu render_failed=%llu render_rc=0x%x",
                      g_nx_pc.ok.load(), g_nx_pc.bad.load(), (unsigned)g_nx_pc.last_rc.load(), g_nx_pc.disabled.load() ? "zone-only" : "pc",
                      g_nx_rpc.ok.load(), g_nx_rpc.bad.load(), (unsigned)g_nx_rpc.last_rc.load());
        diag_note(pcs);
    }
    diag_block("exit");
    diag_note("EXIT rc=" + std::to_string(rc) + " frames=" + std::to_string(pres->stats().frames) +
              (exit_sm.requested() ? std::string(" ") + boot::ExitMachine::log_detail(platform::quit_reason_name(exit_reason), present::splash_stage_name(exit_stage)) : std::string()));
    diag_log.flush();
    milestone("READY_GATES", "gpu_wait_ms=" + std::to_string(ngb_boot_gate_waited_ms(NGB_GATE_RENDERER)) + " audio_wait_ms=" +
                                 std::to_string(ngb_boot_gate_waited_ms(NGB_GATE_AUDIO)) + " gpu_gate=" +
                                 std::to_string(ngb_boot_gate_state(NGB_GATE_RENDERER)) + " audio_gate=" +
                                 std::to_string(ngb_boot_gate_state(NGB_GATE_AUDIO)));
    milestone("RENDERER_STATS", frames.summary() + " pad_publishes=" + std::to_string(pad_bridge.publishes()));
    display.release_deko3d();   // RC13: the deko3d consumer first (no presented image may still be read), then the renderer
    const bool renderer_down = step("renderer", [&] { frames.stop(); });   // joins the render thread; the shared device is idle after it
#if NGB_HAVE_PGRAPH_VK
    if (renderer_down && compositor) compositor->close();
#endif
    milestone("AUDIO_STATS", audio.summary());
    {
        char b[96];
        std::snprintf(b, sizeof b, " used_peak_mib=%.1f", used_peak / 1048576.0);
        milestone("MEM_STATS", mem::ledger().report() + b);
    }
    step("audio", [&] { audio.stop(); });
    if (renderer_down) step("display", [&] { pres->close(); });   // with a stuck renderer the shared device is still in use: leave it to the exit
    ngb_boot_runtime_exit();
    exit_sm.finished();
    milestone(rc == 0 ? ms::kExitOk : ms::kFail, "frames=" + std::to_string(pres->stats().frames));
    diag_log.close();
    ml.close();
    boot_progress_stop();
    if (restart_wanted && rc == 0) {   // after every shutdown step: the loader starts this NRO again (count 0: a fresh launch)
        std::fprintf(stderr, "RESTART requested from the menu: next_load=%d\n", set_next_load_self(argv0, 0) ? 1 : 0);
    }
    return rc;   // the boot thread (if still running) dies with the process
}
