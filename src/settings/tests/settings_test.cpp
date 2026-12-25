// SPDX-License-Identifier: GPL-3.0-or-later
// Host unit tests. Synthetic inputs only. No test framework dependency.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

#include "../settings.hpp"

using namespace ngb::settings;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define TEST(name) static void name(); struct R_##name { R_##name() { tests().push_back({#name, name}); } } r_##name; static void name()

struct T { const char* n; void (*f)(); };
static std::vector<T>& tests() { static std::vector<T> v; return v; }

static bool has_warning(const Diagnostics& d, const std::string& sub) {
    for (auto& w : d.warnings) if (w.find(sub) != std::string::npos) return true;
    return false;
}

TEST(defaults_are_valid_and_differ_per_mode) {
    Settings s;
    CHECK(s.docked.fps_mode == FpsMode::Fps60 && s.handheld.fps_mode == FpsMode::Fps60);
    CHECK(s.docked.shadow_quality == ShadowQuality::Medium);
    CHECK(s.handheld.shadow_quality == ShadowQuality::Low);
    CHECK(s.input.layout == ControllerLayout::XboxPosition);
    CHECK(s.general.language == "auto");
}

TEST(roundtrip_defaults) {
    Settings s;
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.ok());
    CHECK(r.diag.warnings.empty());
    CHECK(!r.diag.migrated);
    CHECK(to_toml(r.settings) == to_toml(s));
}

TEST(roundtrip_modified) {
    Settings s;
    s.docked.resolution_preset = ResolutionPreset::Scale;
    s.docked.resolution_scale = 3.25;
    s.docked.anisotropic = 16;
    s.handheld.fps_mode = FpsMode::TwoTick30;
    s.handheld.widescreen = false;
    s.input.layout_preset = ControllerPreset::Switch;
    s.input.deadzone_left = 0.25;
    s.input.rumble_strength = 40;
    s.general.language = "ja";
    s.general.profile_select = ProfileSelect::Docked;
    s.general.performance_overlay = true;
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.warnings.empty());
    CHECK(r.settings.docked.resolution_preset == ResolutionPreset::Scale);
    CHECK(r.settings.docked.resolution_scale == 3.25);
    CHECK(r.settings.docked.anisotropic == 16);
    CHECK(r.settings.handheld.fps_mode == FpsMode::TwoTick30 && r.settings.handheld.fps_cap() == 30);
    CHECK(!r.settings.handheld.widescreen);
    CHECK(r.settings.input.layout == ControllerLayout::NintendoLabel);
    CHECK(r.settings.input.deadzone_left == 0.25);
    CHECK(r.settings.input.rumble_strength == 40);
    CHECK(r.settings.general.language == "ja");
    CHECK(r.settings.general.profile_select == ProfileSelect::Docked);
    CHECK(r.settings.general.performance_overlay);
}

TEST(output_has_comments_and_version) {
    std::string t = to_toml(Settings());
    CHECK(t.find("config_version = 19") != std::string::npos);
    CHECK(t.find("# anisotropic") != std::string::npos);
    CHECK(t.find("[docked]") != std::string::npos && t.find("[handheld]") != std::string::npos);
}

TEST(invalid_values_fall_back_with_warnings) {
    const char* txt =
        "config_version = 2\n"
        "[docked]\n"
        "anisotropic = 3\n"           // not allowed -> default (4)
        "fps_cap = 45\n"              // not allowed -> default (60)
        "resolution_scale = 99.0\n"   // clamp to 4.5
        "shadow_quality = \"ultra\"\n"// unknown -> default
        "bloom = \"yes\"\n"           // wrong type -> default
        "[input]\n"
        "deadzone_left = 2.0\n"       // clamp 0.9
        "rumble_strength = -5\n"      // clamp 0
        "[handheld]\n"
        "vsync = false\n";
    LoadResult r = load_from_string(txt);
    CHECK(r.diag.ok());
    CHECK(r.settings.docked.anisotropic == 4);
    CHECK(r.settings.docked.fps_cap() == 60);
    CHECK(r.settings.docked.resolution_scale == 4.5);
    CHECK(r.settings.docked.shadow_quality == ShadowQuality::Medium);
    CHECK(r.settings.docked.bloom == true);
    CHECK(r.settings.input.deadzone_left == 0.9);
    CHECK(r.settings.input.rumble_strength == 0);
    CHECK(r.settings.handheld.vsync == false);
    CHECK(r.diag.warnings.size() == 7);
    CHECK(has_warning(r.diag, "anisotropic"));
}

TEST(unknown_keys_and_tables_warn) {
    LoadResult r = load_from_string("config_version = 2\nmystery = 1\n[general]\nlanguage = \"fr\"\nfoo = 2\n[extra]\nx = 1\n");
    CHECK(r.diag.ok());
    CHECK(r.settings.general.language == "fr");
    CHECK(has_warning(r.diag, "unknown key 'mystery'"));
    CHECK(has_warning(r.diag, "unknown key 'foo'"));
    CHECK(has_warning(r.diag, "unknown table [extra]"));
}

TEST(syntax_error_gives_defaults_and_error) {
    LoadResult r = load_from_string("config_version = 2\n[docked\nbloom = false\n");
    CHECK(!r.diag.ok());
    CHECK(r.diag.error.find("line 2") == 0);
    CHECK(to_toml(r.settings) == to_toml(Settings()));
    CHECK(!load_from_string("a = [1,2]\n").diag.ok());
    CHECK(!load_from_string("a = 1\na = 2\n").diag.ok());
    CHECK(!load_from_string("[x]\n[x]\n").diag.ok());
    CHECK(!load_from_string("s = \"abc\n").diag.ok());
}

TEST(parser_handles_comments_strings_numbers) {
    LoadResult r = load_from_string(
        "\xEF\xBB\xBF# comment\nconfig_version = 2 # trailing\n[general]\nlanguage = 'de' # lit\n"
        "[input]\ndeadzone_right = 1_0e-1\nrumble_strength = 7 # ok\n[docked]\nresolution_scale = 2\n");
    CHECK(r.diag.ok());
    CHECK(r.diag.warnings.size() == 1);  // only the deliberate deadzone clamp
    CHECK(r.settings.general.language == "de");
    CHECK(r.settings.input.deadzone_right == 0.9);  // 1_0e-1 = 1.0, clamped to 0.9 (warning expected)
    CHECK(r.settings.input.rumble_strength == 7);
    CHECK(r.settings.docked.resolution_scale == 2.0);  // integer accepted for a float field
}

TEST(missing_version_warns_but_loads) {
    LoadResult r = load_from_string("[handheld]\nfps_cap = 30\n");
    CHECK(r.diag.ok());
    CHECK(r.settings.handheld.fps_cap() == 30);
    CHECK(has_warning(r.diag, "config_version missing"));
}

TEST(migrate_v1_to_v2) {
    const char* v1 =
        "config_version = 1\n"
        "[general]\nlanguage = \"es\"\n"
        "[graphics]\ninternal_resolution = 1080\naniso = 8\nshadows = 3\nbloom = false\nfps_limit = 30\nvsync = false\n";
    LoadResult r = load_from_string(v1);
    CHECK(r.diag.ok());
    CHECK(r.diag.migrated);
    CHECK(r.diag.file_version == 1);
    for (const GraphicsProfile* p : {&r.settings.docked, &r.settings.handheld}) {
        CHECK(p->resolution_preset == ResolutionPreset::P1080);
        CHECK(p->anisotropic == 8);
        CHECK(p->shadow_quality == ShadowQuality::High);
        CHECK(!p->bloom);
        CHECK(p->fps_cap() == 30);
        CHECK(!p->vsync);
    }
    CHECK(r.settings.general.language == "es");
    CHECK(!has_warning(r.diag, "unknown table"));
    // Saving after migration writes the current version, and that reloads cleanly.
    LoadResult again = load_from_string(to_toml(r.settings));
    CHECK(again.diag.warnings.empty() && !again.diag.migrated && again.diag.file_version == kConfigVersion);
}

TEST(newer_version_flagged_and_known_keys_read) {
    LoadResult r = load_from_string("config_version = 99\n[docked]\nfps_cap = 30\nnew_option = 1\n");
    CHECK(r.diag.ok());
    CHECK(r.diag.newer_than_supported);
    CHECK(!r.diag.migrated);
    CHECK(r.settings.docked.fps_cap() == 30);
}

TEST(huge_config_version_is_newer_not_wrapped) {
    // 2^31 and 2^32+1 used to narrow to INT_MIN / 1; INT_MIN indexed the migration table out of bounds.
    for (const char* v : {"2147483648", "4294967297", "9223372036854775807"}) {
        LoadResult r = load_from_string(std::string("config_version = ") + v + "\n[docked]\nfps_cap = 30\n");
        CHECK(r.diag.ok());
        CHECK(r.diag.newer_than_supported);
        CHECK(!r.diag.migrated);
        CHECK(r.settings.docked.fps_cap() == 30);
    }
}

TEST(profile_resolution_auto) {
    Settings s;  // preset auto in both
    ResolvedGraphics d = resolve(s, OperationMode::Docked);
    CHECK(d.output_width == 1920 && d.output_height == 1080);
    CHECK(d.render_height == 1080 && d.render_width == 1920);
    CHECK(d.profile.resolution_preset == ResolutionPreset::P1080);
    ResolvedGraphics h = resolve(s, OperationMode::Handheld);
    CHECK(h.output_width == 1280 && h.output_height == 720);
    CHECK(h.render_height == 720 && h.render_width == 1280);
    CHECK(h.profile.shadow_quality == ShadowQuality::Low);  // per-mode profile
}

TEST(profile_resolution_variants) {
    Settings s;
    s.handheld.resolution_preset = ResolutionPreset::P480;
    ResolvedGraphics a = resolve(s, OperationMode::Handheld);
    CHECK(a.render_height == 480 && a.render_width == 854);  // 16:9, rounded to even
    s.handheld.widescreen = false;
    ResolvedGraphics b = resolve(s, OperationMode::Handheld);
    CHECK(b.render_width == 640 && b.render_height == 480);  // original 4:3
    s.docked.resolution_preset = ResolutionPreset::Scale;
    s.docked.resolution_scale = 3.0;
    ResolvedGraphics c = resolve(s, OperationMode::Docked);
    CHECK(c.render_height == 1440 && c.render_width == 2560);
    s.docked.resolution_scale = 4.5;
    CHECK(resolve(s, OperationMode::Docked).render_height == 2160);
}

TEST(forced_profile_select) {
    Settings s;
    s.general.profile_select = ProfileSelect::Docked;
    ResolvedGraphics h = resolve(s, OperationMode::Handheld);
    CHECK(h.mode == OperationMode::Handheld);
    CHECK(h.output_height == 720);          // surface follows hardware
    CHECK(h.render_height == 1080);         // docked profile's auto
    s.general.profile_select = ProfileSelect::Handheld;
    CHECK(resolve(s, OperationMode::Docked).render_height == 720);
}

TEST(file_save_load_atomic) {
    std::string path = std::string(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp") + "/ngb_settings_test_" + std::to_string(getpid()) + ".toml";
    Settings s;
    s.docked.anisotropic = 8;
    std::string err;
    CHECK(save_to_file(path, s, &err));
    CHECK(access((path + ".tmp").c_str(), F_OK) != 0);  // temp file gone
    LoadResult r = load_from_file(path);
    CHECK(r.diag.warnings.empty() && r.settings.docked.anisotropic == 8);
    std::remove(path.c_str());
    LoadResult missing = load_from_file(path);
    CHECK(missing.diag.ok() && !missing.diag.warnings.empty());  // defaults + warning, not an error
    CHECK(!save_to_file("/nonexistent_dir_ngb/x.toml", s, &err) && !err.empty());
}

// ---- SD-safe save: Switch semantics (no rename over an existing file) and power cuts -------------------------

namespace sim {
int ops_left = -1;  // mutating calls before the power cut; -1 = never
bool cut() {
    if (ops_left == 0) return true;
    if (ops_left > 0) --ops_left;
    return false;
}
bool exists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }
bool write_file(const std::string& p, const std::string& d) {
    if (cut()) {  // the cut lands in the middle of this write: half the bytes reach the card
        if (FILE* f = std::fopen(p.c_str(), "wb")) { std::fwrite(d.data(), 1, d.size() / 2, f); std::fclose(f); }
        ops_left = 0;
        return false;
    }
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(d.data(), 1, d.size(), f) == d.size();
    return std::fclose(f) == 0 && ok;
}
bool rename_file(const std::string& a, const std::string& b) {
    if (cut() || exists(b)) return false;  // Switch SD devoptab: rename over an existing file is not guaranteed
    return std::rename(a.c_str(), b.c_str()) == 0;
}
bool remove_file(const std::string& p) { return !cut() && std::remove(p.c_str()) == 0; }
struct Install {
    detail::FileOps saved = detail::file_ops();
    Install() { detail::file_ops() = {write_file, rename_file, remove_file}; ops_left = -1; }
    ~Install() { detail::file_ops() = saved; ops_left = -1; }
};
}  // namespace sim

static std::string temp_path(const char* tag) {
    return std::string(getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp") + "/ngb_settings_" + tag + "_" +
           std::to_string(getpid()) + ".toml";
}
static void cleanup(const std::string& p) {
    for (const char* s : {"", ".tmp", ".bak"}) std::remove((p + s).c_str());
}

TEST(save_never_relies_on_rename_over_existing) {
    sim::Install fs;
    const std::string p = temp_path("sd");
    cleanup(p);
    Settings s;
    std::string err;
    for (int aniso : {2, 8, 16}) {  // the second and third saves used to fail on the Switch SD (review F6)
        s.docked.anisotropic = aniso;
        CHECK(save_to_file(p, s, &err));
        CHECK(load_from_file(p).settings.docked.anisotropic == aniso);
    }
    CHECK(!sim::exists(p + ".tmp") && sim::exists(p + ".bak"));  // one rolling backup
    cleanup(p);
}

TEST(power_cut_at_every_step_of_a_save_leaves_old_or_new) {
    sim::Install fs;
    const std::string p = temp_path("cut");
    bool saw_old = false, saw_new = false, completed = false;
    for (int k = 0; k < 10 && !completed; ++k) {
        cleanup(p);
        Settings old_s, new_s;
        old_s.docked.anisotropic = 2;
        new_s.docked.anisotropic = 16;
        std::string err;
        CHECK(save_to_file(p, old_s, &err));  // a previous save with its own backup cycle
        CHECK(save_to_file(p, old_s, &err));
        sim::ops_left = k;
        completed = save_to_file(p, new_s, &err) && sim::ops_left != 0;
        sim::ops_left = -1;  // power back; the next boot loads
        LoadResult r = load_from_file(p);
        CHECK(r.diag.ok());
        const int a = r.settings.docked.anisotropic;
        CHECK(a == 2 || a == 16);
        saw_old |= a == 2;
        saw_new |= a == 16;
        CHECK(!sim::exists(p + ".tmp"));
    }
    CHECK(completed && saw_old && saw_new);
    cleanup(p);
}

TEST(load_recovers_interrupted_save_states) {
    const std::string p = temp_path("rec");
    auto put = [](const std::string& f, const Settings& s) { std::ofstream(f, std::ios::binary) << to_toml(s); };
    Settings a, b;
    a.docked.anisotropic = 2;
    b.docked.anisotropic = 16;
    // Cut between "path -> bak" and "tmp -> path": the verified tmp is the newest version.
    cleanup(p);
    put(p + ".bak", a);
    put(p + ".tmp", b);
    LoadResult r = load_from_file(p);
    CHECK(r.settings.docked.anisotropic == 16 && has_warning(r.diag, "interrupted save completed"));
    CHECK(sim::exists(p) && !sim::exists(p + ".tmp"));
    // Only the backup survived.
    cleanup(p);
    put(p + ".bak", a);
    r = load_from_file(p);
    CHECK(r.settings.docked.anisotropic == 2 && has_warning(r.diag, "restored"));
    // Committed file plus a half-written tmp from a later cut: the file wins, the tmp goes.
    std::ofstream(p + ".tmp", std::ios::binary) << "[docked";
    r = load_from_file(p);
    CHECK(r.diag.ok() && r.settings.docked.anisotropic == 2 && !sim::exists(p + ".tmp"));
    // A first save that never committed: defaults, the tmp is removed.
    cleanup(p);
    std::ofstream(p + ".tmp", std::ios::binary) << "config_vers";
    r = load_from_file(p);
    CHECK(r.diag.ok() && r.settings.docked.anisotropic == Settings().docked.anisotropic && !sim::exists(p + ".tmp"));
    cleanup(p);
}

// ---- schema v3: fps_mode, overlay readability flags, overlay chord -------------------------------------------

TEST(v3_defaults) {
    Settings s;
    CHECK(kConfigVersion == 19);
    CHECK(!s.general.overlay_large_text && !s.general.overlay_high_contrast);
    CHECK(s.general.overlay_chord.empty());
    CHECK(std::string(kDefaultOverlayChord) == "minus+r");
    const std::string t = to_toml(s);
    CHECK(t.find("fps_mode = \"60\"") != std::string::npos);
    CHECK(t.find("fps_cap") == std::string::npos);
    CHECK(t.find("does NOT reduce CPU") != std::string::npos);  // the present cap is never sold as a CPU saving
    CHECK(t.find("# overlay_chord = \"minus+r\"") != std::string::npos);  // optional key: commented out by default
}

TEST(v3_roundtrip_new_keys) {
    Settings s;
    s.docked.fps_mode = FpsMode::Present30;
    s.handheld.fps_mode = FpsMode::TwoTick30;
    s.general.overlay_large_text = true;
    s.general.overlay_high_contrast = true;
    s.general.overlay_chord = "l+r+right";
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.ok() && r.diag.warnings.empty());
    CHECK(r.settings.docked.fps_mode == FpsMode::Present30);
    CHECK(r.settings.handheld.fps_mode == FpsMode::TwoTick30);
    CHECK(r.settings.general.overlay_large_text && r.settings.general.overlay_high_contrast);
    CHECK(r.settings.general.overlay_chord == "l+r+right");
    CHECK(to_toml(r.settings) == to_toml(s));
}

TEST(v3_fps_mode_validation) {
    LoadResult r = load_from_string(
        "config_version = 3\n[docked]\nfps_mode = \"45\"\n[handheld]\nfps_mode = 30\n");
    CHECK(r.diag.ok());
    CHECK(r.settings.docked.fps_mode == FpsMode::Fps60);    // unknown choice -> default
    CHECK(r.settings.handheld.fps_mode == FpsMode::Fps60);  // wrong type -> default
    CHECK(r.diag.warnings.size() == 2);
    // A v3 file that carries both keys: fps_mode wins, fps_cap is reported.
    LoadResult both = load_from_string("config_version = 3\n[docked]\nfps_mode = \"30_2tick\"\nfps_cap = 60\n");
    CHECK(both.settings.docked.fps_mode == FpsMode::TwoTick30);
    CHECK(has_warning(both.diag, "replaced by fps_mode"));
}

TEST(v4_keys_roundtrip_validation_and_migration) {
    Settings s;
    CHECK(s.docked.msaa == MsaaMode::Off && s.handheld.lower_detail && s.general.hud);
    CHECK(s.input.camera_sensitivity == 100 && !s.input.invert_camera_y && s.audio.master_volume == 100);
    s.docked.msaa = MsaaMode::X4;
    s.handheld.msaa = MsaaMode::X2;
    s.handheld.lower_detail = false;
    s.general.hud = false;
    s.input.camera_sensitivity = 150;
    s.input.invert_camera_y = true;
    s.audio.master_volume = 35;
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.ok() && r.diag.warnings.empty());
    CHECK(r.settings.docked.msaa == MsaaMode::X4 && r.settings.handheld.msaa == MsaaMode::X2);
    CHECK(!r.settings.handheld.lower_detail && r.settings.docked.lower_detail && !r.settings.general.hud);
    CHECK(r.settings.input.camera_sensitivity == 150 && r.settings.input.invert_camera_y);
    CHECK(r.settings.audio.master_volume == 35);
    CHECK(!Settings().audio.room_reverb);  // v12 (ADR 0047): off by default, kept when set
    s.audio.room_reverb = true;
    CHECK(load_from_string(to_toml(s)).settings.audio.room_reverb);
    CHECK(!Settings().docked.upscaling && !Settings().handheld.upscaling);  // v13: FSR1 off by default, kept per profile
    s.handheld.upscaling = true;
    {
        const Settings u = load_from_string(to_toml(s)).settings;
        CHECK(u.handheld.upscaling && !u.docked.upscaling);
    }
    // Not part of any preset bundle: applying a preset keeps it, and it never turns a preset into Custom.
    for (int q = 0; q < kQualityPresetCount - 1; ++q) {
        GraphicsProfile g;
        apply_quality_preset(g, static_cast<QualityPreset>(q), false, false);
        g.upscaling = true;
        CHECK(detect_quality_preset(g, false, false) == static_cast<QualityPreset>(q));
        apply_quality_preset(g, QualityPreset::Balanced, false, false);
        CHECK(g.upscaling);
    }
    // v14: FSR1 on movies on by default, kept per profile, and an older file (no key) reads as on.
    CHECK(Settings().docked.movie_upscaling && Settings().handheld.movie_upscaling);
    s.docked.movie_upscaling = false;
    {
        const Settings u = load_from_string(to_toml(s)).settings;
        CHECK(!u.docked.movie_upscaling && u.handheld.movie_upscaling);
        CHECK(load_from_string("config_version = 13\n[docked]\nupscaling = false\n").settings.docked.movie_upscaling);
    }
    for (int q = 0; q < kQualityPresetCount - 1; ++q) {
        GraphicsProfile g;
        apply_quality_preset(g, static_cast<QualityPreset>(q), true, false);
        g.movie_upscaling = false;
        CHECK(detect_quality_preset(g, true, false) == static_cast<QualityPreset>(q));
        apply_quality_preset(g, QualityPreset::Quality, true, false);
        CHECK(!g.movie_upscaling);
    }
    // v16: Stable 30 off by default, kept per profile, an older file (no key) reads as off and is upgraded; no preset
    // bundle sets it and it does not change which preset a profile is.
    CHECK(!Settings().docked.stable30 && !Settings().handheld.stable30);
    {
        Settings v;
        v.handheld.stable30 = true;
        const LoadResult u = load_from_string(to_toml(v));
        CHECK(u.settings.handheld.stable30 && !u.settings.docked.stable30);
        CHECK(to_toml(v).find("stable30 = true") != std::string::npos);
        const LoadResult old = load_from_string("config_version = 15\n[handheld]\nmovie_upscaling = false\n");
        CHECK(!old.settings.handheld.stable30 && !old.settings.handheld.movie_upscaling);
        for (int q = 0; q < kQualityPresetCount - 1; ++q) {
            GraphicsProfile g;
            apply_quality_preset(g, static_cast<QualityPreset>(q), false, false);
            g.stable30 = true;
            CHECK(detect_quality_preset(g, false, false) == static_cast<QualityPreset>(q));
            apply_quality_preset(g, QualityPreset::Balanced, false, false);
            CHECK(g.stable30);
        }
    }
    // v15 per-preset texture filtering: Performance off, Balanced 4x, Quality 8x, Enhanced 16x in both modes; Balanced is
    // still the defaults.
    {
        const int want[4] = {1, 4, 8, 16};
        for (const bool docked : {false, true})
            for (int q = 0; q < kQualityPresetCount - 1; ++q) {
                GraphicsProfile g;
                apply_quality_preset(g, static_cast<QualityPreset>(q), docked, false);
                CHECK(g.anisotropic == want[q]);
            }
        CHECK(Settings().handheld.anisotropic == 4 && Settings().docked.anisotropic == 4);
        CHECK(detect_quality_preset(Settings().handheld, false, false) == QualityPreset::Balanced);
    }
    // A v14 file with the stock Balanced handheld profile (anisotropic 2) loads as Balanced 4x; a Custom 2x profile
    // (shadows off) and a v15 file keep their 2x.
    // v17: Even 30 pacing off by default, kept per profile, an older file (no key) reads as off and is upgraded; no
    // preset bundle sets it and it does not change which preset a profile is.
    CHECK(!Settings().docked.even30 && !Settings().handheld.even30);
    {
        Settings v;
        v.docked.even30 = true;
        const LoadResult u = load_from_string(to_toml(v));
        CHECK(u.settings.docked.even30 && !u.settings.handheld.even30);
        CHECK(to_toml(v).find("even30 = true") != std::string::npos);
        const LoadResult old = load_from_string("config_version = 16\n[handheld]\nstable30 = true\n");
        CHECK(!old.settings.handheld.even30 && old.settings.handheld.stable30);
        CHECK(to_toml(old.settings).find("config_version = 19") != std::string::npos);
        for (int q = 0; q < kQualityPresetCount - 1; ++q) {
            GraphicsProfile g;
            apply_quality_preset(g, static_cast<QualityPreset>(q), false, false);
            g.even30 = true;
            CHECK(detect_quality_preset(g, false, false) == static_cast<QualityPreset>(q));
            apply_quality_preset(g, QualityPreset::Balanced, false, false);
            CHECK(g.even30);
        }
    }
    {
        Settings v14;
        v14.handheld.anisotropic = 2;
        std::string t = to_toml(v14);
        const std::string verline = "config_version = 19";   // the version to_toml writes
        t.replace(t.find(verline), verline.size(), "config_version = 14");
        LoadResult r = load_from_string(t);
        CHECK(r.diag.migrated && r.settings.handheld.anisotropic == 4 && r.settings.docked.anisotropic == 4);
        CHECK(detect_quality_preset(r.settings.handheld, false, false) == QualityPreset::Balanced);
        Settings custom = v14;
        custom.handheld.shadow_quality = ShadowQuality::Off;
        t = to_toml(custom);
        t.replace(t.find(verline), verline.size(), "config_version = 14");
        CHECK(load_from_string(t).settings.handheld.anisotropic == 2);
        CHECK(load_from_string(to_toml(v14)).settings.handheld.anisotropic == 2);   // v15: as written
    }
    // Validation: unknown choice -> default + warning; out of range -> clamped + warning.
    LoadResult bad = load_from_string(
        "config_version = 4\n[docked]\nmsaa = \"8x\"\n[audio]\nmaster_volume = 250\n[input]\ncamera_sensitivity = 5\n");
    CHECK(bad.settings.docked.msaa == MsaaMode::Off && bad.settings.audio.master_volume == 100);
    CHECK(bad.settings.input.camera_sensitivity == 25);
    CHECK(has_warning(bad.diag, "msaa") && has_warning(bad.diag, "master_volume") && has_warning(bad.diag, "camera_sensitivity"));
    CHECK(!has_warning(bad.diag, "unknown table"));
    // A v3 file migrates with the new keys at their defaults and no warning.
    LoadResult v3 = load_from_string("config_version = 3\n[docked]\nbloom = false\n");
    CHECK(v3.diag.migrated && v3.diag.warnings.empty() && !v3.settings.docked.bloom && v3.settings.docked.lower_detail);
}

TEST(v3_overlay_keys_validation) {
    LoadResult r = load_from_string(
        "config_version = 3\n[general]\noverlay_large_text = \"yes\"\noverlay_high_contrast = true\noverlay_chord = \" R + Minus \"\n");
    CHECK(!r.settings.general.overlay_large_text && r.settings.general.overlay_high_contrast);
    CHECK(r.settings.general.overlay_chord == "minus+r");  // normalised: case, spaces, canonical order
    CHECK(r.diag.warnings.size() == 1 && has_warning(r.diag, "overlay_large_text"));
    for (const char* bad : {"r", "minus+minus", "minus+r+l+zl+zr", "minus+home", "minus++r", "+r", "\"", "plus+minus", "l+minus+plus"}) {
        LoadResult b = load_from_string(std::string("config_version = 3\n[general]\noverlay_chord = '") + bad + "'\n");
        CHECK(b.settings.general.overlay_chord.empty());
        CHECK(has_warning(b.diag, "overlay_chord"));
    }
    LoadResult num = load_from_string("config_version = 3\n[general]\noverlay_chord = 5\n");
    CHECK(num.settings.general.overlay_chord.empty() && has_warning(num.diag, "expected a string"));
    LoadResult empty = load_from_string("config_version = 3\n[general]\noverlay_chord = \"\"\n");
    CHECK(empty.settings.general.overlay_chord.empty() && empty.diag.warnings.empty());
    std::string c;
    CHECK(normalize_chord("ZL+zr+LStick+RSTICK", &c) && c == "zl+zr+lstick+rstick");
    CHECK(!normalize_chord("", &c) && !normalize_chord("a", &c) && !normalize_chord("averyveryverylongname+a", &c));
}

TEST(migrate_v2_to_v3) {
    const char* v2 =
        "config_version = 2\n[general]\nperformance_overlay = true\n"
        "[docked]\nfps_cap = 30\nvsync = false\n[handheld]\nfps_cap = 60\n";
    LoadResult r = load_from_string(v2);
    CHECK(r.diag.ok() && r.diag.migrated && r.diag.file_version == 2);
    CHECK(r.diag.warnings.empty());
    CHECK(r.settings.docked.fps_mode == FpsMode::Present30);  // same behaviour as the old cap; 2-tick is opt-in
    CHECK(r.settings.handheld.fps_mode == FpsMode::Fps60);
    CHECK(!r.settings.docked.vsync && r.settings.general.performance_overlay);
    CHECK(!r.settings.general.overlay_large_text && r.settings.general.overlay_chord.empty());
    LoadResult again = load_from_string(to_toml(r.settings));
    CHECK(again.diag.warnings.empty() && !again.diag.migrated && again.diag.file_version == kConfigVersion);
    CHECK(again.settings.docked.fps_mode == FpsMode::Present30);
    // Invalid old value: default plus one warning; the old key is not reported a second time as unknown.
    LoadResult bad = load_from_string("config_version = 2\n[docked]\nfps_cap = 45\n");
    CHECK(bad.settings.docked.fps_mode == FpsMode::Fps60 && bad.diag.warnings.size() == 1);
    CHECK(has_warning(bad.diag, "fps_cap") && !has_warning(bad.diag, "unknown key"));
    // v1 goes through both steps: fps_limit -> fps_cap -> fps_mode.
    LoadResult v1 = load_from_string("config_version = 1\n[graphics]\nfps_limit = 60\n");
    CHECK(v1.diag.migrated && v1.settings.docked.fps_mode == FpsMode::Fps60 && !has_warning(v1.diag, "unknown key"));
}

TEST(renderer_setting_defaults_to_vulkan_and_migrates_from_v17) {
    Settings d;
    CHECK(d.general.renderer == RendererBackend::Vulkan);
    CHECK(to_toml(d).find("renderer = \"vulkan\"") != std::string::npos);
    // A v17 file has no key: Vulkan, migrated, no warning.
    LoadResult v17 = load_from_string("config_version = 17\n[general]\nhud = false\n");
    CHECK(v17.diag.ok() && v17.diag.migrated && v17.diag.warnings.empty());
    CHECK(v17.settings.general.renderer == RendererBackend::Vulkan && !v17.settings.general.hud);
    for (RendererBackend b : {RendererBackend::Vulkan, RendererBackend::Deko3d}) {
        Settings s;
        s.general.renderer = b;
        LoadResult r = load_from_string(to_toml(s));
        CHECK(r.diag.warnings.empty() && r.settings.general.renderer == b);
        CHECK(std::string(to_string(b)) == (b == RendererBackend::Deko3d ? "deko3d" : "vulkan"));
    }
    LoadResult bad = load_from_string("config_version = 18\n[general]\nrenderer = \"metal\"\n");
    CHECK(bad.settings.general.renderer == RendererBackend::Vulkan && has_warning(bad.diag, "renderer"));
}

TEST(fall_back_to_vulkan_rewrites_only_the_renderer_and_keeps_the_old_file) {
    const std::string path = "renderer_fallback_test.toml";
    for (const char* ext : {"", ".bak", ".tmp"}) std::remove((path + ext).c_str());
    std::string err;
    CHECK(fall_back_to_vulkan(path, &err));   // no file: nothing to do
    Settings s;
    s.general.renderer = RendererBackend::Deko3d;
    s.general.hud = false;
    s.docked.msaa = MsaaMode::X2;
    CHECK(save_to_file(path, s));
    CHECK(fall_back_to_vulkan(path, &err));
    LoadResult r = load_from_file(path);
    CHECK(r.diag.ok() && r.settings.general.renderer == RendererBackend::Vulkan);
    CHECK(!r.settings.general.hud && r.settings.docked.msaa == MsaaMode::X2);
    std::ifstream bak(path + ".bak", std::ios::binary);
    std::string old((std::istreambuf_iterator<char>(bak)), std::istreambuf_iterator<char>());
    CHECK(old.find("renderer = \"deko3d\"") != std::string::npos);
    CHECK(fall_back_to_vulkan(path, &err));   // already Vulkan: untouched
    for (const char* ext : {"", ".bak", ".tmp"}) std::remove((path + ext).c_str());
}

TEST(cheats_preferences_never_store_the_master_switch_and_migrate_from_v18) {
    Settings d;
    CHECK(d.cheats.block_saves && d.cheats.rows.empty());
    { const std::string t = to_toml(d); CHECK(t.find("\nmaster =") == std::string::npos && t.find("\nenable") == std::string::npos && t.find("cheats_on") == std::string::npos); }   // no key for the master switch
    LoadResult v18 = load_from_string("config_version = 18\n[general]\nhud = false\n");
    CHECK(v18.diag.ok() && v18.diag.migrated && v18.diag.warnings.empty() && v18.settings.cheats.block_saves);
    Settings s;
    s.cheats.block_saves = false;
    s.cheats.rows = "god,ki";
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.warnings.empty() && !r.settings.cheats.block_saves && r.settings.cheats.rows == "god,ki");
    LoadResult bad = load_from_string("config_version = 19\n[cheats]\nblock_saves = 3\n");
    CHECK(bad.settings.cheats.block_saves && has_warning(bad.diag, "block_saves"));
}

TEST(game_language_setting_and_v4_migration) {
    Settings d;
    CHECK(d.general.game_language == GameLanguage::Auto);
    CHECK(load_from_string(to_toml(d)).settings.general.game_language == GameLanguage::Auto);
    // A v4 file has no key: default auto, migrated, no warning.
    LoadResult v4 = load_from_string("config_version = 4\n[general]\nhud = false\n");
    CHECK(v4.diag.ok() && v4.diag.migrated && v4.diag.warnings.empty());
    CHECK(v4.settings.general.game_language == GameLanguage::Auto && !v4.settings.general.hud);
    // Every choice round-trips; an unknown one falls back with a warning.
    for (int i = 0; i <= 9; ++i) {
        Settings s;
        s.general.game_language = static_cast<GameLanguage>(i);
        LoadResult r = load_from_string(to_toml(s));
        CHECK(r.diag.warnings.empty() && r.settings.general.game_language == s.general.game_language);
    }
    LoadResult bad = load_from_string("config_version = 5\n[general]\ngame_language = \"klingon\"\n");
    CHECK(bad.settings.general.game_language == GameLanguage::Auto && has_warning(bad.diag, "game_language"));
}

TEST(game_language_mapping_table) {
    // libnx SetLanguage -> Xbox XC_LANGUAGE (1 English 2 Japanese 3 German 4 French 5 Spanish 6 Italian 7 Korean 8 Chinese 9 Portuguese)
    const int expect[18] = {2, 1, 4, 3, 6, 5, 8, 7, 1, 9, 1, 8, 1, 4, 5, 8, 8, 9};
    General g;
    for (int c = 0; c < 18; ++c) CHECK(xbox_language_id(g, c) == static_cast<uint32_t>(expect[c]));
    CHECK(xbox_language_id(g, 99) == 1 && xbox_language_id(g, -1, "C") == 1);
    CHECK(xbox_language_id(g, -1, "ja_JP.UTF-8") == 2 && xbox_language_id(g, -1, "pt-BR") == 9 && xbox_language_id(g, -1, "zh_CN") == 8);
    CHECK(xbox_language_id(g, -1, "DE_de@euro") == 3 && xbox_language_id(g, -1, nullptr) >= 1 && xbox_language_id(g, -1, "xx") == 1);
    // An explicit choice beats the system language.
    g.game_language = GameLanguage::Korean;
    CHECK(xbox_language_id(g, 0) == 7 && resolve_game_language(g, 3) == GameLanguage::Korean);
    for (int i = 1; i <= 9; ++i) {
        g.game_language = static_cast<GameLanguage>(i);
        CHECK(xbox_language_id(g, 1) == static_cast<uint32_t>(i));
    }
}

// ---- schema v6: controls layouts, custom map, quality presets, frame-time HUD (ADR 0029) ---------------------------------

TEST(v6_layout_presets_and_diagram) {
    CHECK(Settings().input.layout_preset == ControllerPreset::Xbox);
    CHECK(preset_map(ControllerPreset::Switch)[XboxInput::A] == SwitchButton::A);
    CHECK(preset_map(ControllerPreset::Xbox)[XboxInput::A] == SwitchButton::B);
    CHECK(preset_map(ControllerPreset::Xbox)[XboxInput::Black] == SwitchButton::L);   // PLATFORM-Q1
    CHECK(preset_map(ControllerPreset::Switch)[XboxInput::White] == SwitchButton::R);
    CHECK(preset_map(ControllerPreset::Classic)[XboxInput::LT] == SwitchButton::L);
    for (ControllerPreset p : {ControllerPreset::Switch, ControllerPreset::Xbox, ControllerPreset::Classic, ControllerPreset::Custom})
        CHECK(control_map_valid(preset_map(p)));
    const auto x = control_diagram(preset_map(ControllerPreset::Xbox));
    CHECK(x[0] == "X=Y Y=X A=B B=A");
    CHECK(x[1] == "L=Black R=White ZL=LT ZR=RT");
    CHECK(x[2] == "+=Start -=Back LS=L3 RS=R3");
    const auto sw = control_diagram(preset_map(ControllerPreset::Switch));
    CHECK(sw[0] == "X=X Y=Y A=A B=B");
    const auto cl = control_diagram(preset_map(ControllerPreset::Classic));
    CHECK(cl[1] == "L=LT R=RT ZL=Black ZR=White");
}

TEST(v6_custom_map_validation_and_swap) {
    ControlMap m;
    std::string why;
    m[XboxInput::A] = SwitchButton::B;  // B already drives Xbox A... make a duplicate: Xbox B also uses B
    m[XboxInput::B] = SwitchButton::B;
    CHECK(!control_map_valid(m, &why) && why.find("both use") != std::string::npos);
    ControlMap n;
    assign_control(n, XboxInput::Start, SwitchButton::A);  // A was Xbox B's: they swap
    CHECK(n[XboxInput::Start] == SwitchButton::A && n[XboxInput::B] == SwitchButton::Plus && control_map_valid(n));
    // every sequence of assignments keeps a valid permutation
    uint32_t r = 7;
    ControlMap f;
    for (int i = 0; i < 2000; ++i) {
        r = r * 1664525u + 1013904223u;
        assign_control(f, static_cast<XboxInput>((r >> 8) % 12), static_cast<SwitchButton>((r >> 16) % 12));
        CHECK(control_map_valid(f));
    }
}

TEST(v6_controls_roundtrip_and_bad_table) {
    Settings s;
    s.input.layout_preset = ControllerPreset::Custom;
    assign_control(s.input.custom, XboxInput::Y, SwitchButton::ZR);
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.warnings.empty());
    CHECK(r.settings.input.layout_preset == ControllerPreset::Custom && r.settings.input.custom == s.input.custom);
    // duplicate button: the whole table is dropped
    LoadResult d = load_from_string("config_version = 7\n[input]\nlayout_preset = \"custom\"\n[controls]\na = \"b\"\nb = \"b\"\n");
    CHECK(d.settings.input.custom == ControlMap() && has_warning(d.diag, "both use"));
    LoadResult u = load_from_string("config_version = 7\n[controls]\na = \"banana\"\nb = \"a\"\n");
    CHECK(u.settings.input.custom == ControlMap() && has_warning(u.diag, "unknown Switch button") && !has_warning(u.diag, "unknown key"));
    LoadResult p = load_from_string("config_version = 7\n[input]\nlayout_preset = \"gamepad\"\n");
    CHECK(p.settings.input.layout_preset == ControllerPreset::Xbox && has_warning(p.diag, "layout_preset"));
}

TEST(v6_migration_from_v5_layout) {
    LoadResult a = load_from_string("config_version = 5\n[input]\nlayout = \"nintendo_label\"\n");
    CHECK(a.diag.migrated && a.settings.input.layout_preset == ControllerPreset::Switch);
    CHECK(a.settings.input.layout == ControllerLayout::NintendoLabel);
    CHECK(!has_warning(a.diag, "unknown key"));
    LoadResult b = load_from_string("config_version = 5\n[input]\nlayout = \"xbox_position\"\n");
    CHECK(b.settings.input.layout_preset == ControllerPreset::Xbox);
    LoadResult c = load_from_string("config_version = 4\n[input]\nlayout = \"nintendo_label\"\n[general]\nhud = false\n");
    CHECK(c.settings.input.layout_preset == ControllerPreset::Switch && !c.settings.general.hud && !c.settings.general.frame_time_hud);
    // every older version reaches v6 with the label layout kept and the default otherwise
    for (int v = 1; v <= 5; ++v) {
        const std::string head = "config_version = " + std::to_string(v) + "\n[input]\n";
        LoadResult n = load_from_string(head + "layout = \"nintendo_label\"\n");
        CHECK(n.diag.migrated && n.settings.input.layout_preset == ControllerPreset::Switch);
        LoadResult x = load_from_string(head + "deadzone_left = 0.2\n");
        CHECK(x.diag.migrated && x.settings.input.layout_preset == ControllerPreset::Xbox);
        CHECK(x.settings.input.custom == ControlMap());
    }
    // the rewritten file no longer carries the legacy key and is stable on a second round trip
    const std::string t = to_toml(a.settings);
    CHECK(t.find("layout = ") == std::string::npos && t.find("layout_preset = \"switch\"") != std::string::npos);
    CHECK(to_toml(load_from_string(t).settings) == t);
}

TEST(v10_skip_intro_is_off_by_default_and_round_trips) {
    Settings s;
    CHECK(!s.general.skip_intro);
    CHECK(!load_from_string("").settings.general.skip_intro);
    CHECK(!load_from_string(to_toml(s)).settings.general.skip_intro);
    s.general.skip_intro = true;
    const LoadResult a = load_from_string(to_toml(s));
    CHECK(a.settings.general.skip_intro && a.diag.warnings.empty());
    CHECK(to_toml(a.settings) == to_toml(s));
    const LoadResult bad = load_from_string("config_version = 10\n[general]\nskip_intro = \"yes\"\n");
    CHECK(!bad.settings.general.skip_intro && !bad.diag.warnings.empty());   // not a bool: default, one warning
    const LoadResult old = load_from_string("config_version = 9\n[general]\nhud = false\n");   // v9 file: the key defaults to off
    CHECK(!old.settings.general.skip_intro && old.diag.migrated);
}

TEST(v9_boot_details_keys_round_trip) {
    Settings s;
    CHECK(!s.general.show_boot_details && s.general.boot_text_after_s == 8);
    s.general.show_boot_details = true;
    s.general.boot_text_after_s = 15;
    const LoadResult a = load_from_string(to_toml(s));
    CHECK(a.settings.general.show_boot_details && a.settings.general.boot_text_after_s == 15 && a.diag.warnings.empty());
    CHECK(to_toml(a.settings) == to_toml(s));
    const LoadResult bad = load_from_string("config_version = 9\n[general]\nboot_text_after_s = 0\nshow_boot_details = 3\n");
    CHECK(bad.settings.general.boot_text_after_s == 1 && !bad.settings.general.show_boot_details && !bad.diag.warnings.empty());
    const LoadResult old = load_from_string("config_version = 8\n[general]\nhud = false\n");   // v8 file: new keys default
    CHECK(!old.settings.general.show_boot_details && old.settings.general.boot_text_after_s == 8);
}

TEST(v6_frame_time_hud_key) {
    Settings s;
    CHECK(!s.general.frame_time_hud);
    s.general.frame_time_hud = true;
    CHECK(load_from_string(to_toml(s)).settings.general.frame_time_hud);
}

TEST(v6_quality_presets_apply_and_detect) {
    CHECK(kQualityPresetCount == 5);
    const Settings d;
    // Balanced is exactly the defaults, per profile.
    CHECK(detect_quality_preset(d.docked, true, true) == QualityPreset::Balanced);
    CHECK(detect_quality_preset(d.handheld, false, true) == QualityPreset::Balanced);
    for (bool docked : {true, false})
        for (bool two_tick : {true, false})
            for (int q = 0; q < 4; ++q) {
                GraphicsProfile p = docked ? d.docked : d.handheld;
                apply_quality_preset(p, static_cast<QualityPreset>(q), docked, two_tick);
                CHECK(detect_quality_preset(p, docked, two_tick) == static_cast<QualityPreset>(q));
                // a file written by a 2-tick build still reads as Performance on a build without it
                CHECK(detect_quality_preset(p, docked, !two_tick) == static_cast<QualityPreset>(q));
                p.anisotropic = p.anisotropic == 16 ? 8 : 16;  // any later edit
                CHECK(detect_quality_preset(p, docked, two_tick) == QualityPreset::Custom);
            }
    GraphicsProfile perf = d.docked;
    apply_quality_preset(perf, QualityPreset::Performance, true, true);
    CHECK(perf.fps_mode == FpsMode::TwoTick30 && perf.anisotropic == 1 && perf.msaa == MsaaMode::Off);
    apply_quality_preset(perf, QualityPreset::Performance, true, false);
    CHECK(perf.fps_mode == FpsMode::Present30);
    GraphicsProfile q = d.docked;
    apply_quality_preset(q, QualityPreset::Quality, true, true);
    CHECK(q.msaa != MsaaMode::Off && q.anisotropic > 4 && q.fps_mode == FpsMode::Fps60);
    CHECK(resolve(Settings(), OperationMode::Docked).render_height < 1440);
    // vsync and widescreen are not part of a bundle
    GraphicsProfile w = d.docked;
    w.vsync = false; w.widescreen = false;
    apply_quality_preset(w, QualityPreset::Enhanced, true, true);
    CHECK(!w.vsync && !w.widescreen);
    // the file notes the detected preset in a comment and still loads
    Settings s;
    apply_quality_preset(s.docked, QualityPreset::Quality, true, true);
    const std::string t = to_toml(s);
    CHECK(t.find("none): quality") != std::string::npos);
    CHECK(load_from_string(t).settings.docked.msaa == MsaaMode::X2);
}

// ---- schema v7: [overclock] (ADR2-Q6, founder 2026-12-16): off by default, written only when the user chose 'remember' ----

TEST(overclock_defaults_and_not_persisted_without_remember) {
    Settings s;
    CHECK(!s.overclock.remember && s.overclock.profile == OverclockProfile::Off);
    // A profile held in memory without 'remember' is never written.
    s.overclock.profile = OverclockProfile::Boosted;
    const std::string t = to_toml(s);
    CHECK(t.find("remember = false") != std::string::npos);
    CHECK(t.find("profile = \"off\"") != std::string::npos);
    CHECK(t.find("boosted\"") == std::string::npos);
    LoadResult r = load_from_string(t);
    CHECK(r.diag.warnings.empty() && r.settings.overclock.profile == OverclockProfile::Off);
}

TEST(overclock_remember_roundtrip_and_hand_edit_rules) {
    Settings s;
    s.overclock.remember = true;
    s.overclock.profile = OverclockProfile::Mild;
    LoadResult r = load_from_string(to_toml(s));
    CHECK(r.diag.warnings.empty() && r.settings.overclock.remember && r.settings.overclock.profile == OverclockProfile::Mild);
    // A hand-edited profile without remember is ignored (Off): nothing is applied behind the user's back.
    LoadResult n = load_from_string("config_version = 7\n[overclock]\nprofile = \"boosted\"\n");
    CHECK(n.settings.overclock.profile == OverclockProfile::Off && !n.settings.overclock.remember);
    // An unknown profile falls back to Off with a warning; wrong type for remember too.
    LoadResult b = load_from_string("config_version = 7\n[overclock]\nremember = true\nprofile = \"ludicrous\"\n");
    CHECK(b.settings.overclock.profile == OverclockProfile::Off && has_warning(b.diag, "unknown choice"));
    LoadResult w = load_from_string("config_version = 7\n[overclock]\nremember = \"yes\"\n");
    CHECK(!w.settings.overclock.remember && !w.diag.warnings.empty());
}

TEST(migrate_v6_to_v7_overclock_off) {
    LoadResult r = load_from_string("config_version = 6\n[general]\nlanguage = \"es\"\n[docked]\nbloom = false\n");
    CHECK(r.diag.ok() && r.diag.migrated && r.diag.file_version == 6 && r.diag.warnings.empty());
    CHECK(r.settings.general.language == "es" && !r.settings.docked.bloom);
    CHECK(!r.settings.overclock.remember && r.settings.overclock.profile == OverclockProfile::Off);
    // Saving after migration writes v7 and reloads cleanly.
    LoadResult again = load_from_string(to_toml(r.settings));
    CHECK(again.diag.warnings.empty() && !again.diag.migrated && again.diag.file_version == kConfigVersion);
    // A chain from an old version ends Off as well.
    LoadResult old = load_from_string("config_version = 3\n[docked]\nfps_mode = \"60\"\n");
    CHECK(old.diag.migrated && old.settings.overclock.profile == OverclockProfile::Off);
}

// ---- schema v8 (Q-05): texture_detail, and the preset -> renderer-knob table --------------------------------------------

TEST(v8_texture_detail_roundtrip_default_and_bad_value) {
    CHECK(Settings().docked.texture_detail == TextureDetail::Standard && Settings().handheld.texture_detail == TextureDetail::Standard);
    CHECK(texture_lod_bias(TextureDetail::Standard) == 0.0f && texture_lod_bias(TextureDetail::Reduced) == 0.5f &&
          texture_lod_bias(TextureDetail::Low) == 1.0f);
    for (TextureDetail d : {TextureDetail::Standard, TextureDetail::Reduced, TextureDetail::Low}) {
        Settings s;
        s.handheld.texture_detail = d;
        s.docked.texture_detail = d == TextureDetail::Low ? TextureDetail::Standard : TextureDetail::Low;
        const std::string t = to_toml(s);
        CHECK(t.find(std::string("texture_detail = \"") + to_string(d) + "\"") != std::string::npos);
        LoadResult r = load_from_string(t);
        CHECK(r.diag.ok() && r.diag.warnings.empty());
        CHECK(r.settings.handheld.texture_detail == d && r.settings.docked.texture_detail == s.docked.texture_detail);
    }
    LoadResult bad = load_from_string("config_version = 8\n[handheld]\ntexture_detail = \"ultra\"\n");
    CHECK(bad.settings.handheld.texture_detail == TextureDetail::Standard && bad.diag.warnings.size() == 1);
    LoadResult num = load_from_string("config_version = 8\n[docked]\ntexture_detail = 2\n");
    CHECK(num.settings.docked.texture_detail == TextureDetail::Standard && num.diag.warnings.size() == 1);
    // A v7 file (no key) loads with the standard detail and migrates silently.
    LoadResult v7 = load_from_string("config_version = 7\n[handheld]\nanisotropic = 8\n");
    CHECK(v7.diag.ok() && v7.diag.migrated && v7.diag.warnings.empty() && v7.settings.handheld.anisotropic == 8 &&
          v7.settings.handheld.texture_detail == TextureDetail::Standard);
    // A hand edit of the key alone turns the preset into Custom.
    GraphicsProfile p = Settings().handheld;
    CHECK(detect_quality_preset(p, false, true) == QualityPreset::Balanced);
    p.texture_detail = TextureDetail::Low;
    CHECK(detect_quality_preset(p, false, true) == QualityPreset::Custom);
}

// The whole preset table, every renderer-facing knob, per profile family (the numbers in docs/perf/QUALITY_KNOBS.md).
TEST(v8_preset_table_maps_every_renderer_knob) {
    struct Row {
        QualityPreset q; bool docked; int aniso; MsaaMode msaa; TextureDetail tex; ShadowQuality shadow; bool bloom, post;
        ResolutionPreset res; double scale;
    };
    const Row rows[] = {
        {QualityPreset::Performance, false, 1, MsaaMode::Off, TextureDetail::Standard, ShadowQuality::Low, false, false, ResolutionPreset::Scale, 0.75},
        {QualityPreset::Performance, true, 1, MsaaMode::Off, TextureDetail::Standard, ShadowQuality::Low, false, false, ResolutionPreset::Scale, 1.0},
        {QualityPreset::Balanced, false, 4, MsaaMode::Off, TextureDetail::Standard, ShadowQuality::Low, true, false, ResolutionPreset::Auto, 2.0},
        {QualityPreset::Balanced, true, 4, MsaaMode::Off, TextureDetail::Standard, ShadowQuality::Medium, true, true, ResolutionPreset::Auto, 2.0},
        {QualityPreset::Quality, false, 8, MsaaMode::X2, TextureDetail::Standard, ShadowQuality::Medium, true, true, ResolutionPreset::P1080, 2.0},
        {QualityPreset::Quality, true, 8, MsaaMode::X2, TextureDetail::Standard, ShadowQuality::High, true, true, ResolutionPreset::Scale, 2.5},
        {QualityPreset::Enhanced, false, 16, MsaaMode::X2, TextureDetail::Standard, ShadowQuality::High, true, true, ResolutionPreset::Scale, 2.5},
        {QualityPreset::Enhanced, true, 16, MsaaMode::X4, TextureDetail::Standard, ShadowQuality::High, true, true, ResolutionPreset::Scale, 3.0},
    };
    for (const Row& r : rows) {
        GraphicsProfile p;
        apply_quality_preset(p, r.q, r.docked, true);
        CHECK(p.anisotropic == r.aniso && p.msaa == r.msaa && p.texture_detail == r.tex && p.shadow_quality == r.shadow);
        CHECK(p.bloom == r.bloom && p.post_processing == r.post && p.resolution_preset == r.res && p.resolution_scale == r.scale);
        // the preset survives a save and a load, and is still the preset afterwards
        Settings s;
        (r.docked ? s.docked : s.handheld) = p;
        LoadResult l = load_from_string(to_toml(s));
        CHECK(l.diag.warnings.empty());
        CHECK(detect_quality_preset(r.docked ? l.settings.docked : l.settings.handheld, r.docked, true) == r.q);
    }
    // Cost never goes down from Performance to Enhanced on any renderer knob that the GPU pays for.
    for (bool docked : {false, true}) {
        GraphicsProfile prev;
        for (int q = 0; q < 4; ++q) {
            GraphicsProfile p;
            apply_quality_preset(p, static_cast<QualityPreset>(q), docked, true);
            if (q > 0) {
                CHECK(p.anisotropic >= prev.anisotropic && static_cast<int>(p.msaa) >= static_cast<int>(prev.msaa));
                CHECK(texture_lod_bias(p.texture_detail) <= texture_lod_bias(prev.texture_detail));
            }
            prev = p;
        }
    }
    // The resolved renderer height follows the preset (480 * scale) and the fps mode follows Performance.
    Settings s;
    apply_quality_preset(s.handheld, QualityPreset::Performance, false, true);
    CHECK(resolve(s, OperationMode::Handheld).render_height == 360 && resolve(s, OperationMode::Handheld).profile.fps_cap() == 30);
    // rc10.1: shadows are on in every preset (founder: the lit fallback looks wrong); cost is cut by level instead.
    for (bool docked : {false, true})
        for (int q = 0; q < 4; ++q) {
            GraphicsProfile p;
            apply_quality_preset(p, static_cast<QualityPreset>(q), docked, true);
            CHECK(p.shadow_quality != ShadowQuality::Off);
        }
}

// rc4: the diag log said preset=custom on a stock Balanced profile, because settings::resolve() normalises "auto" to 720p/1080p and
// detection compared the raw enum. The resolved profile must name the same preset as the stored one, for every bundle.
TEST(preset_detection_sees_through_resolution_auto) {
    for (int q = 0; q < 4; ++q)
        for (bool docked : {false, true}) {
            Settings s;
            GraphicsProfile& p = docked ? s.docked : s.handheld;
            apply_quality_preset(p, static_cast<QualityPreset>(q), docked, false);
            const OperationMode m = docked ? OperationMode::Docked : OperationMode::Handheld;
            CHECK(detect_quality_preset(p, docked, false) == static_cast<QualityPreset>(q));
            CHECK(detect_quality_preset(resolve(s, m).profile, docked, false) == static_cast<QualityPreset>(q));
        }
    Settings d;   // the stock defaults of both profiles are Balanced-shaped: not Custom after resolution
    CHECK(resolve(d, OperationMode::Handheld).profile.resolution_preset == ResolutionPreset::P720);
}

// default_settings.toml (next to settings.cpp) is the file `ngb package --package-dir` puts on the SD card. It must be
// exactly what to_toml writes for the defaults; after changing a default or a comment, regenerate it with
// `make -C src/settings defaults`. Run from src/settings (the Makefile and CTest both do).
TEST(default_settings_file_matches_to_toml) {
    std::ifstream f("default_settings.toml", std::ios::binary);
    CHECK(f.good());
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const bool same = text == to_toml(Settings());
    if (!same) std::printf("  default_settings.toml is stale: run `make -C src/settings defaults`\n");
    CHECK(same);
    LoadResult r = load_from_string(text);
    CHECK(r.diag.ok() && r.diag.warnings.empty() && !r.diag.migrated);
}

TEST(v11_profile_defaults_round_trip_and_bounds) {
    Settings s;
    CHECK(!s.general.profile && s.general.profile_hz == 500);
    CHECK(!load_from_string("").settings.general.profile);
    s.general.profile = true;
    s.general.profile_hz = 1000;
    const LoadResult a = load_from_string(to_toml(s));
    CHECK(a.settings.general.profile && a.settings.general.profile_hz == 1000 && a.diag.warnings.empty());
    const LoadResult bad = load_from_string("config_version = 11\n[general]\nprofile_hz = 5\n");
    CHECK(bad.settings.general.profile_hz == 20 && !bad.diag.warnings.empty());
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--write-defaults") {  // `make defaults`
        std::ofstream o(argv[2], std::ios::binary | std::ios::trunc);
        o << to_toml(Settings());
        return o.good() ? 0 : 1;
    }
    for (auto& t : tests()) {
        int before = g_fail;
        t.f();
        std::printf("%s %s\n", g_fail == before ? "[ ok ]" : "[FAIL]", t.n);
    }
    std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
