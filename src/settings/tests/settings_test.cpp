// SPDX-License-Identifier: GPL-3.0-or-later
// Host unit tests. Synthetic inputs only. No test framework dependency.
#include <cstdio>
#include <cstdlib>
#include <fstream>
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
    s.input.layout = ControllerLayout::NintendoLabel;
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
    CHECK(t.find("config_version = 3") != std::string::npos);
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

// ---- schema v3: fps_mode, overlay readability flags, overlay chord -------------------------------------------

TEST(v3_defaults) {
    Settings s;
    CHECK(kConfigVersion == 3);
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

TEST(v3_overlay_keys_validation) {
    LoadResult r = load_from_string(
        "config_version = 3\n[general]\noverlay_large_text = \"yes\"\noverlay_high_contrast = true\noverlay_chord = \" R + Minus \"\n");
    CHECK(!r.settings.general.overlay_large_text && r.settings.general.overlay_high_contrast);
    CHECK(r.settings.general.overlay_chord == "minus+r");  // normalised: case, spaces, canonical order
    CHECK(r.diag.warnings.size() == 1 && has_warning(r.diag, "overlay_large_text"));
    for (const char* bad : {"r", "minus+minus", "minus+r+l+zl+zr", "minus+home", "minus++r", "+r", "\""}) {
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
    CHECK(again.diag.warnings.empty() && !again.diag.migrated && again.diag.file_version == 3);
    CHECK(again.settings.docked.fps_mode == FpsMode::Present30);
    // Invalid old value: default plus one warning; the old key is not reported a second time as unknown.
    LoadResult bad = load_from_string("config_version = 2\n[docked]\nfps_cap = 45\n");
    CHECK(bad.settings.docked.fps_mode == FpsMode::Fps60 && bad.diag.warnings.size() == 1);
    CHECK(has_warning(bad.diag, "fps_cap") && !has_warning(bad.diag, "unknown key"));
    // v1 goes through both steps: fps_limit -> fps_cap -> fps_mode.
    LoadResult v1 = load_from_string("config_version = 1\n[graphics]\nfps_limit = 60\n");
    CHECK(v1.diag.migrated && v1.settings.docked.fps_mode == FpsMode::Fps60 && !has_warning(v1.diag, "unknown key"));
}

int main() {
    for (auto& t : tests()) {
        int before = g_fail;
        t.f();
        std::printf("%s %s\n", g_fail == before ? "[ ok ]" : "[FAIL]", t.n);
    }
    std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
