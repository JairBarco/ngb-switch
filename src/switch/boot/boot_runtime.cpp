// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime bring-up for the game NRO, kept out of main.cpp because the kernel shim's NT names (INVALID_HANDLE and
// friends) collide with libnx macros from <switch.h>. M4 (ADR 0023): the same boot sequence as the host harness
// (src/recomp_rt/rt_boot.cpp): XBE from <root>/game/default.xbe, D:\ = <root>/game on the SD card, kernel imports
// bound, entry point started as the first guest thread, run until it ends or hits the first unimplemented service.
// Horizon differences for now: no reserved 4 GiB guest space and no MMIO fault entry yet (open question MEM-1), so
// kernel-alias and MMIO accesses outside the RAM window are not caught.
// The overlay's pause gate is the guest's service point (OVERLAY_MENU.md F1): rt_boot runs it every 1/60 s of guest
// time through glue::ServiceTick, so an open menu parks the whole guest there.
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "boot_fail_log.hpp"
#include "boot_progress.h"
#include "boot_runtime.h"
#include "event_trace.hpp"
#include "kernel.hpp"
#include "ngb_rt.h"
#include "pause.hpp"
#include "ready_gate.hpp"
#include "path_map.hpp"
#include "wait_watch.hpp"
#include "rt_boot.hpp"
#include "scheduler.hpp"
#include "vblank.hpp"

namespace {
std::string g_log_path;
unsigned g_xbox_language = 1;
unsigned g_xbox_video_flags = 0;
ngb::overlay::PauseGate g_gate;   // the overlay's pause request, served at the scheduler's service tick (F1)
bool g_log_append = false;        // a same-title relaunch keeps the previous boot's log
bool g_relaunch_same = false;     // the last run ended with a quick reboot into the same title
ngb::boot::LastBootLine g_last_boot_line;   // the failing setup step's line, for boot-ui.log (boot.log is truncated next launch)

int g_game_speed_mode = 2;       // ADR 0040: auto unless the frame-rate option says otherwise
// rc10 A/B (ngb-env.txt): NGB_GAME_SPEED=measure|auto|lock30 overrides the frame-rate option's mode. Measure never
// writes the title's tick count (frames run one tick each, slow motion when the console is slow). Unset: `mode`.
int game_speed_env(int mode) {
    const char* e = std::getenv("NGB_GAME_SPEED");
    if (!e || !*e) return mode;
    if (!std::strcmp(e, "measure") || !std::strcmp(e, "off") || !std::strcmp(e, "0")) return 1;
    if (!std::strcmp(e, "auto")) return 2;
    if (!std::strcmp(e, "lock30")) return 3;
    return mode;
}
bool g_boot_started = false;
void (*g_pusher_on_start)(void*) = nullptr;  // ADR 0033: placement of the NV2A pusher thread (async only)
void* g_pusher_user = nullptr;

void gate_service_point(void* gate) { static_cast<ngb::overlay::PauseGate*>(gate)->service_point(); }

// rt_boot's setup steps -> the boot screen's stages (boot_progress.h). A step inside the current stage is a tick.
void on_boot_progress(const char* stage, const char* detail) {
    BootStage s = BootStage::Start;
    if (!stage) s = boot_progress_get().stage;
    else if (!std::strcmp(stage, "files")) s = BootStage::Files;
    else if (!std::strcmp(stage, "kernel")) s = BootStage::Kernel;
    else if (!std::strcmp(stage, "guest-start")) s = BootStage::GuestStart;
    if (!stage || s == boot_progress_get().stage) boot_progress_tick(detail);
    else boot_progress_set(s, detail);
}
}

int ngb_boot_runtime_init(const char* argv0, char* status, size_t size) {
    ngb::boot::BootOptions o;
    o.root = ngb::platform::root_from_argv0(argv0);
    o.xbe_path = ngb::platform::game_dir(o.root) + "/default.xbe";  // romfs:/game when installed as a title
    o.xbox_language = g_xbox_language;
    o.xbox_video_flags = g_xbox_video_flags;
    o.time_limit_ns = ngb::boot::game_time_limit_ns(std::getenv("NGB_TIME_LIMIT_MS"));  // none: run until the user quits
    o.service_point = &gate_service_point;
    o.service_user = &g_gate;
    o.pusher.on_thread_start = g_pusher_on_start;
    o.pusher.user = g_pusher_user;
    // ASYNC-2 (ADR 0041 amendment 3): rc6 parses asynchronously by default again, now that the title's shadow-map pass
    // runs its vertex programs on the GPU (GFX-12). The watchdog falls back to sync for the rest of the run on a hang, a
    // runaway or when async makes the game slower; NGB_PUSHER=sync (on the console from <root>/ngb-env.txt) restores the
    // rc5 default. The host harness, tests and replays keep sync (deterministic) unless asked.
    constexpr bool kDefaultAsync = true;
    if (kDefaultAsync) {
        const char* pe = std::getenv("NGB_PUSHER");
        if (!pe || !*pe) {
            o.pusher.mode = ngb::dev::PusherMode::Async;
            o.pusher_set = true;
        }
    }
    o.progress = &on_boot_progress;
    o.game_speed.mode = static_cast<ngb::rt::GameSpeedMode>(
        game_speed_env(g_game_speed_mode < 0 || g_game_speed_mode > 3 ? 2 : g_game_speed_mode));
    // NGB_GAME_SPEED_MAX_TICKS / NGB_GAME_SPEED_STEADY: read by rt_boot (harness and console alike).
    if (o.game_speed.mode == ngb::rt::GameSpeedMode::Off) o.game_speed.mode = ngb::rt::GameSpeedMode::Measure;  // always count
    g_boot_started = true;
    g_log_path = o.root + "/boot.log";
    // boot.log: truncated once, then every line is appended with open, write, flush, fsync, close (as boot-ui.log and
    // diag-NNN.txt): rc2 kept it open with fflush only and the card's copy stopped before the guest's first kernel call.
    if (!g_log_append)
        if (FILE* f = std::fopen(g_log_path.c_str(), "w")) std::fclose(f);
    o.log = [](const std::string& m) {
        if (FILE* f = std::fopen(g_log_path.c_str(), "a")) {
            std::fputs(m.c_str(), f);
            std::fputc('\n', f);
            std::fflush(f);
            ::fsync(fileno(f));
            std::fclose(f);
        }
        // Guest milestones for the boot screen: each kernel service the title calls for the first time, by our name.
        static const char kFirst[] = "[boot] first call: xboxkrnl!";
        if (m.compare(0, sizeof kFirst - 1, kFirst) == 0) boot_progress_tick(("kernel " + m.substr(sizeof kFirst - 1)).c_str());
        g_last_boot_line.feed(m);
    };
    ngb::boot::BootReport r;
    const int rc = ngb::boot::run(o, r);
    g_relaunch_same = r.end == "relaunch" && r.relaunch_path.empty();
    if (rc != 0)   // a setup step failed before the guest ran: its own line, not only the report's counters, to boot-ui.log
        boot_progress_log_line(ngb::boot::boot_fail_line("runtime-setup", rc, "stage=" + r.stage + " end=" + r.end +
                                                                             " last_log=" + g_last_boot_line.get()).c_str());
    std::snprintf(status, size, "%s\n(detailed log: %s)", ngb::boot::format_report(r).c_str(), g_log_path.c_str());
    return rc;
}

void ngb_boot_set_pusher_thread_hook(void (*on_start)(void*), void* user) {
    g_pusher_on_start = on_start;
    g_pusher_user = user;
}

void ngb_boot_set_xbox_language(unsigned id) { g_xbox_language = id; }
void ngb_boot_set_xbox_video_flags(unsigned flags) { g_xbox_video_flags = flags; }

void ngb_boot_set_game_speed(int mode) {
    if (mode < 0 || mode > 3) mode = 2;
    mode = game_speed_env(mode);
    g_game_speed_mode = mode;
    if (g_boot_started)
        ngb::boot::set_game_speed_mode(mode == 0 ? ngb::rt::GameSpeedMode::Measure : static_cast<ngb::rt::GameSpeedMode>(mode));
}

int ngb_boot_game_speed_backoff_line(char* buf, unsigned long n) {
    const ngb::boot::GameSpeedBackoff b = ngb::boot::game_speed_backoff();
    return std::snprintf(buf, n, "GAME_SPEED_BACKOFF on=%d backoffs=%llu down_need=%u frames_at=45:%llu,90:%llu,180:%llu,360:%llu"
                         " light_downs=%llu light_bounces=%llu",
                         b.on ? 1 : 0, (unsigned long long)b.backoffs, b.down_need, (unsigned long long)b.frames_at_need[0],
                         (unsigned long long)b.frames_at_need[1], (unsigned long long)b.frames_at_need[2],
                         (unsigned long long)b.frames_at_need[3], (unsigned long long)b.light_downs,
                         (unsigned long long)b.light_bounces);
}

void ngb_boot_game_speed(unsigned long long* frames, unsigned long long* ticks, unsigned* ticks_now) {
    uint64_t f = 0, t = 0;
    uint32_t n = 1;
    ngb::boot::game_speed_counters(&f, &t, &n);
    if (frames) *frames = f;
    if (ticks) *ticks = t;
    if (ticks_now) *ticks_now = n;
}

namespace {
ngb::dev::gate::Id gate_id(int g) { return g == NGB_GATE_AUDIO ? ngb::dev::gate::Id::Audio : ngb::dev::gate::Id::Gpu; }
void gate_log(const char* line) { boot_progress_log_line(line); }
}

void ngb_boot_gates_arm(void) {
    ngb::dev::gate::reset();
    ngb::dev::gate::set_log(&gate_log);
    ngb::dev::gate::arm(ngb::dev::gate::Id::Gpu);
    ngb::dev::gate::arm(ngb::dev::gate::Id::Audio);
}
int ngb_boot_gate_open(int gate) { return ngb::dev::gate::open(gate_id(gate)) ? 1 : 0; }
void ngb_boot_gate_unavailable(int gate) { ngb::dev::gate::fail(gate_id(gate)); }
int ngb_boot_gate_state(int gate) { return static_cast<int>(ngb::dev::gate::state(gate_id(gate))); }
long long ngb_boot_gate_waited_ms(int gate) { return ngb::dev::gate::waited_ms(gate_id(gate)); }
void ngb_boot_gate_hold(int on) { ngb::dev::gate::hold(on != 0); }

void ngb_boot_request_stop(void) {
    ngb::dev::gate::hold(false);
    ngb::dev::gate::release_all();   // a guest waiting for a service that will not come is released first
    if (ngb::sched::Scheduler* s = ngb::sched::Scheduler::active()) s->request_stop();
}

void ngb_boot_runtime_exit(void) {
    // The boot runtime stays in place (parked guest threads); the process exits after this.
}

void ngb_boot_set_log_append(int append) { g_log_append = append != 0; }
int ngb_boot_relaunch_requested(void) { return g_relaunch_same ? 1 : 0; }

void ngb_boot_set_vblank_pacing(int realtime, void (*before_vblank)(void*), void* user) {
    ngb::glue::VblankHooks h;
    h.realtime = realtime != 0;
    h.before = before_vblank;
    h.user = user;
    ngb::glue::set_vblank_hooks(h);
}

void ngb_boot_vblank_clock(unsigned long long* count, long long* last_wall_ns, long long* next_wall_ns,
                           unsigned long long* reanchors, long long* waited_ns) {
    const ngb::glue::VblankClock c = ngb::glue::vblank_clock();
    if (count) *count = c.count;
    if (last_wall_ns) *last_wall_ns = c.last_wall_ns;
    if (next_wall_ns) *next_wall_ns = c.next_wall_ns;
    if (reanchors) *reanchors = c.reanchors;
    if (waited_ns) *waited_ns = c.waited_ns;
}

void ngb_boot_vblank_phase_nudge(long long ns) { ngb::glue::vblank_phase_nudge(ns); }

void ngb_boot_pause(int paused) {
    ngb::etrace::g_paused.store(paused != 0, std::memory_order_relaxed);   // a paused game is not a stall
    g_gate.set_paused(paused != 0);
}
int ngb_boot_parked(void) { return g_gate.parked() ? 1 : 0; }
unsigned long long ngb_boot_pause_parks(void) { return g_gate.parks(); }

int ngb_boot_pusher_summary(char* out, size_t size) {
    if (!out || !size) return 0;
    const std::string s = ngb::boot::pusher_live_summary();
    std::snprintf(out, size, "%s", s.c_str());
    return s.empty() ? 0 : 1;
}

int ngb_boot_io_summary(char* out, size_t size) {
    if (!out || !size) return 0;
    const std::string s = ngb::kshim::io_live_summary();
    std::snprintf(out, size, "%s", s.c_str());
    return s.empty() ? 0 : 1;
}

int ngb_boot_icall_summary(char* out, size_t size) {
    if (!out || !size) return 0;
    ngb_rt_stats st{};
    ngb_rt_get_stats(&st);
    std::snprintf(out, size, "misses=%llu not_code=%llu", static_cast<unsigned long long>(st.icall_fail),
                  static_cast<unsigned long long>(st.icall_not_code));
    return 1;
}

double ngb_boot_io_blocked_ms() { return static_cast<double>(ngb::kshim::io_live_blocked_ns()) / 1e6; }

int ngb_boot_live_counters(unsigned long long* out, size_t n) {
    const ngb::boot::LiveCounters c = ngb::boot::live_counters();
    const unsigned long long v[] = {c.kernel_calls, c.distinct_exports, c.threads_created, c.threads_exited, c.files_opened,
                                    c.nv2a_kicks, c.nv2a_flips, c.vblanks, (unsigned long long)(c.guest_ms < 0 ? 0 : c.guest_ms)};
    for (size_t i = 0; i < n && i < sizeof v / sizeof v[0]; ++i) out[i] = v[i];
    return c.running ? 1 : 0;
}

int ngb_boot_apu_progress(unsigned long long* vp_frames, int* paced, unsigned long long* skipped) {
    uint64_t f = 0, k = 0;
    bool p = false;
    ngb::boot::apu_progress(&f, &p, &k);
    if (vp_frames) *vp_frames = f;
    if (paced) *paced = p ? 1 : 0;
    if (skipped) *skipped = k;
    return ngb::boot::live_counters().running ? 1 : 0;
}

int ngb_boot_apu_voices(unsigned long long* out) {
    uint64_t v[5];
    ngb::boot::apu_voice_counters(v);
    for (int i = 0; i < 5; ++i) out[i] = v[i];
    return ngb::boot::live_counters().running ? 1 : 0;
}

int ngb_boot_apu_vp_diag(unsigned long long* out) {
    uint64_t v[4];
    ngb::boot::apu_vp_diag(v);
    for (int i = 0; i < 4; ++i) out[i] = v[i];
    return ngb::boot::live_counters().running ? 1 : 0;
}

int ngb_boot_apu_feed(unsigned long long* out) {
    uint64_t v[ngb::boot::kApuFeedCounters];
    ngb::boot::apu_feed_counters(v);
    for (int i = 0; i < ngb::boot::kApuFeedCounters; ++i) out[i] = v[i];
    return ngb::boot::live_counters().running ? 1 : 0;
}

unsigned char* ngb_boot_guest_ptr(unsigned va, unsigned len) { return ngb::boot::guest_ptr(va, len); }
void ngb_boot_set_saves_blocked(int on) { ngb::boot::set_saves_blocked(on != 0); }
int ngb_boot_game_image_hash(char* out, unsigned cap) {
    const std::string h = ngb::boot::game_image_hash();
    if (!out || cap < h.size() + 1) return 0;
    std::memcpy(out, h.c_str(), h.size() + 1);
    return static_cast<int>(h.size());
}

long long ngb_boot_guest_ms(void) { return static_cast<long long>(ngb::boot::guest_ms()); }

int ngb_boot_guest_clock(long long* out) {
    const ngb::boot::GuestClock c = ngb::boot::guest_clock();
    out[0] = c.guest_ns / 1000000;
    out[1] = c.idle_ns / 1000000;
    out[2] = c.device_wait_ns / 1000000;
    out[3] = static_cast<long long>(c.device_waits);
    out[4] = static_cast<long long>(c.device_wait_timeouts);
    out[5] = static_cast<long long>(c.device_hold_releases);
    return ngb::boot::live_counters().running ? 1 : 0;
}

int ngb_boot_dev_wait(long long* out) {
    const ngb::boot::DevWaitSplit d = ngb::boot::dev_wait_split();
    for (int k = 0; k < ngb::boot::kDevWaitKinds; ++k) out[k] = d.kind_ns[k] / 1000000;
    out[7] = d.cpu_time ? static_cast<long long>(d.run_wall_ns / 1000000) : -1;
    out[8] = d.cpu_time ? static_cast<long long>(d.run_cpu_ns / 1000000) : -1;
    return ngb::boot::live_counters().running ? 1 : 0;
}

int ngb_boot_entry_gaps(char* out, size_t size) {
    if (!out || !size) return 0;
    const std::string s = ngb::boot::entry_gaps_summary();
    std::snprintf(out, size, "%s", s.c_str());
    return s.empty() ? 0 : 1;
}

int ngb_boot_guest_position(unsigned* thread, char* last_call, size_t size) {
    const ngb::boot::LiveCounters c = ngb::boot::live_counters();
    if (thread) *thread = c.current_thread;
    if (last_call && size) std::snprintf(last_call, size, "%s", c.last_kernel_call);
    return c.running ? 1 : 0;
}

int ngb_boot_wait_report(long long first_ms, long long repeat_ms, void (*line)(const char*)) {
    const std::vector<std::string> v = ngb::kshim::waitwatch::report(first_ms * 1000000ll, repeat_ms * 1000000ll);
    for (const std::string& l : v) line(l.c_str());
    return static_cast<int>(v.size());
}

int ngb_boot_wait_dump(char* out, size_t size) {
    if (!out || !size) return 0;
    const std::string s = ngb::kshim::waitwatch::dump();
    std::snprintf(out, size, "%s", s.c_str());
    return s.empty() ? 0 : 1;
}

int ngb_boot_live_summary(char* out, size_t size) {
    if (!out || !size) return 0;
    const std::string s = ngb::boot::live_summary();
    std::snprintf(out, size, "%s", s.c_str());
    return 1;
}

int ngb_boot_check_game(const char* argv0, char* msg, size_t size) {
    std::string layout;
    const std::string why = ngb::boot::check_game_layout(ngb::platform::root_from_argv0(argv0), layout);
    std::snprintf(msg, size, "%s", why.c_str());
    return why.empty() ? 0 : 1;
}

int ngb_boot_prepare_saves(const char* argv0, char* summary, size_t size) {
    ngb::platform::PathRoots roots;
    roots.root = ngb::platform::root_from_argv0(argv0);
    // The title id from the XBE's headers (the certificate sits in the first pages); without it T:\ and U:\ wait
    // for the kernel shim, which reads the same id at load time.
    bool have_id = false;
    {
        std::vector<uint8_t> head;
        std::string id;
        if (ngb::boot::read_game_file_head(roots.root, "default.xbe", head, 64u * 1024u) &&
            ngb::platform::xbe_title_id(head.data(), head.size(), id)) {
            roots.title_id = id;
            have_id = true;
        }
    }
    int failed = 0;
    for (const std::string& d : ngb::platform::writable_dirs(roots)) {
        const std::string p = roots.root + "/" + d;
        if (::mkdir(p.c_str(), 0777) != 0 && errno != EEXIST) ++failed;
    }
    {
        const std::string logs = roots.root + "/logs";   // first run on a flat (archive) layout
        if (::mkdir(logs.c_str(), 0777) != 0 && errno != EEXIST) ++failed;
    }
    const std::string t = have_id ? "saves/TDATA/" + roots.title_id : "(title id unknown)";
    const std::string u = have_id ? "saves/UDATA/" + roots.title_id : "(title id unknown)";
    std::snprintf(summary, size, "E=%s/saves T=%s U=%s failed=%d", roots.root.c_str(), t.c_str(), u.c_str(), failed);
    return failed ? 1 : 0;
}
