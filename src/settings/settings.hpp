// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch settings library: schema, defaults, TOML load/save with validation and migration,
// per-mode (docked/handheld) profile resolution. Portable C++17, no Switch or game dependency.
// Design: docs/architecture/SETTINGS.md, docs/adr/0007-settings-architecture.md
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::settings {

constexpr int kConfigVersion = 19;

enum class OperationMode { Handheld, Docked };
enum class ProfileSelect { Auto, Handheld, Docked };  // Auto follows the console's operation mode
enum class ResolutionPreset { Auto, P480, P720, P1080, Scale };
enum class ShadowQuality { Off, Low, Medium, High };
// v8: texture detail = a positive mip LOD bias on mipmapped textures (Standard 0, Reduced +0.5, Low +1.0 mip levels). Smaller mips
// mean fewer texels fetched (less texture bandwidth, fewer cache misses) for a softer image; never applied to textures without mips
// (HUD, fonts, render targets). File-only: no preset sets it. Numeric values are stable.
enum class TextureDetail { Standard = 0, Reduced = 1, Low = 2 };
float texture_lod_bias(TextureDetail d);
enum class MsaaMode { Off = 0, X2 = 1, X4 = 2 };  // ADR 0002 section 4 "Anti-aliasing"; numeric values are menu choice indices
// The Xbox XC_LANGUAGE set the game reads at boot (ExQueryNonVolatileSetting index 7; nxdk xboxkrnl.h, xboxdevwiki
// "EEPROM"). Values after Auto equal the Xbox ids (1 English .. 9 Portuguese). The disc may offer only some of them; the game
// falls back to its own default for the rest (docs/architecture/SETTINGS.md section 9).
// v18 (RC13): the GPU backend the game renders with (file key renderer). Vulkan (NXVK) ships as the default; deko3d is the
// native Switch backend (EXPERIMENTAL until it passes parity on a console). Read once at launch: a change needs a restart. A
// deko3d that fails to start, or crashes before the first game frame, puts this back to Vulkan (docs/architecture/SETTINGS.md).
enum class RendererBackend { Vulkan = 0, Deko3d = 1 };
enum class GameLanguage { Auto = 0, English, Japanese, German, French, Spanish, Italian, Korean, ChineseTrad, Portuguese };
// v7 (ADR2-Q6, founder 2026-12-16): the opt-in Overclock setting. Off is stock clocks and the default; Mild and Boosted are small
// steps defined in src/platform/overclock.cpp. Numeric values are the menu choice indices.
enum class OverclockProfile { Off = 0, Mild = 1, Boosted = 2, High = 3 };   // High added by OC-3 (2026-12-19), marked "high" in the menu
enum class ControllerLayout { XboxPosition, NintendoLabel };  // legacy key `layout`, kept in step with ControllerPreset (v6)
// v6 (ADR 0029): the player-facing controls layouts. Numeric values are the menu choice indices.
//   Switch  : Nintendo labels, Switch A/B/X/Y act as the same-named Xbox buttons.
//   Xbox    : the original Xbox positions (default; SETTINGS-Q1): Switch B = Xbox A at the bottom ...
//   Classic : Xbox positions with the triggers on L/R and Black/White on ZL/ZR (finger positions of the original pad).
//   Custom  : the per-button table [controls].
enum class ControllerPreset { Switch = 0, Xbox = 1, Classic = 2, Custom = 3 };
// The twelve remappable Xbox inputs and the twelve Switch buttons that can drive them. A map assigns one Switch button to
// each Xbox input and is always a permutation, so no input is lost and no button is used twice. The D-pad is not remappable.
constexpr int kControlCount = 12;
enum class XboxInput : int { A, B, X, Y, Black, White, Start, Back, LT, RT, LThumb, RThumb };
enum class SwitchButton : int { A, B, X, Y, L, R, ZL, ZR, Plus, Minus, LStick, RStick };
struct ControlMap {
    std::array<SwitchButton, kControlCount> src;  // src[XboxInput] = the Switch button that drives it
    ControlMap();                                 // the Xbox preset
    SwitchButton& operator[](XboxInput i) { return src[static_cast<std::size_t>(i)]; }
    SwitchButton operator[](XboxInput i) const { return src[static_cast<std::size_t>(i)]; }
    bool operator==(const ControlMap& o) const { return src == o.src; }
    bool operator!=(const ControlMap& o) const { return src != o.src; }
};
ControlMap preset_map(ControllerPreset p);  // Custom returns the Xbox map
// True when the map is a permutation. On false *why names the first problem ("Xbox A and Xbox B both use Switch A").
bool control_map_valid(const ControlMap& m, std::string* why = nullptr);
// Gives Xbox input `in` the Switch button `b`; the input that had `b` takes the button `in` had (a swap), so the map stays valid.
void assign_control(ControlMap& m, XboxInput in, SwitchButton b);
// Text diagram (three lines, each "Switch=Xbox" pairs): faces, shoulders and triggers, system and sticks.
// Example, Xbox preset: "X=Y Y=X A=B B=A" / "L=Black R=White ZL=LT ZR=RT" / "+=Start -=Back LS=L3 RS=R3".
std::array<std::string, 3> control_diagram(const ControlMap& m);
// The same, as the names used in the file.
const char* to_string(ControllerPreset);
const char* to_string(XboxInput);
const char* to_string(SwitchButton);

// Quality presets (ADR 0029): a bundle of existing per-profile graphics keys. Not stored; the preset shown is detected from
// the values ("Custom" when they match no bundle). Numeric values are the menu choice indices.
enum class QualityPreset { Performance = 0, Balanced = 1, Quality = 2, Enhanced = 3, Custom = 4 };
constexpr int kQualityPresetCount = 5;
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
    TextureDetail texture_detail = TextureDetail::Standard;   // v8: LOD bias on mipmapped textures (renderer sampler)
    bool lower_detail = true;        // v4; "lower detail under load": the game swaps shadow maps for blobs above ~94 % GPU load
    // v13: FSR1 upscaler (AMD FidelityFX EASU + RCAS) from the render size to the screen. Opt-in, and used only while the
    // profile matches the Performance preset (gfx::fsr_active); not part of any preset bundle.
    bool upscaling = false;
    // v14: FSR1 on movie frames only (pgraph::GpuFrame::movie), on every preset, when the frame is scaled up to the
    // screen (gfx::movie_fsr_active). On by default; not part of any preset bundle.
    bool movie_upscaling = true;
    // v16: "Stable 30" (gfx::Stable30Controller): while frames miss the 30 fps slot the renderer steps its quality down
    // (scale floor, MSAA, shadow filter, sub-native + FSR1, filtering) and back up with headroom. Opt-in; not part of any
    // preset bundle. NGB_STABLE30=0/1 forces it.
    bool stable30 = false;
    // v17: "Even 30 pacing" (present::PresentScheduler, docs/perf/FRAME_PACING.md): one scheduler decides at every display
    // vsync whether to present and with which frame; while the game itself runs at 30 each frame is shown for exactly two
    // vsyncs. Opt-in and EXPERIMENTAL (never proven on a console); not part of any preset bundle. NGB_PRESENT_SCHED=0/1
    // forces it.
    bool even30 = false;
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
    bool frame_time_hud = false;         // v6: compact frame-time readout (graph, average, over-budget warning); never changes settings
    // v5: language the game itself runs in (file key game_language). Auto follows the Switch system language. Needs a
    // restart: the game reads XC_LANGUAGE once at boot. `language` above is only the overlay's own text language.
    GameLanguage game_language = GameLanguage::Auto;
    // v18: the renderer backend (file key renderer); NGB_GFX_BACKEND in ngb-env.txt overrides it. Needs a restart.
    RendererBackend renderer = RendererBackend::Vulkan;
    // v9 (rc4): the boot shows a plain black screen. show_boot_details draws the full boot screen (steps, bar, elapsed) from
    // the start; boot_text_after_s is how long to wait for the first game frame before a one-line "Loading game data" shows.
    bool show_boot_details = false;
    int boot_text_after_s = 8;           // 1..120
    // v10 (rc4 boot time): skip_intro presses Start twice for you during the game's notice screens and intro movie (the
    // two presses a player would make), so the title comes in about 13 s instead of about 58 s. Off by default; it only
    // sends controller input, nothing in the game is patched (docs/perf/BOOT_TIME.md, OPEN_QUESTIONS BOOT-SKIP).
    bool skip_intro = false;
    // v11 (rc5): the console self-profiler (docs/perf/PROFILER.md). Not in the menu: a settings.toml key (or a file named
    // `profile` next to the NRO). It samples the guest thread and writes PROF/HOT/WORST lines to logs/diag-NNN.txt.
    bool profile = false;
    int profile_hz = 500;                // 20..2000
};

constexpr const char* kDefaultOverlayChord = "minus+r";  // decision ADR2-Q7 (DECISIONS_LOG.md)
// Button names accepted in overlay_chord, in canonical order. The platform maps each to a pad bit
// (platform::overlay_chord_mask); tests/platform/test_input.cpp checks the two lists agree.
const std::vector<std::string>& chord_button_names();
// Parses "Minus + R" style text (case and spaces ignored) into canonical form ("minus+r"). False if a name is unknown,
// repeated, or the count is outside 2..4.
bool normalize_chord(const std::string& text, std::string* canonical);

struct Input {
    ControllerLayout layout = ControllerLayout::XboxPosition;  // legacy: derived from layout_preset on load and save
    ControllerPreset layout_preset = ControllerPreset::Xbox;   // v6
    ControlMap custom;                                         // v6: [controls], used when layout_preset is Custom
    double deadzone_left = 0.15;   // fraction of full deflection, 0..0.9
    double deadzone_right = 0.15;
    int rumble_strength = 100;     // 0..100, 0 disables rumble
    int camera_sensitivity = 100;  // v4: percent, 25..200
    bool invert_camera_y = false;  // v4
};

// The control map in force for an [input] section.
ControlMap effective_control_map(const Input& in);
// Presets and detection. `docked` picks the profile family (the bundles differ: handheld 720p panel vs 1080p TV).
// `two_tick` tells whether this build can force the game's 2-tick mode: without it Performance uses the present-only 30 cap
// (no CPU saving, ADR 0004) and detection accepts either.
void apply_quality_preset(GraphicsProfile& p, QualityPreset q, bool docked, bool two_tick);
QualityPreset detect_quality_preset(const GraphicsProfile& p, bool docked, bool two_tick);
const char* to_string(QualityPreset);
// What the file/menu call each preset, plus the experimental flag the menu and docs repeat.
inline bool quality_is_experimental(QualityPreset q) { return q == QualityPreset::Enhanced; }

struct Audio {
    int master_volume = 100;       // v4: percent, 0..100; scales the audout sink gain (the console volume still applies)
    bool room_reverb = false;      // v12: the I3DL2 room reverb on the 3D sounds (ADR 0047); NGB_APU_REVERB overrides
};

// What the file remembers about the overclock choice. Only a profile the user chose AND ticked `remember` for is stored; the
// Session applies it after the title is up at the next launch (OC-1, founder 2026-12-17). `profile` is written only when
// `remember` is true; without `remember` it is always Off.
struct Overclock {
    bool remember = false;
    OverclockProfile profile = OverclockProfile::Off;
};

// v19 (RC13 Cheats tab): only the player's preferences. The master switch is never stored: it is off at every launch. The
// patch table itself lives in a user-local cheats.toml (settings/cheats.hpp), never in this file or in the repository.
struct Cheats {
    bool block_saves = true;   // while a cheat has been active this session, the game's save writes are refused
    std::string rows;          // ids of the rows the player switched on, comma-separated (applied when the master switch goes on)
};

struct Settings {
    General general;
    Cheats cheats;
    Overclock overclock;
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
// RC13 Renderer row: puts general.renderer back to Vulkan in the file (everything else as it is; the previous file stays as
// <path>.bak). For a deko3d that failed to start or never reached the first game frame. True when the file now says Vulkan
// (also when it already did or does not exist); false with `err` when it cannot be read as settings or written.
bool fall_back_to_vulkan(const std::string& path, std::string* err = nullptr);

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
const char* to_string(TextureDetail);   // "standard", "reduced", "low"
const char* to_string(ControllerLayout);
const char* to_string(ProfileSelect);
const char* to_string(RendererBackend);  // "vulkan", "deko3d"
const char* to_string(GameLanguage);  // "auto", "english", ..., "chinese_trad", "portuguese"
const char* to_string(MsaaMode);  // "off", "2x", "4x"
const char* to_string(OverclockProfile);  // "off", "mild", "boosted"
const char* to_string(FpsMode);  // "60", "30_present", "30_2tick"


// Game language resolution (Auto -> nearest Xbox language).
// libnx SetLanguage values (switch/services/set.h): 0 Ja, 1 EnUS, 2 Fr, 3 De, 4 It, 5 Es, 6 Zhcn, 7 Ko, 8 Nl, 9 Pt, 10 Ru,
// 11 Zhtw, 12 EnGB, 13 FrCA, 14 Es419, 15 Zhhans, 16 Zhhant, 17 PtBR. Languages the Xbox lacks (Nl, Ru) map to English; all
// Chinese variants map to Traditional (the only Chinese Xbox language). Negative or unknown: English.
GameLanguage game_language_from_switch(int libnx_set_language);
// "ja_JP.UTF-8", "zh-TW", "pt_BR", "de" ...: only the language part (and zh region) is used. Null, "C", "POSIX", unknown: English.
GameLanguage game_language_from_locale(const char* locale);
// Host fallback: LC_ALL, LC_MESSAGES, LANG (first non-empty) through game_language_from_locale.
GameLanguage host_game_language();
// Concrete language (never Auto). switch_language < 0 means "not on a Switch / unknown": the host locale is used.
GameLanguage resolve_game_language(const General& g, int switch_language, const char* locale = nullptr);
// The XC_LANGUAGE value for KernelConfig::language (1..9).
uint32_t xbox_language_id(const General& g, int switch_language, const char* locale = nullptr);

// The XC_VIDEO value the game reads at boot (ExQueryNonVolatileSetting index 8; nxdk xboxkrnl.h, xboxdevwiki "EEPROM"):
// 0x10000 = widescreen (16:9 anamorphic), 0 = 4:3. `widescreen` of the profile in use at launch sets it; the game reads it
// once, so a later change of the key applies after a restart (docs/architecture/SETTINGS.md section 11). Only the widescreen
// bit is set: the 480p/720p/1080i bits are left alone, the output size is the port's own business.
constexpr uint32_t kXcVideoWidescreen = 0x10000u;
inline uint32_t xbox_video_flags(const GraphicsProfile& p) { return p.widescreen ? kXcVideoWidescreen : 0u; }

}  // namespace ngb::settings
