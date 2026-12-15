// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch settings library: schema, defaults, TOML load/save with validation and migration,
// per-mode (docked/handheld) profile resolution. Portable C++17, no Switch or game dependency.
// Design: docs/architecture/SETTINGS.md, docs/adr/0007-settings-architecture.md
#pragma once
#include <string>
#include <vector>

namespace ngb::settings {

constexpr int kConfigVersion = 2;

enum class OperationMode { Handheld, Docked };
enum class ProfileSelect { Auto, Handheld, Docked };  // Auto follows the console's operation mode
enum class ResolutionPreset { Auto, P480, P720, P1080, Scale };
enum class ShadowQuality { Off, Low, Medium, High };
enum class ControllerLayout { XboxPosition, NintendoLabel };

// Graphics options that may differ between docked and handheld.
struct GraphicsProfile {
    ResolutionPreset resolution_preset = ResolutionPreset::Auto;
    double resolution_scale = 2.0;  // only used by preset Scale: internal height = 480 * scale
    int anisotropic = 4;            // 1, 2, 4, 8, 16
    ShadowQuality shadow_quality = ShadowQuality::Medium;
    bool bloom = true;
    bool post_processing = true;
    bool widescreen = true;         // 16:9 projection; false keeps the original 4:3
    int fps_cap = 60;               // 30 or 60 (see SETTINGS.md: 30 is a presentation cap)
    bool vsync = true;
};

struct General {
    std::string language = "auto";  // "auto" or an ISO-style code the game supports
    ProfileSelect profile_select = ProfileSelect::Auto;
    bool performance_overlay = false;
};

struct Input {
    ControllerLayout layout = ControllerLayout::XboxPosition;
    double deadzone_left = 0.15;   // fraction of full deflection, 0..0.9
    double deadzone_right = 0.15;
    int rumble_strength = 100;     // 0..100, 0 disables rumble
};

struct Settings {
    General general;
    Input input;
    GraphicsProfile docked;
    GraphicsProfile handheld;
    // Defaults differ per mode: docked favours resolution, handheld favours battery/perf.
    Settings();
};

struct Diagnostics {
    std::vector<std::string> warnings;  // fixed-up values, unknown keys, migration notes
    std::string error;                  // set when the file could not be parsed at all
    int file_version = 0;               // 0 when absent
    bool migrated = false;
    bool newer_than_supported = false;  // file written by a newer build; caller should not overwrite
    bool ok() const { return error.empty(); }
};

struct LoadResult {
    Settings settings;  // always usable: defaults for anything invalid
    Diagnostics diag;
};

LoadResult load_from_string(const std::string& toml_text);
// A missing file is not an error: defaults are returned with a warning.
LoadResult load_from_file(const std::string& path);

std::string to_toml(const Settings& s);
// Writes via temp file + rename. Returns false and fills *err on failure.
bool save_to_file(const std::string& path, const Settings& s, std::string* err = nullptr);

// Result of mode resolution: what the renderer/presenter should use right now.
struct ResolvedGraphics {
    OperationMode mode = OperationMode::Docked;
    int output_width = 1920;   // presentation surface
    int output_height = 1080;
    int render_width = 1920;   // internal render target
    int render_height = 1080;
    GraphicsProfile profile;   // preset normalised: never Auto
};

const GraphicsProfile& profile_for(const Settings& s, OperationMode console_mode);
ResolvedGraphics resolve(const Settings& s, OperationMode console_mode);

// Enum <-> string, used by the file format and the overlay.
const char* to_string(ResolutionPreset);
const char* to_string(ShadowQuality);
const char* to_string(ControllerLayout);
const char* to_string(ProfileSelect);

}  // namespace ngb::settings
