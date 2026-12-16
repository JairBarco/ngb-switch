// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch settings library: schema, defaults, TOML load/save with validation and migration,
// per-mode (docked/handheld) profile resolution. Portable C++17, no Switch or game dependency.
// Design: docs/architecture/SETTINGS.md, docs/adr/0007-settings-architecture.md
#pragma once
#include <string>
#include <vector>

namespace ngb::settings {

constexpr int kConfigVersion = 4;

enum class OperationMode { Handheld, Docked };
enum class ProfileSelect { Auto, Handheld, Docked };  // Auto follows the console's operation mode
enum class ResolutionPreset { Auto, P480, P720, P1080, Scale };
enum class ShadowQuality { Off, Low, Medium, High };
enum class MsaaMode { Off = 0, X2 = 1, X4 = 2 };  // ADR 0002 section 4 "Anti-aliasing"; numeric values are menu choice indices
enum class ControllerLayout { XboxPosition, NintendoLabel };
// Frame-rate mode (ADR 0004). Fps60: one game tick per presented frame. TwoTick30: the game's own 2-tick mode, 30 fps at
// full game speed (the MVP); needs a build that can force it. Present30: shows every second frame while the game still
// runs 60 ticks per second, so it does NOT reduce CPU load (ADR 0004 rejects it as a performance mode); kept only as a
// display/battery preference. Numeric values are stable (the overlay menu uses them as choice indices).
enum class FpsMode { Fps60 = 0, Present30 = 1, TwoTick30 = 2 };

// Graphics options that may differ between docked and handheld.
struct GraphicsProfile {
    ResolutionPreset resolution_preset = ResolutionPreset::Auto;
    double resolution_scale = 2.0;  // only used by preset Scale: internal height = 480 * scale
    int anisotropic = 4;            // 1, 2, 4, 8, 16
    ShadowQuality shadow_quality = ShadowQuality::Medium;
    bool bloom = true;
    bool post_processing = true;
    bool widescreen = true;         // 16:9 projection; false keeps the original 4:3
    FpsMode fps_mode = FpsMode::Fps60;  // file key fps_mode: "60", "30_present", "30_2tick" (v2 had fps_cap 30/60)
    bool vsync = true;
    MsaaMode msaa = MsaaMode::Off;   // v4; applies by recompiling pipelines (hitch on change); bandwidth heavy, unmeasured
    bool lower_detail = true;        // v4; "lower detail under load": the game swaps shadow maps for blobs above ~94 % GPU load
    int fps_cap() const { return fps_mode == FpsMode::Fps60 ? 60 : 30; }  // presented frames per second
};

struct General {
    std::string language = "auto";  // "auto" or an ISO-style code the game supports
    ProfileSelect profile_select = ProfileSelect::Auto;
    bool performance_overlay = false;
    bool overlay_large_text = false;     // in-game menu: bigger text
    bool overlay_high_contrast = false;  // in-game menu: high-contrast colours
    // Buttons held together to open the in-game menu, canonical lower-case names joined by '+' (see chord_button_names).
    // Empty = the default, kDefaultOverlayChord. Validated on load: 2-4 distinct known names.
    std::string overlay_chord;
    bool hud = true;                     // v4: show the game's HUD (cosmetic)
};

constexpr const char* kDefaultOverlayChord = "minus+r";  // decision ADR2-Q7 (DECISIONS_LOG.md)
// Button names accepted in overlay_chord, in canonical order. The platform maps each to a pad bit
// (platform::overlay_chord_mask); tests/platform/test_input.cpp checks the two lists agree.
const std::vector<std::string>& chord_button_names();
// Parses "Minus + R" style text (case and spaces ignored) into canonical form ("minus+r"). False if a name is unknown,
// repeated, or the count is outside 2..4.
bool normalize_chord(const std::string& text, std::string* canonical);

struct Input {
    ControllerLayout layout = ControllerLayout::XboxPosition;
    double deadzone_left = 0.15;   // fraction of full deflection, 0..0.9
    double deadzone_right = 0.15;
    int rumble_strength = 100;     // 0..100, 0 disables rumble
    int camera_sensitivity = 100;  // v4: percent, 25..200
    bool invert_camera_y = false;  // v4
};

struct Audio {
    int master_volume = 100;       // v4: percent, 0..100; scales the audout sink gain (the console volume still applies)
};

struct Settings {
    General general;
    Input input;
    Audio audio;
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
// A missing file is not an error: defaults are returned with a warning. Before reading, leftovers of an interrupted save
// are recovered (see save_to_file); what was done is reported as a warning.
LoadResult load_from_file(const std::string& path);

std::string to_toml(const Settings& s);
// SD-safe save, the sequence of src/platform/atomic_save.hpp (never renames over an existing file, which the Switch SD
// devoptab does not guarantee): write <path>.tmp, flush + fsync, read back and compare; if <path> exists remove
// <path>.bak and rename <path> -> <path>.bak; rename <path>.tmp -> <path> (on failure the .bak is put back). One
// .bak is kept. Returns false and fills *err on failure.
bool save_to_file(const std::string& path, const Settings& s, std::string* err = nullptr);

namespace detail {
// File operations behind save_to_file / load_from_file. Tests swap them to simulate the Switch SD (no
// rename-over-existing) and power cuts. Each returns true on success.
struct FileOps {
    bool (*write_file)(const std::string& path, const std::string& data);  // create/truncate, flush, fsync
    bool (*rename_file)(const std::string& from, const std::string& to);
    bool (*remove_file)(const std::string& path);
};
FileOps& file_ops();
}  // namespace detail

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
const char* to_string(MsaaMode);  // "off", "2x", "4x"
const char* to_string(FpsMode);  // "60", "30_present", "30_2tick"

}  // namespace ngb::settings
