// SPDX-License-Identifier: GPL-3.0-or-later
// Boot progress for the game NRO (src/switch/boot/main.cpp): which start-up stage the boot is in, when it got there,
// the latest sub-progress (files opened, pipelines built, guest milestones), and a watchdog that notices a stall.
// The boot screen draws from boot_progress_get(); every stage, stall and (at most once a second) tick also goes to
// boot-ui.log, opened in append mode, flushed and (stages, stalls) fsynced, so a hang can be read from the SD card.
//
// Stages are set in execution order on the console, which is not the enum order:
//   Start -> Graphics (display, renderer) -> Audio -> Files (game-file check, archive open, XBE read)
//   -> Kernel (kernel shim, scheduler, devices) -> GuestStart (entry thread started) -> FirstDraw (first guest flip)
//   -> TitleFrame (kTitleFlips frames of real content presented) -> Done; Failed at any point.
// No libnx types here: the same file builds in the host test (tests/boot/test_boot_progress.cpp).
#pragma once
#include <cstdint>
#include <string>

enum class BootStage { Start, Files, Kernel, Graphics, Audio, GuestStart, FirstDraw, TitleFrame, Done, Failed };

// Thread-safe. Moves to stage s (timestamped), sets the detail and logs "STAGE <name> t=<ms> <detail>" (flush + fsync).
void boot_progress_set(BootStage s, const char* detail);

struct BootProgress {
    BootStage stage;
    uint64_t stage_start_ms;    // boot_progress_now_ms() clock
    uint64_t boot_start_ms;
    uint64_t last_progress_ms;  // last stage change or tick
    char detail[96];            // the stage's detail, or the newest tick's text
    bool stalled;               // no stage change or tick for kStallMs (never in Done or Failed)
};
BootProgress boot_progress_get();   // snapshot for the screen

// Cheap heartbeat for sub-progress: updates last_progress_ms and the detail; logs "TICK t=<ms> <what>" at most once a
// second (flush, no fsync: it may run on the guest thread).
void boot_progress_tick(const char* what);

// ---- Extras (not used by the screen) ----
constexpr uint64_t kBootStallMs = 10000;   // the watchdog's stall threshold and its re-log period
constexpr unsigned kTitleFlips = 30;       // TitleFrame: this many renderer flips presented
const char* boot_stage_name(BootStage s);  // "Start", "Files", ...
uint64_t boot_progress_now_ms();           // the clock the snapshot's times use (steady, ms)

// boot-ui.log: opens `path` in append mode (a file over 512 KiB is moved to <path>.old first) and writes a separator.
// Every line from here on is flushed; stage, stall and raw lines are fsynced too.
void boot_progress_open_log(const char* path);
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
// One watchdog check, as the thread runs it every second.
void boot_progress_watchdog_poll();
