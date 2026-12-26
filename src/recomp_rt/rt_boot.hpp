// SPDX-License-Identifier: GPL-3.0-or-later
// Boot sequence for a lifted title (ADR 0023): the same code runs in the macOS host boot harness (tools/host-boot,
// ADR 0019 stage B3, local only) and in the Switch game NRO (src/switch/boot).
//   1. reserve the 4 GiB guest space (platform/mem/guest_space) and build the kernel shim on it, with a POSIX file
//      backend rooted at <root> (D:\ = <root>/game, read-only) and the guest-thread scheduler through the glue;
//   2. put the Xbox MMIO devices on the device bus and install the ADR 0018 fault handler where the platform has one;
//   3. load the XBE (headers + preload sections), set the lifter's code range, bind the kernel thunk table;
//   4. start the entry point as the first guest thread and run the scheduler until every thread exits, it deadlocks,
//      a time limit passes, or the first unimplemented kernel service stops it (the kernel shim's fail-loud path).
// The report holds counts and our own export names only, so it can be shared; the detailed log (which may contain
// guest addresses) goes to the caller's sink and stays local.
#pragma once
#include "game_speed.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "nv2a.hpp"
#include "pad_source.hpp"

namespace ngb::kshim { class IVfs; }

namespace ngb::boot {

// Host harness only (tools/host-boot io_model_vfs.hpp): what the boot tells a file-system decorator about the guest.
struct VfsHooks {
    std::function<bool()> on_guest_thread;          // true on the thread that runs guest code
    std::function<int64_t()> guest_ns;              // guest clock (guest thread only)
    std::function<void(uint64_t ns)> charge_guest;  // advance the guest clock (guest thread only)
};

struct BootOptions {
    std::string xbe_path;   // the title's default.xbe (read into host memory)
    std::string root;       // host directory holding game/ (D:\) and the writable drives (path_map.hpp layout)
    uint32_t xbox_language = 1;  // XC_LANGUAGE the game reads via ExQueryNonVolatileSetting (1 English .. 9 Portuguese)
    uint32_t xbox_video_flags = 0;  // XC_VIDEO (0x10000 = widescreen 16:9, 0 = 4:3), from the profile's `widescreen` key
    int64_t time_limit_ns = 30'000'000'000;  // guest time; -1 = none
    uint32_t window = 128u << 20;            // guest RAM window (KernelConfig::window)
    ngb::platform::IXboxPadSource* pads = nullptr;  // gamepad input; null = platform::pad_source() (may be null)
    bool fault_handler = true;               // install the ADR 0018 handler when the platform supports it
    // Reserve the 4 GiB guest space when the platform supports it (ADR 0023). false = the console layout on any host:
    // kshim's own window only, as on Horizon where GuestSpace::supported() is false (host-boot --console-memory).
    bool guest_space = true;
    bool entry_checkpoints = true;           // guest time and preemption at lifted function entries (ngb_rt.h)
    std::function<void(const std::string&)> log;  // detailed local log (default: stderr)
    // Host service point (game NRO: the overlay's PauseGate, OVERLAY_MENU.md follow-up F1): called every
    // service_period_ns of guest time in the scheduler's dispatch context (glue::ServiceTick). It may block; the
    // whole guest then waits there. nullptr = none (the host harness and every replay leave it unset).
    void (*service_point)(void* user) = nullptr;
    void* service_user = nullptr;
    int64_t service_period_ns = 16'666'667;
    // Measurement window (local perf runs, docs/perf/FRAME_BUDGET.md): at the first vblank at or after this guest
    // time, snapshot the counters into BootReport::window_start (the end-of-run values go to window_end), so a
    // steady-state segment such as gameplay is measured in one run without the boot. -1 = off. window_probe, if set,
    // adds caller counters (the host renderer's) to both snapshots; it runs on the guest host thread.
    int64_t perf_window_ns = -1;
    std::function<std::string()> window_probe;
    // Called on the guest host thread at every vblank, after the device service (ADR 0038 frame log, local runs). It
    // gets the guest time in ns; the caller reads whatever clocks it needs. Empty: none.
    std::function<void(int64_t guest_ns)> vblank_probe;
    // Where the NV2A push-buffer parse runs (ADR 0033). Unless pusher_set, the boot reads NGB_PUSHER (exactly "sync" or
    // "async"; unset, empty or anything else is sync, with one log line for an unknown value). Sync is deterministic
    // and the default everywhere; async starts the NV2A pusher thread and installs the scheduler's device-wait hooks.
    // pusher.on_thread_start lets the game NRO place the thread (core 1, priority 0x2C).
    ngb::dev::PusherOptions pusher;
    bool pusher_set = false;
    // Deterministic captures (host harness --deterministic-capture): the scheduler waits for a busy async pusher on
    // progress alone (no 2 s wall-clock give-up) and NGB_SCHED_DEVICE_HOLD_MS is ignored, so guest time never depends
    // on host load. False everywhere else (the console keeps the wall-clock budget).
    bool deterministic_device = false;
    // Game speed (ADR 0040, game_speed.hpp): Off everywhere but the game NRO (and harness runs that ask for it); the
    // controller adapts the title's ticks per frame to the wall clock so its simulation keeps real time.
    ngb::rt::GameSpeedConfig game_speed;
    // Harness only (ADR 0040 A/B): sleep this long on the guest thread for every guest flip, a stand-in for the extra
    // CPU time per frame of a slower machine (0 = off; never set by the game NRO).
    int64_t throttle_flip_ns = 0;
    // Harness only (tools/host-boot --io-model, NGB_HOST_IO_TRACE): wraps the game file backend (ArchiveVfs or
    // PosixVfs) in a decorator the kernel then uses. Returns null for no wrapping. nullptr (the default, and always
    // in the game NRO): the kernel sees the backend itself.
    std::function<std::unique_ptr<ngb::kshim::IVfs>(ngb::kshim::IVfs& inner, const VfsHooks& hooks)> vfs_wrap;
    // Harness only (tools/host-boot --load guest-jitter): called on the guest thread at every lifted-code entry
    // checkpoint (every 64 function entries), inside the guest's own work, so a sleep there makes the guest's frames
    // longer the way a slower CPU does. nullptr (the default, and always in the game NRO): nothing is called.
    void (*entry_probe)() = nullptr;
    // Boot progress (game NRO boot screen and watchdog, src/switch/boot/boot_progress.h): called on the boot thread at
    // each setup step. stage is "files", "kernel" or "guest-start" when a stage begins, nullptr for sub-progress.
    // Counts and our own names only. nullptr = none (the host harness).
    void (*progress)(const char* stage, const char* detail) = nullptr;
};

struct BootReport {
    std::string stage;               // last stage reached: reserve, load, bind, entry, run, stopped
    std::string end;                 // why the run ended (all-exited, deadlock, time-limit, unimplemented, error)
    std::string first_unimplemented; // our export name of the first unimplemented service called, if any
    std::string relaunch_path;       // end == "relaunch": the launch data page's target (empty: the same title)
    bool guest_space = false;        // the reserved 4 GiB space was used (else kshim's own window)
    uint64_t kernel_calls = 0;
    uint32_t distinct_exports = 0;
    std::vector<std::string> exports_reached;  // our export names, in first-call order
    uint64_t threads_created = 0, threads_exited = 0;
    uint64_t files_opened = 0;       // successful opens through the file backend
    uint64_t nv2a_kicks = 0;         // pushbuffer pointer writes that reached the NV2A model
    std::string nv2a;                // NV2A pusher/puller counts (one line)
    std::string usb;                 // USB controller and gamepad counts (one line)
    uint64_t mmio_faults = 0;        // accesses served by the fault handler
    uint64_t console_alias = 0, console_stray = 0;  // console layout: alias / scratch-page accesses (ngb_rt.h)
    uint64_t mmio_direct = 0;        // classified MMIO accesses served without a fault (ngb_rt.h, PERF-11)
    uint64_t usb_accesses = 0;       // register accesses to the USB controller stubs
    uint64_t icall_misses = 0, untranslated = 0, debug_prints = 0;
    int bound_slots = 0;
    int64_t guest_ns = 0;
    std::string perf;                // NGB_PERF builds only: per-run counters and host ns (ngb_perf.h); else empty
    // BootOptions::perf_window_ns: key=value counter snapshots (counts, host ns and our export names only).
    std::string window_start, window_end;
    std::string game_speed;          // ADR 0040: one line (mode, frames, ticks, speed, frames by ticks), empty when off
};

// Runs the whole sequence. Returns 0 when the entry point was reached (whatever happened after), nonzero when a
// setup stage failed. Not re-entrant; the runtime is left in place afterwards (fibers of stopped guest threads are
// not unwound), so the process should exit after reading the report.
int run(const BootOptions& opt, BootReport& rep);

std::string format_report(const BootReport& rep);

// First-boot check of the game files in `root` (NGBA archive spec, src/kshim/archive_vfs.hpp). `layout` is set to
// "tree", "archive" or "none". Returns "" when the layout is usable (or absent: the XBE load then reports it), else one
// line naming the bad part file with its size on the card and the expected size.
std::string check_game_layout(const std::string& root, std::string& layout);
// Reads up to `max` bytes of <root>/game/<rel> from whichever layout is present (tree file or archive entry).
bool read_game_file_head(const std::string& root, const std::string& rel, std::vector<uint8_t>& out, size_t max);

// Live diagnostics for a watchdog (local logs only: holds guest addresses): the counters so far plus the most
// recent MMIO faults (guest address, size, read/write) and kernel calls. Safe to call from another host thread
// while the guest runs (reads are racy but bounded).
std::string live_summary();

// Counters of the running boot for a progress poll from another host thread (racy reads, no lock; zero before it
// starts). Counts only, shareable.
struct LiveCounters {
    bool running = false;
    uint64_t kernel_calls = 0, distinct_exports = 0, threads_created = 0, threads_exited = 0, files_opened = 0;
    uint64_t nv2a_kicks = 0, nv2a_flips = 0, vblanks = 0;
    int64_t guest_ms = 0;
    uint32_t current_thread = 0;            // the guest thread the scheduler runs now
    const char* last_kernel_call = "none";  // our name of the last kernel export that returned
};
LiveCounters live_counters();
// ADR 0041: one line for the diag log (pusher mode, watchdog fallbacks and reason, device-lock contention). Empty
// before the runtime exists. Racy totals, any thread.
std::string pusher_live_summary();

// NGB_ENTRY_GAPS=1 (RC12 diagnostic, off by default): one "ENTRY_GAPS ..." line (lifted-code stretches between entry
// checkpoints with no kernel call or switch: count, ms, ms in stretches >= 1 ms, log2 histogram, the longest), cumulative.
// Empty when off. Racy reads; any thread.
std::string entry_gaps_summary();
// RC12 device hold (ADR 0033 amendment): with the async pusher, guest time stands still behind a busy pusher for at most
// this many ms of wall time, then moves on to the next deadline (sched::Config::device_hold_ns). Default on since RC12.
constexpr int64_t kDeviceHoldDefaultMs = 5;
// NGB_SCHED_DEVICE_HOLD_MS: unset or empty = the default; -1 or "off" = no cap (the rc11 behaviour, the kill switch);
// 0..1000 = that many ms (0 = never hold: the clock moves on at once, which is NOT the old behaviour). Anything else:
// the default, and `why` says so. Returns sched::Config::device_hold_ns (-1 = no cap).
int64_t device_hold_ns_from_env(const char* v, std::string* why);
// RC13 C2 (counters only): what a device wait (guest time held behind the async pusher) is waiting on, for
// sched::Config::device_wait_kind. Decode = the pusher is parsing; the other three = the pusher waits for the renderer
// to take a flip (after_flip), split by the renderer's phase at that moment (prof_hooks.hpp g_render/g_record: a draw
// waiting for its pipeline to compile, a queue submit, anything else).
// Not in a flip wait, the pusher phase (dev::Nv2a::PusherPhase) splits the rest: Run = decode (inside run_pusher_l), and
// the time the pusher was NOT decoding: lock = waiting for the device lock, reserve = waiting for tap ring room,
// idle = between chunks / waking up (kPhaseOther). The seven sum to the waits' wall time.
enum DeviceWaitKind : int { kDevWaitDecode = 0, kDevWaitFlip, kDevWaitUber, kDevWaitSubmit, kDevWaitLock, kDevWaitReserve,
                            kDevWaitIdle, kDevWaitKinds };
int device_wait_kind_of(bool pusher_in_flip_wait, std::uint8_t render_phase, std::uint8_t record_phase,
                        std::uint8_t pusher_phase = 3 /* dev::Nv2a::kPhaseRun */);
const char* device_wait_kind_name(int kind);   // "decode", "flip", "uber", "submit", "lock", "reserve", "idle"
// Guest clock of the running boot in milliseconds (0 before it starts): for input scripts and other time sources.
int64_t guest_ms();
// RC13 Cheats (settings/cheats.hpp). Any thread, null / empty / no-op before the boot has loaded the game.
// Host pointer to [va, va + len) of guest RAM (GuestMemory::phys_ptr: physical == VA above the NULL guard), or nullptr.
uint8_t* guest_ptr(uint32_t va, uint32_t len);
// While on, the guest's save folders are read-only (kshim::Kernel::saves_blocked).
void set_saves_blocked(bool on);
// SHA-1 (40 lower-case hex digits) of the game image the boot loaded; empty until it is loaded. Names the disc for the cheats table.
std::string game_image_hash();
// Where guest time came from (the console diag's GUEST_CLOCK line, RC12 3.1): guest ns now, ns it jumped while the
// guest was idle, wall ns the idle dispatcher waited for a busy device with guest time standing still, and the device
// wait counts (sched::Scheduler::live_clock). Any thread; zeros before the boot.
struct GuestClock {
    int64_t guest_ns = 0, idle_ns = 0, device_wait_ns = 0;
    uint64_t device_waits = 0, device_wait_timeouts = 0, device_hold_releases = 0;
};
GuestClock guest_clock();
// The device-wait split for the console diag (DEV_WAIT line, RC13 C2): wall ns of device waits by DeviceWaitKind
// (decode, flip, uber, submit, lock, reserve, idle; they sum to GuestClock::device_wait_ns), and, with
// NGB_PUSHER_CPU_TIME=1, the wall and thread CPU ns of the pusher's chunks (cpu_time false = both 0). Any thread.
struct DevWaitSplit {
    int64_t kind_ns[kDevWaitKinds] = {};
    bool cpu_time = false;
    uint64_t run_wall_ns = 0, run_cpu_ns = 0;
};
DevWaitSplit dev_wait_split();
// ADR 0040: the game-speed controller's counters (racy reads; zeros when off or before the boot). frames: guest flips
// it saw; ticks: logic ticks those frames ran; ticks_now: ticks per frame in effect.
void game_speed_counters(uint64_t* frames, uint64_t* ticks, uint32_t* ticks_now);
// Step-down backoff state (GameSpeedConfig::down_backoff), any thread, racy totals. on = false: off or no controller.
struct GameSpeedBackoff {
    bool on = false;
    uint64_t backoffs = 0;            // failed steps down that doubled the threshold
    uint32_t down_need = 0;           // threshold in effect (frames)
    uint64_t frames_at_need[4] = {};  // controlled frames at 45, 90, 180, >= 360
    uint64_t light_downs = 0;         // rc10.1: quick steps back to 60 in light scenes
    uint64_t light_bounces = 0;       // ... that did not hold (the light path then rests)
};
GameSpeedBackoff game_speed_backoff();
// ADR 0040: change the controller's mode while the game runs (the frame-rate option); applied at the next vblank. Only
// when the boot started it (BootOptions::game_speed.mode not Off). Any thread.
void set_game_speed_mode(ngb::rt::GameSpeedMode m);

// NV2A flips and vblanks so far (0 before the boot starts); cheap and racy-safe: for boot-time stamps (tools/host-boot --boot-times).
void nv2a_progress(uint64_t* flips, uint64_t* vblanks);

// APU voice processor (ADR 0039): frames run so far, whether they are paced by the wall clock, and the frames a paced
// catch-up skipped after a stall. Racy reads, for the diagnostics line; zeros before the boot starts.
void apu_progress(uint64_t* vp_frames, bool* paced, uint64_t* skipped);

// APU voice lists and voice life (APU_VOICES line): out = {2D, 3D, multipass list voice records, voices turned on, voices
// ended}. Racy reads; zeros before the boot starts.
void apu_voice_counters(uint64_t out[5]);

// APU feed tracking (ADR 0043): out = {SSL list changes, stale SSL list changes, rewritten looping buffers, stale ring
// chunk entries, voice frames held, holds, holds given up, stall pauses, stall frames, then (rc11 lane C) VP-thread frames
// lost while the FE was trapped, halted, or otherwise not runnable, and idle-voice traps raised}. Racy reads; zeros before
// the boot starts.
constexpr int kApuFeedCounters = 13;
void apu_feed_counters(uint64_t out[kApuFeedCounters]);
// Maxima since the last call (resets them): {VP thread iterations, wake lateness ns, spin-lock wait ns, locked chunk ns}; zeros without a VP thread.
void apu_vp_diag(uint64_t out[4]);

// Host harness (tools/host-boot --realtime-from-ms): switch the voice processor to the wall clock now (ADR 0039, as
// the game NRO does at boot) and set its feed hold (ADR 0043). Guest thread only (the vblank service).
void apu_pace_wall_now(bool feed_hold, int resume_frames = -1);

// Whole file into `out` with one size query and one fread (the XBE read; no per-byte iterator). False on any error.
bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out);

// Guest-time limit for the game NRO: none (-1, run until the user quits) unless `env_ms` (the NGB_TIME_LIMIT_MS value,
// for test and diag builds) is a positive decimal number of milliseconds.
int64_t game_time_limit_ns(const char* env_ms);

}  // namespace ngb::boot
