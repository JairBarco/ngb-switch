// SPDX-License-Identifier: GPL-3.0-or-later
// The game NRO's splash until the game's first frame (ROADMAP M4/M5): a draw list under the settings overlay. Portable so
// the host goldens show what the console draws. Plain words only; the frame counter and output mode live in the diag
// overlay and logs. Synthetic text and our own icon only; no game content.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "presenter.hpp"

namespace ngb::present {

// Mirrors boot::BootStage (src/switch/boot/boot_progress.h), same order, so the splash builds on the host.
enum class SplashStage : std::uint8_t { Start, Files, Kernel, Graphics, Audio, GuestStart, FirstDraw, TitleFrame, Done, Failed };

// The optional private background (tools/ngbtool/splash.py): run-length cells of a 160x90 grid, drawn behind everything
// at 8 px per cell on 1280x720 and 12 px on 1920x1080. Generated into the staged build tree only; never committed.
constexpr int kSplashBgW = 160, kSplashBgH = 90;
struct SplashBgRun { std::uint8_t x, y, w, r, g, b; };
struct SplashBg { const SplashBgRun* runs; std::size_t count; };
// The background embedded in this build (src/present/splash_bg.inc), or nullptr: the original look.
const SplashBg* splash_embedded_bg();

struct BootInfo {
    const SplashBg* background = nullptr;   // null: the embedded one, if any (tests pass their own)
    std::string version;
    bool running = true;                // the boot thread has not finished
    bool paused = false;                // the guest is parked by the overlay (PauseGate::parked)
    bool pause_requested = false;
    std::string status;                 // the shareable boot report (several lines), empty while booting
    OutputMode mode = OutputMode::Handheld;
    std::uint64_t frame = 0;            // not drawn on the splash (diag overlay only)
    SplashStage stage = SplashStage::Start;
    std::uint64_t elapsed_ms = 0;       // since the boot started
    std::uint64_t stall_ms = 0;         // since the last progress
    std::string last_lines[3];          // the last boot-ui.log lines, drawn small and dim only while stalled
    bool stalled = false;               // the progress source says so; 10 s without progress counts too
};

constexpr Color kBootClear{12, 16, 28, 255};
constexpr std::uint64_t kStallShowMs = 10000;
constexpr int kSplashRows = 5;

// The five plain-word rows, in the order the boot runs them: 0 Starting graphics, 1 Starting audio, 2 Loading game data, 3 Starting the game, 4 Almost there.
int splash_row(SplashStage s);
const char* splash_row_text(int row);
const char* splash_stage_text(SplashStage s);                    // the row's words for the stage
const char* splash_stage_name(SplashStage s);                    // the code name, for boot-ui.log
std::string splash_stall_text(SplashStage s, std::uint64_t stall_ms);   // "Still loading: Starting audio, 12 s"
std::string splash_elapsed_text(std::uint64_t elapsed_ms);       // "Elapsed 1:05" (m:ss)
bool splash_stalled(const BootInfo& info);
float splash_progress(SplashStage s);                            // 0..1 for the bar
// The splash goes away when the game has presented its first frame.
bool splash_visible(SplashStage s, bool have_game_frame);
constexpr const char* kSplashHint = "Minus+R: settings   +: quit";
constexpr const char* kSplashTitle = "Ninja Gaiden Black (ngb-switch)";

void build_boot(DrawList& dl, Extent e, const BootInfo& info);

}  // namespace ngb::present
