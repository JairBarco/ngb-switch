// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-diag: console diagnostics for a real Switch. Prints and logs (SD card) firmware/mode, clock rates (read only,
// never changed), cores and priority range, memory limits, whether executable memory can be mapped, a controller
// viewer for the input mapping, a fixed-length CPU spin, a 4 GB guest-window reservation and a deliberate MMIO fault
// that it serves and resumes (its own memory only), and writes diag.json for the founder to send back.
// Contains no game data and reads none. Everything here is read-only with respect to console state.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include <switch.h>

#include "applet_backend.hpp"
#include "atomic_save.hpp"
#include "audio_mixer.hpp"
#include "audout_sink.hpp"
#include "diag_guestmem.hpp"
#include "diag_probe.hpp"
#include "diag_report.hpp"
#include "input_map.hpp"
#include "log_format.hpp"
#include "ngb/version.h"
#include "pad_backend.hpp"
#include "path_map.hpp"

using namespace ngb;
using platform::DiagReport;

namespace {

u64 g_t0 = 0;
FILE* g_log = nullptr;

uint64_t now_ms() { return armTicksToNs(armGetSystemTick() - g_t0) / 1000000ull; }

void logf(platform::LogLevel lvl, const char* tag, const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    const std::string line = platform::format_log_line(now_ms(), lvl, tag, msg);
    printf("%s\n", line.c_str());
    if (g_log) { fprintf(g_log, "%s\n", line.c_str()); fflush(g_log); }
}
#define INFO(tag, ...) logf(platform::LogLevel::Info, tag, __VA_ARGS__)
#define WARN(tag, ...) logf(platform::LogLevel::Warn, tag, __VA_ARGS__)

struct Ctx {
    std::string root;
    platform::PosixFileOps fs;
    DiagReport rep;
};

bool write_report(Ctx& c, const char* why) {
    const std::string js = platform::to_json(c.rep);
    const platform::SaveResult r =
        platform::save_atomic(c.fs, c.root + "/diag.json", reinterpret_cast<const uint8_t*>(js.data()), js.size());
    INFO("diag", "diag.json written (%s): %s", why, platform::to_string(r));
    return r == platform::SaveResult::Ok;
}

void before_exec(void* p) {
    Ctx& c = *static_cast<Ctx*>(p);
    c.rep.notes.push_back("checkpoint: executable mapping OK; about to run generated code. If diag.json ends here, the call crashed.");
    write_report(c, "before generated code");
}

void before_fault(void* p) { write_report(*static_cast<Ctx*>(p), "before deliberate fault"); }

void print_summary(const DiagReport& r, const std::string& root) {
    consoleClear();
    printf("ngb-diag %s   (read-only diagnostics)\n", r.tool_version.c_str());
    printf("FW %s  hos=0x%06x  %s  perf=%s  launch=%s\n", r.firmware_display.c_str(), r.hos_version, r.operation_mode.c_str(),
           r.performance_mode.c_str(), r.launch_mode.c_str());
    for (const auto& c : r.clocks)
        printf("clock %-3s %8.1f MHz (%s rc=0x%x)\n", c.module.c_str(), c.hz / 1e6, c.method.c_str(), c.rc.rc);
    printf("cores mask=0x%llx (%d)  prio mask=0x%llx range %d..%d  main thread prio %d\n", (unsigned long long)r.core_mask,
           r.core_count, (unsigned long long)r.priority_mask, r.priority_min, r.priority_max, r.main_thread_priority);
    printf("mem total %llu MiB, non-system %llu MiB, used %llu MiB, heap region %llu MiB\n",
           (unsigned long long)(r.mem_total >> 20), (unsigned long long)(r.mem_total_non_system >> 20),
           (unsigned long long)(r.mem_used >> 20), (unsigned long long)(r.mem_heap_region_size >> 20));
    printf("exec mem: type=%s create=0x%x writable=0x%x exec=0x%x ran=%s result=0x%llx\n", r.jit.type.c_str(), r.jit.create.rc,
           r.jit.to_writable.rc, r.jit.to_executable.rc, r.jit.executed ? "yes" : "no", (unsigned long long)r.jit.exec_result);
    printf("  hints:");
    for (const auto& h : r.jit.hints) printf(" %02x=%d", h.svc, h.hinted ? 1 : 0);
    printf("\n");
    if (r.spin.ran)
        printf("spin %llu iters: best %.1f, median %.1f Miter/s (%.2f s)\n", (unsigned long long)r.spin.iterations,
               r.spin.best_miter_per_s, r.spin.median_miter_per_s, r.spin.run_ns.empty() ? 0.0 : r.spin.run_ns[0] / 1e9);
    if (r.window.probed)
        printf("guest window 4 GB: reserved=%d free=%d backing=%s map=0x%x tail_unmapped=%d rw=%d b2=%d\n", r.window.reserved,
               r.window.range_free, r.window.backing.c_str(), r.window.map.rc, r.window.tail_unmapped, r.window.rw_ok,
               r.window.b2_load_ok);
    if (r.fault.probed)
        printf("mmio fault: handler=%d first=%s resumed=%d load=%d store=%d  %.0f ns/fault vs %.0f ns direct\n",
               r.fault.handler_entered, r.fault.first_result.c_str(), r.fault.resumed, r.fault.load_ok, r.fault.store_ok,
               r.fault.ns_per_fault, r.fault.ns_per_direct_call);
    for (const auto& n : r.notes) printf("note: %s\n", n.c_str());
    printf("\nfiles: %s/diag.json, %s/logs/diag.log\n", root.c_str(), root.c_str());
    printf("\n[-] controller viewer   [A] re-run spin   [Y] audio test tone   [+] exit\n");
    consoleUpdate(NULL);
}

const char* action_name(platform::Action a) {
    switch (a) {
        case platform::Action::PauseGame: return "PauseGame";
        case platform::Action::ResumeGame: return "ResumeGame";
        case platform::Action::MuteAudio: return "MuteAudio";
        case platform::Action::UnmuteAudio: return "UnmuteAudio";
        case platform::Action::StopRumble: return "StopRumble";
        case platform::Action::StopPresenting: return "StopPresenting";
        case platform::Action::ResumePresenting: return "ResumePresenting";
        case platform::Action::FlushSaves: return "FlushSaves";
        case platform::Action::RepollInput: return "RepollInput";
        case platform::Action::ResolveSettings: return "ResolveSettings";
        case platform::Action::RecreateSwapchain: return "RecreateSwapchain";
        case platform::Action::BeginShutdown: return "BeginShutdown";
    }
    return "?";
}

struct BtnName { uint64_t bit; const char* name; };
const BtnName kSwNames[] = {{platform::SW_A, "A"}, {platform::SW_B, "B"}, {platform::SW_X, "X"}, {platform::SW_Y, "Y"},
                            {platform::SW_STICK_L, "L3"}, {platform::SW_STICK_R, "R3"}, {platform::SW_L, "L"}, {platform::SW_R, "R"},
                            {platform::SW_ZL, "ZL"}, {platform::SW_ZR, "ZR"}, {platform::SW_PLUS, "+"}, {platform::SW_MINUS, "-"},
                            {platform::SW_LEFT, "Left"}, {platform::SW_UP, "Up"}, {platform::SW_RIGHT, "Right"}, {platform::SW_DOWN, "Down"},
                            {platform::SW_LEFT_SL, "lSL"}, {platform::SW_LEFT_SR, "lSR"}, {platform::SW_RIGHT_SL, "rSL"}, {platform::SW_RIGHT_SR, "rSR"}};
const BtnName kXbDigital[] = {{platform::XB_DPAD_UP, "Up"}, {platform::XB_DPAD_DOWN, "Down"}, {platform::XB_DPAD_LEFT, "Left"},
                              {platform::XB_DPAD_RIGHT, "Right"}, {platform::XB_START, "Start"}, {platform::XB_BACK, "Back"},
                              {platform::XB_LEFT_THUMB, "LThumb"}, {platform::XB_RIGHT_THUMB, "RThumb"}};
const char* kXbAnalog[] = {"A", "B", "X", "Y", "Black", "White", "LT", "RT"};

void draw_viewer(const platform::SwitchPadState& raw, const platform::XboxPad& xb, const platform::InputConfig& cfg,
                 const ngb::sw::PadBackend& pad, bool chord) {
    consoleClear();
    printf("controller viewer   style_set=0x%x connected=%d handheld=%d style=%d\n", pad.style_set(), pad.connected(),
           pad.handheld(), static_cast<int>(raw.style));
    printf("layout=%s  black/white=%s\n", cfg.layout == platform::FaceLayout::XboxPosition ? "xbox_position" : "nintendo_label",
           cfg.shoulders == platform::ShoulderMode::BlackWhiteOnShoulders ? "L/R" : "ZL/ZR");
    printf("\nSwitch:");
    for (const auto& b : kSwNames) if (raw.buttons & b.bit) printf(" %s", b.name);
    printf("\n  Lstick %6d %6d   Rstick %6d %6d\n", raw.lx, raw.ly, raw.rx, raw.ry);
    printf("\nXbox:  ");
    for (const auto& b : kXbDigital) if (xb.buttons & b.bit) printf(" %s", b.name);
    for (int i = 0; i < platform::XA_COUNT; ++i) if (xb.analog[i]) printf(" %s=%u", kXbAnalog[i], xb.analog[i]);
    printf("\n  Lstick %6d %6d   Rstick %6d %6d\n", xb.lx, xb.ly, xb.rx, xb.ry);
    printf("\noverlay chord Minus+R (default) held: %s (consumed, never reaches the game)\n", chord ? "YES" : "no");
    printf("\nL+R+Up: toggle layout   L+R+Down: toggle black/white   L+R+A / +B: rumble low / high motor\n");
    printf("L+R+Minus: back   L+R+Plus: exit\n");
    consoleUpdate(NULL);
}

// One-second 440 Hz test tone through our mixer, ring and the audout sink. Returns when the tone has drained.
void audio_test(ngb::sw::PadBackend& pad) {
    (void)pad;
    platform::Mixer mixer(8);
    platform::AudioRing ring(9600);
    platform::AudioPump pump(mixer, ring, 2400);
    platform::AudioPacer pacer(ring);  // ADR 0039: the game's output path (jitter buffer, fades)
    ngb::sw::AudoutSink sink;
    if (!sink.init(&pacer)) {
        WARN("audio", "audout init failed rc=0x%x", sink.last_error());
        return;
    }
    std::vector<int16_t> tone(24000);  // 24 kHz source: exercises the resampler to 48 kHz
    for (size_t i = 0; i < tone.size(); ++i) {
        const double ph = 6.283185307179586 * 440.0 * static_cast<double>(i) / 24000.0;
        tone[i] = static_cast<int16_t>(6000.0 * __builtin_sin(ph));
    }
    std::vector<uint8_t> bytes(tone.size() * 2);
    for (size_t i = 0; i < tone.size(); ++i) { bytes[i * 2] = tone[i] & 0xFF; bytes[i * 2 + 1] = static_cast<uint8_t>((uint16_t)tone[i] >> 8); }
    platform::BufferDesc d;
    d.channels = 1; d.sample_rate = 24000; d.data = bytes.data(); d.bytes = bytes.size();
    const platform::VoiceId v = mixer.create(d);
    mixer.play(v, false);
    INFO("audio", "playing 1 s tone");
    pump.pump();
    int idle = 0;
    while (appletMainLoop() && idle < 20) {
        pump.pump();
        sink.poll();
        svcSleepThread(5'000'000);  // 5 ms
        if (!mixer.status(v).playing && ring.available() == 0) ++idle;
    }
    const platform::AudioPacer::Stats ps = pacer.stats();
    INFO("audio", "done: underruns=%llu (1 expected: the tone's end) concealed frames=%llu, overrun frames=%llu",
         (unsigned long long)ps.underruns, (unsigned long long)ps.concealed_frames,
         (unsigned long long)ring.overrun_frames());
    sink.shutdown();
}

}  // namespace

int main(int argc, char** argv) {
    consoleInit(NULL);
    g_t0 = armGetSystemTick();

    Ctx ctx;
    ctx.root = platform::root_from_argv0(argc > 0 ? argv[0] : nullptr);
    ctx.fs.make_dirs(ctx.root + "/logs");
    g_log = fopen((ctx.root + "/logs/diag.log").c_str(), "w");

    char ver[64];
    ngb_version_string(ver, sizeof ver);
    ctx.rep.tool_version = ver;
    INFO("diag", "ngb-diag starting, root=%s log=%s", ctx.root.c_str(), g_log ? "open" : "unavailable");

    ngb::sw::PadBackend pad;
    pad.init();
    ngb::sw::AppletBackend applet;
    applet.init();

    diag::probe_system(ctx.rep);
    INFO("diag", "fw=%s mode=%s", ctx.rep.firmware_display.c_str(), ctx.rep.operation_mode.c_str());
    diag::probe_clocks(ctx.rep);
    diag::probe_cpu(ctx.rep);
    diag::probe_memory(ctx.rep);
    write_report(ctx, "system probes");
    diag::probe_jit(ctx.rep, &before_exec, &ctx);
    INFO("diag", "executable memory: type=%s executed=%d", ctx.rep.jit.type.c_str(), ctx.rep.jit.executed ? 1 : 0);
    write_report(ctx, "after executable-memory probe");
    INFO("diag", "cpu spin (50M iterations x3)...");
    consoleUpdate(NULL);
    diag::run_spin(ctx.rep, 50'000'000ull, 3);
    write_report(ctx, "final");

    // Guest memory (BENCH-1, MEM-1). Last on purpose: a fault the handler cannot resume ends the process, and every
    // other result is on disk by then.
    INFO("diag", "guest window (4 GB reservation) and MMIO fault probes...");
    consoleUpdate(NULL);
    {
        diag::GuestWindowState gw;
        if (diag::probe_guest_window(ctx.rep, gw)) {
            INFO("diag", "guest window: base=0x%llx backing=%s b2=%d", (unsigned long long)ctx.rep.window.base,
                 ctx.rep.window.backing.c_str(), ctx.rep.window.b2_load_ok ? 1 : 0);
            write_report(ctx, "after guest window");
            // An empty "nofault" file next to diag.json skips the deliberate fault: Ryubing 1.4.0 does not deliver guest
            // data aborts to the libnx handler and aborts the whole emulator instead (EMULATOR_RUNS.md, MEM-1).
            FILE* nf = fopen((ctx.root + "/nofault").c_str(), "r");
            if (nf) { fclose(nf); ctx.rep.notes.push_back("mmio fault probe skipped (nofault file)"); }
            else diag::probe_mmio_fault(ctx.rep, gw, &before_fault, &ctx);
            INFO("diag", "mmio fault: resumed=%d load=%d store=%d %.0f ns/fault, %.0f ns direct", ctx.rep.fault.resumed ? 1 : 0,
                 ctx.rep.fault.load_ok ? 1 : 0, ctx.rep.fault.store_ok ? 1 : 0, ctx.rep.fault.ns_per_fault,
                 ctx.rep.fault.ns_per_direct_call);
            diag::close_guest_window(ctx.rep, gw);
        }
        write_report(ctx, "guest memory");
    }

    platform::InputConfig cfg;
    bool viewer = false;
    uint64_t prev = 0;
    platform::SwitchPadState raw;
    platform::StyleTracker tracker;
    print_summary(ctx.rep, ctx.root);

    // Unattended runs (scripts/emu-run.sh, ADR 0019): an empty file named "autoexit" next to diag.json makes ngb-diag
    // poll input for 2 s and exit cleanly. Milestone lines (BOOT_OK, BUTTON_READ, EXIT_OK) let a log check the run.
    FILE* ae = fopen((ctx.root + "/autoexit").c_str(), "r");
    const bool autoexit = ae != nullptr;
    if (ae) fclose(ae);
    INFO("diag", "BOOT_OK probes done%s", autoexit ? ", autoexit armed" : "");
    const uint64_t loop_t0 = now_ms();
    bool button_read_logged = false;

    while (appletMainLoop()) {
        pad.poll(raw);
        const uint64_t down = raw.buttons & ~prev;
        prev = raw.buttons;
        if (tracker.update(raw.style)) {
            INFO("input", "controller style changed: style=%d style_set=0x%x", static_cast<int>(raw.style), pad.style_set());
            ctx.rep.input.style_set = pad.style_set();
            ctx.rep.input.connected = pad.connected();
            ctx.rep.input.handheld = pad.handheld();
        }

        platform::Actions acts[4];
        const int n = applet.poll(now_ms(), acts, 4);
        if (!button_read_logged) {
            button_read_logged = true;
            INFO("diag", "BUTTON_READ buttons=0x%llx style_set=0x%x connected=%d", (unsigned long long)raw.buttons, pad.style_set(),
                 pad.connected() ? 1 : 0);
        }
        bool quit = autoexit && now_ms() - loop_t0 > 2000;
        for (int i = 0; i < n; ++i) {
            for (int k = 0; k < acts[i].count; ++k) {
                INFO("applet", "action %s%s", action_name(acts[i].list[k]),
                     acts[i].list[k] == platform::Action::ResolveSettings ? (acts[i].mode == platform::OpMode::Docked ? " (docked)" : " (handheld)") : "");
                if (acts[i].list[k] == platform::Action::BeginShutdown) quit = true;
                if (acts[i].list[k] == platform::Action::StopRumble) pad.rumble_stop();
            }
        }
        if (quit) break;

        const bool chord = (raw.buttons & (platform::SW_L | platform::SW_R)) == (platform::SW_L | platform::SW_R);
        if (!viewer) {
            if (down & platform::SW_PLUS) break;
            if (down & platform::SW_MINUS) viewer = true;
            if (down & platform::SW_A) {
                diag::run_spin(ctx.rep, 50'000'000ull, 3);
                write_report(ctx, "spin re-run");
            }
            if (down & platform::SW_Y) audio_test(pad);
            if (!viewer) {
                static uint64_t last = 0;
                if (now_ms() - last > 500) { last = now_ms(); print_summary(ctx.rep, ctx.root); }
            }
        } else {
            if (chord && (down & platform::SW_PLUS)) break;
            if (chord && (down & platform::SW_MINUS)) { viewer = false; pad.rumble_stop(); print_summary(ctx.rep, ctx.root); continue; }
            if (chord && (down & platform::SW_UP))
                cfg.layout = cfg.layout == platform::FaceLayout::XboxPosition ? platform::FaceLayout::NintendoLabel : platform::FaceLayout::XboxPosition;
            if (chord && (down & platform::SW_DOWN))
                cfg.shoulders = cfg.shoulders == platform::ShoulderMode::BlackWhiteOnShoulders ? platform::ShoulderMode::BlackWhiteOnTriggers
                                                                                                : platform::ShoulderMode::BlackWhiteOnShoulders;
            const uint16_t lo = (chord && (raw.buttons & platform::SW_A)) ? 65535 : 0;
            const uint16_t hi = (chord && (raw.buttons & platform::SW_B)) ? 65535 : 0;
            pad.rumble(platform::map_rumble(lo, hi, cfg.rumble_strength));
            platform::SwitchPadState game_view = raw;
            game_view.buttons = platform::strip_overlay_chord(raw.buttons);
            draw_viewer(raw, platform::map_pad(game_view, cfg), cfg, pad, platform::overlay_chord_held(raw.buttons));
        }
    }

    pad.rumble_stop();
    ctx.rep.notes.push_back("clean exit");
    write_report(ctx, "exit");
    INFO("diag", "EXIT_OK clean exit");
    if (g_log) fclose(g_log);
    consoleExit(NULL);
    return 0;
}
