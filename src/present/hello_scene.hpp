// SPDX-License-Identifier: GPL-3.0-or-later
// The hello NRO's screen (ROADMAP M1) as a draw list, plus the milestone lines it logs. Portable so the host goldens
// show exactly what the console draws. Synthetic text only; no game content.
#pragma once
#include <cstdint>
#include <string>

#include "presenter.hpp"

namespace ngb::present {

struct HelloInfo {
    std::string version;         // ngb_version_string()
    std::string backend;         // Backend::name()
    std::string gpu_status;      // one line, e.g. "Vulkan: NXVK <device name> (ADR 0024)"
    OutputMode mode = OutputMode::Handheld;
    std::uint64_t frame = 0;
    std::uint64_t buttons = 0;   // platform::SwBtn bits read this frame
    int idle_exit_s = 0;         // seconds left before the idle auto-exit, 0 hides the line
};

constexpr Color kHelloClear{16, 24, 40, 255};

// Text scale for an extent: 2 at 720 lines, 3 at 1080 lines.
int hello_text_scale(Extent e);
// Four 32x32 (x scale) corner markers (red, green, blue, white from top-left, clockwise) so a photo or emulator
// screenshot shows that the whole surface is visible, then the text block.
void build_hello(DrawList& dl, Extent e, const HelloInfo& info);

// Milestones written by the hello NRO, one per line, prefix "NGB_HELLO ". The emulator runner and the founder's console
// run grep for these names (docs/architecture/PRESENTER.md section 5).
namespace milestone {
constexpr const char* kStart = "START";
constexpr const char* kVkDeviceOk = "VK_DEVICE_OK";
constexpr const char* kVkDeviceSkipped = "VK_DEVICE_SKIPPED";   // built without NXVK
constexpr const char* kVkDeviceFail = "VK_DEVICE_FAIL";         // NXVK build, device or swapchain refused: fb fallback
constexpr const char* kVkFeatures = "VK_FEATURES";                // boot feature probe (summarize_vk_features)
constexpr const char* kVkCaps = "VK_CAPS";                      // capability probe summary (summarize_vk_caps)
constexpr const char* kDisplayOk = "DISPLAY_OK";
constexpr const char* kClearOk = "CLEAR_OK";
constexpr const char* kButtonRead = "BUTTON_READ";
constexpr const char* kModeChange = "MODE_CHANGE";
constexpr const char* kExitRequested = "EXIT_REQUESTED";
constexpr const char* kExitOk = "EXIT_OK";
constexpr const char* kSettingsLoaded = "SETTINGS_LOADED";    // path, file warnings/error, corrupt file kept as .bad
constexpr const char* kSettingsSaved = "SETTINGS_SAVED";
constexpr const char* kSettingsApplied = "SETTINGS_APPLIED";  // resolved graphics now in effect (mode, render size)
constexpr const char* kOverlayOpen = "OVERLAY_OPEN";
constexpr const char* kOverlayClose = "OVERLAY_CLOSE";
constexpr const char* kGamePause = "GAME_PAUSE";              // pause requested / released (game NRO; hello has no game)
constexpr const char* kFail = "FAIL";
}  // namespace milestone

// "NGB_HELLO <name> <detail>\n" (detail may be empty).
std::string milestone_line(const char* name, const std::string& detail);

}  // namespace ngb::present
