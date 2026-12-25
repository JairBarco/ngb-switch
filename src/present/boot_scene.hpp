// SPDX-License-Identifier: GPL-3.0-or-later
// The game NRO's splash until the game's first frame (ROADMAP M4/M5): a draw list under the settings overlay. Portable so
// the host goldens show what the console draws. Plain words only; the frame counter and output mode live in the diag
// overlay and logs. Synthetic text and our own icon only; no game content.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "game_profile.hpp"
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
    std::string banner;                 // BootView::Notice: one centred line (the first-boot restart notice)
};

// rc4: the boot is a plain black screen (like other ports); the full screen paints its own dark panel over it.
constexpr Color kBootClear{0, 0, 0, 255};
constexpr Color kBootPanel{12, 16, 28, 255};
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
constexpr const char* kSplashHint = "Hold Minus+R: settings   Hold +: stop the boot";
constexpr const char* kSplashTitle = ngb::profile::kSplashTitle;   // game_profile.hpp

void build_boot(DrawList& dl, Extent e, const BootInfo& info);   // the full screen (steps, bar, elapsed, stall lines)

// What the boot shows (rc4). Black by default; Line and Full appear only on a trigger; Hidden once the game has a frame.
// Notice: one centred line on black, shown on request even where the screen would be black or hidden (restart notice).
enum class BootView : std::uint8_t { Black, Line, Full, Hidden, Notice };
constexpr std::uint64_t kBootTextAfterMs = 8000;   // settings general.boot_text_after_s default

struct BootUiInput {
    std::uint64_t elapsed_ms = 0;
    SplashStage stage = SplashStage::Start;
    bool stalled = false;           // splash_stalled(info): the watchdog or 10 s without progress
    bool y_held = false;            // the raw pad, polled every loop pass, also on the black screen
    bool have_game_frame = false;
    bool notice = false;            // a warning the user must see (for example not enough memory): Full
    bool banner = false;            // show BootInfo::banner (Notice view), over every other state
};

// The view state machine. Triggers: elapsed >= text_after_ms with no game frame -> Line; stalled, a failed start, Y held
// (latched for the rest of the boot), a notice or show_details -> Full. The first game frame -> Hidden, for good: no fade, no leftover.
class BootUi {
public:
    BootUi(bool show_details, std::uint64_t text_after_ms) : show_details_(show_details), text_after_ms_(text_after_ms) {}
    BootView update(const BootUiInput& in);
    BootView view() const { return view_; }
private:
    bool show_details_;
    std::uint64_t text_after_ms_;
    bool y_latched_ = false;
    BootView view_ = BootView::Black;
};

// "Loading game data... 9 s": the single small line at the bottom of the Line view.
std::string boot_line_text(SplashStage s, std::uint64_t elapsed_ms);
// Draws the view: nothing for Black and Hidden (the clear is black), one dim line for Line, build_boot for Full.
void build_boot_view(DrawList& dl, Extent e, const BootInfo& info, BootView v);

// rc7: the shader progress line (no silent compile stall). While pipelines are compiling or recipes wait for the
// prewarm, one dim line in the bottom-right corner, over the game picture and the boot views: "Preparing shaders... 42".
// ShaderProgress holds it for kShaderProgressHoldMs after the queue empties so a lone compile does not flicker it.
constexpr std::uint64_t kShaderProgressHoldMs = 1000;
std::string shader_progress_text(std::uint64_t left);
class ShaderProgress {
public:
    // left: pipelines queued plus recipes not released; returns true while the line is shown.
    bool update(std::uint64_t left, std::uint64_t now_ms);
    std::uint64_t shown_left() const { return shown_; }
private:
    std::uint64_t shown_ = 0, last_busy_ms_ = 0;
    bool visible_ = false;
};
void build_shader_progress(DrawList& dl, Extent e, std::uint64_t left);

// rc10: the first-launch shader prewarm screen. Every shader the game is known to need is built once before it starts
// (later launches load them from the SD card), with a bar, the count and the time left; B skips (the rest then builds
// while the game runs, as before).
struct ShaderPrewarmView {
    std::uint64_t done = 0, total = 0;   // pipeline builds
    std::uint64_t eta_ms = 0;
    bool measuring = false;              // fewer than 4 builds done: the time left is a first estimate
};
std::string shader_prewarm_title(std::uint64_t done, std::uint64_t total);   // "Preparing shaders 12 / 345"
std::string shader_prewarm_eta_text(std::uint64_t eta_ms, bool measuring);   // "About 1 min 05 s left"
constexpr const char* kShaderPrewarmHint = "B  Skip (shaders then build while you play)";
constexpr const char* kShaderPrewarmNote = "First launch only: the game will start right after.";
void build_shader_prewarm(DrawList& dl, Extent e, const ShaderPrewarmView& v);

}  // namespace ngb::present
