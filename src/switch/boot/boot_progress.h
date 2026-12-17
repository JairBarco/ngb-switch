// SPDX-License-Identifier: GPL-3.0-or-later
// Boot progress for the game NRO (src/switch/boot/main.cpp): which start-up stage the boot is in, when it got there,
// the latest sub-progress (files opened, pipelines built, guest milestones), and a watchdog that notices a stall.
// The boot screen draws from boot_progress_get(); every stage, stall and (at most once a second) tick also goes to
// boot-ui.log. Each line is written by opening the file in append mode, writing, flushing and closing it (the pattern
// diag-NNN.txt uses), so the line survives a crash or a killed process; the fsync, milliseconds per call on an SD card,
// is done at once only for failure, stall, end-of-run and relaunch lines and otherwise as one batch by the watchdog
// thread within a second (rc4 boot time, docs/perf/BOOT_TIME.md): rc2 kept one handle open with
// only fflush, and the founder's card had no boot-ui.log after a crash and a killed run (HOS commits the size of a
// file still open for writing only on flush or close; assumption, unverified). Ticks are written by the watchdog
// thread, never on the caller's (guest) thread. boot-stage.txt next to it holds one line, the current stage,
// rewritten at every stage change.
//
// Stages are set in execution order on the console, which is not the enum order. Since BOOT_TIME.md section 11 the
// guest boot thread (Files, Kernel, GuestStart) runs in parallel with Graphics (display, renderer) and Audio, which
// report through boot_progress_set_background and never move the stage back:
//   Start -> Files (game-file check, archive open, XBE read) [Graphics, Audio in parallel]
//   -> Kernel (kernel shim, scheduler, devices) -> GuestStart (entry thread started) -> FirstDraw (first guest flip)
//   -> TitleFrame (kTitleFlips frames of real content presented) -> Done; Failed at any point.
// No libnx types here: the same file builds in the host test (tests/boot/test_boot_progress.cpp).
#pragma once
#include <cstdint>
#include <string>

enum class BootStage { Start, Files, Kernel, Graphics, Audio, GuestStart, FirstDraw, TitleFrame, Done, Failed };

// Thread-safe. Moves to stage s (timestamped), sets the detail and logs "STAGE <name> t=<ms> <detail>" (flush + fsync).
void boot_progress_set(BootStage s, const char* detail);

// For the services that now come up while the guest boots (display, renderer, audio; BOOT_TIME.md section 11): sets the
// stage only while the boot is still in Start, Files, Graphics or Audio; once the guest is in Kernel or later the same
// text is a tick instead, so the stage never goes back (the splash and the first-draw detection read it).
void boot_progress_set_background(BootStage s, const char* detail);

struct BootProgress {
    BootStage stage;
    uint64_t stage_start_ms;    // boot_progress_now_ms() clock
    uint64_t boot_start_ms;
    uint64_t last_progress_ms;  // last stage change or tick
    char detail[96];            // the stage's detail, or the newest tick's text
    bool stalled;               // no stage change or tick for kStallMs (never in Done or Failed)
    char last_lines[3][96];     // the newest boot-ui.log lines, oldest first ("" when fewer), for the boot screen
};
BootProgress boot_progress_get();   // snapshot for the screen

// Cheap heartbeat for sub-progress: updates last_progress_ms and the detail; "TICK t=<ms> <what>" goes to the log at
// most once a second, written by the watchdog thread (no file I/O here: it may run on the guest thread).
void boot_progress_tick(const char* what);

// ---- Extras (not used by the screen) ----
constexpr uint64_t kBootStallMs = 10000;   // the watchdog's stall threshold and its re-log period
constexpr unsigned kTitleFlips = 30;       // TitleFrame: this many renderer flips presented
const char* boot_stage_name(BootStage s);  // "Start", "Files", ...
uint64_t boot_progress_now_ms();           // the clock the snapshot's times use (steady, ms)

// boot-ui.log at `path` (absolute, e.g. sdmc:/switch/ngb-switch/boot-ui.log); a file over 512 KiB is moved to
// <path>.old first. Writes "----" and the self-test line "LOG OK path=<path>". When `path` cannot be written and
// `fallback` is set, the same at `fallback`. Returns false when neither works (boot_progress_log_status() says why);
// boot-stage.txt goes next to the log that worked.
bool boot_progress_open_log(const char* path, const char* fallback = nullptr);
std::string boot_progress_log_status();   // "ok path=..." or "failed path=... errno=N (...)"
// Writes a pending TICK line now (the watchdog does it once a second).
void boot_progress_flush_ticks();
// A raw line for the same file (the NGB_HELLO milestones), so one handle owns boot-ui.log. A trailing newline is optional.
void boot_progress_log_line(const char* line);

// What the watchdog appends under a STALL line (indented): guest scheduler state, I/O counters, pipeline queue, memory.
// Called on the watchdog thread without the progress lock held. May return several lines.
using BootStallProbe = std::string (*)();
void boot_progress_set_stall_probe(BootStallProbe p);
// Starts the watchdog thread (checks once a second; idempotent). boot_progress_stop() joins it and closes the log.
void boot_progress_start_watchdog();
void boot_progress_stop();

// Tests: resets all state (closes the log, stops the watchdog) and replaces the clock (nullptr = steady clock).
void boot_progress_test_reset(uint64_t (*clock_ms)());
// File appends and fsyncs so far (tests, boot-time table): most lines are only closed, the watchdog's batch and urgent lines fsync.
void boot_progress_sync_stats(uint64_t* appends, uint64_t* syncs);
// One watchdog check, as the thread runs it every second (pending tick first, then the batched fsync).
void boot_progress_watchdog_poll();
