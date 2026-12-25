// SPDX-License-Identifier: GPL-3.0-or-later
// Game NRO runtime bring-up (boot_runtime.cpp). No libnx or kernel-shim types cross this header.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Boots the title (ADR 0023) and returns when the run ends; status gets the shareable report. 0 = entry reached.
// Blocks: the game NRO runs it on its own thread while the main thread presents (src/switch/boot/main.cpp).
int ngb_boot_runtime_init(const char* argv0, char* status, size_t size);
void ngb_boot_runtime_exit(void);
// Asks the running guest to stop at its next dispatch (user quit during or after the boot); safe from any thread, a no-op
// when no run is active. The caller still bounds its wait for the boot thread: a guest stuck inside a service ignores it.
void ngb_boot_request_stop(void);
// XC_LANGUAGE (1..9) the game reads at boot; call before ngb_boot_runtime_init. Default 1 (English).
void ngb_boot_set_xbox_language(unsigned id);
// XC_VIDEO the game reads at boot (0x10000 = widescreen); call before ngb_boot_runtime_init. Default 0 (4:3).
void ngb_boot_set_xbox_video_flags(unsigned flags);

// Same-title relaunch (relaunch.hpp): before init, 1 appends to boot.log instead of truncating it; after init returns,
// ngb_boot_relaunch_requested() is 1 when the title asked for a quick reboot into itself (an empty launch path).
void ngb_boot_set_log_append(int append);
int ngb_boot_relaunch_requested(void);

// Ready gates (docs/perf/BOOT_TIME.md section 11, src/devices/ready_gate.hpp): the guest boot thread starts before the
// renderer and the audio engine are up and waits (bounded, logged as "WAIT ready-gate ..." lines) at the first push-buffer
// kick (gate 0, the renderer) and the first audio frame (gate 1, the audio engine). Arm both before the boot thread is
// created; open each once its service is up (the renderer's tap installed, the voice tap set); mark it unavailable when
// the service will not come (init failed, display failed): the guest then goes on without it. ngb_boot_request_stop
// releases every gate that is still pending, so a user quit never leaves the guest waiting.
enum { NGB_GATE_RENDERER = 0, NGB_GATE_AUDIO = 1 };
void ngb_boot_gates_arm(void);
// 1 when the guest was still waiting or had not reached the gate; 0 when it already gave up (timeout, quit), which means
// the caller must not install the service any more.
int ngb_boot_gate_open(int gate);
void ngb_boot_gate_unavailable(int gate);
// 0 never armed, 1 pending (the guest would wait at it), 2 ready, 3 unavailable (failed, quit or the guest gave up).
int ngb_boot_gate_state(int gate);
// Milliseconds the guest spent waiting at the gate (0: it never waited).
long long ngb_boot_gate_waited_ms(int gate);
// rc10: 1 while the main thread shows the first-launch shader prewarm (a deliberate wait): a guest already waiting at a
// gate keeps waiting instead of giving up after the 30 s budget. 0 ends the hold; the budget restarts in full.
void ngb_boot_gate_hold(int on);

// Pause hook for the settings overlay (M6, ADR 0002 section 3). ngb_boot_pause(1) asks the guest to stop at its next
// service point, ngb_boot_pause(0) releases it; ngb_boot_parked() is 1 once the guest has really stopped. The gate is
// ngb::overlay::PauseGate, served every 1/60 s of guest time by glue::ServiceTick (OVERLAY_MENU.md section 9, F1).
void ngb_boot_pause(int paused);
int ngb_boot_parked(void);
unsigned long long ngb_boot_pause_parks(void);

// Frame pacing (ADR 0031), set before ngb_boot_runtime_init. realtime=1 anchors the guest's 60 Hz vblank to the wall
// clock (a guest faster than the console waits; a slower one runs late, never in a catch-up burst; guest time is never
// scaled). before_vblank (may be NULL) runs on the guest thread right before each vblank is raised: the pad is sampled
// there. It must not block.
void ngb_boot_set_vblank_pacing(int realtime, void (*before_vblank)(void*), void* user);
// The guest's vblank as the presenter sees it: vblanks raised, wall ns of the last one (steady clock, -1 none), wall ns
// the next one is due at (-1 unknown), times the guest fell behind real time, total ns vblanks waited for the wall clock.
void ngb_boot_vblank_clock(unsigned long long* count, long long* last_wall_ns, long long* next_wall_ns,
                           unsigned long long* reanchors, long long* waited_ns);
// Phase lock (opt-in, NGB_PACE_PHASE_LOCK=1): moves the guest's later vblanks by `ns` of wall time (positive: later).
void ngb_boot_vblank_phase_nudge(long long ns);

// Game speed (ADR 0040): 0 off, 1 measure, 2 auto (60 when the game keeps up, else as many 1/60 s ticks per frame as
// the wall clock needs, so the game keeps real time), 3 lock30 (the frame-rate option "30 (full speed)": at least two
// ticks a frame, presentation interval two). Before ngb_boot_runtime_init it sets the start mode (default 2); after,
// it switches at the next vblank.
void ngb_boot_set_game_speed(int mode);
// Counters of the controller: guest frames it saw, logic ticks they ran, ticks per frame now (zeros before the boot).
// Game speed over a span = delta ticks / (60 * delta wall seconds).
void ngb_boot_game_speed(unsigned long long* frames, unsigned long long* ticks, unsigned* ticks_now);
// Game-speed step-down backoff (rc7 default): one diag line, "GAME_SPEED_BACKOFF on=.. backoffs=.. down_need=..
// frames_at=45:..,90:..,180:..,360:..". Writes at most n bytes; returns the length.
int ngb_boot_game_speed_backoff_line(char* buf, unsigned long n);

// NV2A pusher thread placement (ADR 0033), before ngb_boot_runtime_init: on_start runs first on the pusher thread (the game
// NRO pins it to the render core at priority 0x2C). The pusher itself stays off unless NGB_PUSHER=async; sync is the default.
void ngb_boot_set_pusher_thread_hook(void (*on_start)(void*), void* user);

// Counters of the game's file I/O so far (reads, blocked_ms, max_stall_ms, zpack hit rate), one line, no names. Copies at
// most size-1 bytes; returns 0 and an empty string when the kernel is not up. Safe to call from the presenter thread.
int ngb_boot_io_summary(char* out, size_t size);
// Missed indirect calls so far, one line "misses=N not_code=M" (rc11: a call to a target with no translated function is skipped with
// eax = 0; any non-zero count in a diag names a lift gap to feed to the annotation set). Always 1.
int ngb_boot_icall_summary(char* out, size_t size);

/* rc11 stall attribution: cumulative ms the guest was blocked in file reads. */
double ngb_boot_io_blocked_ms(void);
// ADR 0041: the NV2A pusher line for the diag log (mode, watchdog fallbacks and reason, device-lock contention).
// 0 before the runtime exists.
int ngb_boot_pusher_summary(char* out, size_t size);

// Live counters of the running boot (racy reads; boot screen and stall watchdog). out[] gets, in order: kernel_calls,
// distinct_exports, threads_created, threads_exited, files_opened, nv2a_kicks, nv2a_flips, vblanks, guest_ms (at most n
// of them). Returns 1 while a boot runs, 0 before (zeros).
enum { NGB_BOOT_LIVE_COUNTERS = 9 };
int ngb_boot_live_counters(unsigned long long* out, size_t n);
// APU voice processor (ADR 0039): writes the VP frames run, 1 if paced by the wall clock, and the frames a paced
// catch-up skipped; returns 1 while a boot runs.
int ngb_boot_apu_progress(unsigned long long* vp_frames, int* paced, unsigned long long* skipped);
// APU voice lists (APU_VOICES): out[5] = 2D, 3D, multipass list voice records, voices on, voices ended.
int ngb_boot_apu_voices(unsigned long long* out);
// APU feed tracking (ADR 0043): out[7] = {SSL list changes, stale SSL list changes, guest-fed rings, stale ring entries
// (replays), voice frames held, holds, holds given up}.
int ngb_boot_apu_feed(unsigned long long* out);  // 13 counters (rt_boot.hpp apu_feed_counters, kApuFeedCounters)
// The voice processor thread since the last call (rt_boot.hpp apu_vp_diag; taking resets the maxima): out[4] = {loop
// iterations, latest wake-up ns, longest wait for the APU lock ns, longest locked chunk ns}.
int ngb_boot_apu_vp_diag(unsigned long long* out);
// The guest clock in ms (0 before the boot runs): cheap, lock-free, for the skip_intro schedule on the guest's vblank hook.
long long ngb_boot_guest_ms(void);
// RC13 Cheats: host pointer into guest RAM (NULL when unmapped or before the boot), the save-folder gate, and the loaded game
// image's SHA-1 as 40 hex digits (returns its length, 0 when not loaded yet or `cap` is too small).
unsigned char* ngb_boot_guest_ptr(unsigned va, unsigned len);
void ngb_boot_set_saves_blocked(int on);
int ngb_boot_game_image_hash(char* out, unsigned cap);
// GUEST_CLOCK (RC12 3.1): out[6] = guest ms, ms guest time jumped while idle, wall ms the idle dispatcher waited for a
// busy device (guest time standing still), device waits, device-wait timeouts, hold-cap releases. Cumulative; zeros
// before the boot. Returns 1 while a boot runs.
enum { NGB_BOOT_GUEST_CLOCK = 6 };
int ngb_boot_guest_clock(long long* out);
// DEV_WAIT (RC13 C2): out[9] = device-wait wall ms by what the pusher was doing (decode, flip, uber, submit, lock, reserve,
// idle: boot/rt_boot.hpp DeviceWaitKind order), then the pusher's chunk wall ms and thread CPU ms (-1 both unless
// NGB_PUSHER_CPU_TIME=1). Cumulative; zeros before the boot.
enum { NGB_BOOT_DEV_WAIT = 9 };
int ngb_boot_dev_wait(long long* out);
// NGB_ENTRY_GAPS=1 only: the "ENTRY_GAPS ..." diag line (rt_boot.hpp entry_gaps_summary). 0 (empty) when off.
int ngb_boot_entry_gaps(char* out, size_t size);
// The guest scheduler's state for a stall report (threads, which one runs, what each waits on; spin loops; NV2A and
// fibre counters), several lines. Holds guest addresses, no game bytes. Racy: call it only when the guest looks stuck.
int ngb_boot_live_summary(char* out, size_t size);

// Where the guest is: the thread the scheduler runs and our name of the last kernel call that returned. 1 while running.
int ngb_boot_guest_position(unsigned* thread, char* last_call, size_t size);
// Wait watch (src/kshim/wait_watch.hpp): calls line() with one "WAIT <api> obj=<type>@<addr> by thread t<id> for <s> s
// (signalled by: <source>)" per blocking wait open for first_ms, repeated every repeat_ms while it lasts. Returns the
// count. One caller thread only. ngb_boot_wait_dump(): every open wait, for a stall snapshot.
int ngb_boot_wait_report(long long first_ms, long long repeat_ms, void (*line)(const char*));
int ngb_boot_wait_dump(char* out, size_t size);

// Save paths on the SD card (PLATFORM_CODE.md section 4): creates the folders the writable drives map to under the NRO's
// folder, E:\ = <root>/saves and T:\ = <root>/saves/TDATA/<title id> (title id read from game/default.xbe's headers),
// before the boot. summary gets one shareable line. 0 = every folder exists.
// First-boot check of the game files (NGBA archive layout: every game.zpk.NNN present with the expected size, header
// and index valid). 0 = fine (or a game/ tree, or no game yet); 1 = msg holds one line naming the file, its size on
// the card and the expected size ("... upload it again"). The caller must not start the game then.
int ngb_boot_check_game(const char* argv0, char* msg, size_t size);

int ngb_boot_prepare_saves(const char* argv0, char* summary, size_t size);

#ifdef __cplusplus
}
#endif
