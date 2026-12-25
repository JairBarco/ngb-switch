// SPDX-License-Identifier: GPL-3.0-or-later
#include "settings.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include "toml_lite.hpp"

namespace ngb::settings {

using toml_lite::Document;
using toml_lite::Table;
using toml_lite::Value;

Settings::Settings() {
    // Handheld: 720p panel, lighter defaults. Docked: 1080p, heavier defaults. (SETTINGS.md section 5)
    handheld.anisotropic = 4;   // v15: Balanced is 4x in both modes
    handheld.shadow_quality = ShadowQuality::Low;
    handheld.bloom = true;
    handheld.post_processing = false;
    docked.anisotropic = 4;
    docked.shadow_quality = ShadowQuality::Medium;
}

const char* to_string(ResolutionPreset p) {
    switch (p) {
        case ResolutionPreset::Auto: return "auto";
        case ResolutionPreset::P480: return "480p";
        case ResolutionPreset::P720: return "720p";
        case ResolutionPreset::P1080: return "1080p";
        case ResolutionPreset::Scale: return "scale";
    }
    return "auto";
}
const char* to_string(ShadowQuality q) {
    switch (q) {
        case ShadowQuality::Off: return "off";
        case ShadowQuality::Low: return "low";
        case ShadowQuality::Medium: return "medium";
        case ShadowQuality::High: return "high";
    }
    return "medium";
}
const char* to_string(ControllerLayout l) {
    return l == ControllerLayout::XboxPosition ? "xbox_position" : "nintendo_label";
}
// ---- controls layouts (v6, ADR 0029) -------------------------------------------------------------------------------

namespace {
using SB = SwitchButton;
// src per XboxInput in the order A B X Y Black White Start Back LT RT LThumb RThumb.
constexpr SB kXboxMap[kControlCount] = {SB::B, SB::A, SB::Y, SB::X, SB::L, SB::R, SB::Plus, SB::Minus, SB::ZL, SB::ZR, SB::LStick, SB::RStick};
constexpr SB kSwitchMap[kControlCount] = {SB::A, SB::B, SB::X, SB::Y, SB::L, SB::R, SB::Plus, SB::Minus, SB::ZL, SB::ZR, SB::LStick, SB::RStick};
// Classic: Xbox face positions; the analogue triggers sit under the index fingers (L/R), Black and White on ZL/ZR.
constexpr SB kClassicMap[kControlCount] = {SB::B, SB::A, SB::Y, SB::X, SB::ZL, SB::ZR, SB::Plus, SB::Minus, SB::L, SB::R, SB::LStick, SB::RStick};
const char* const kXboxNames[kControlCount] = {"a", "b", "x", "y", "black", "white", "start", "back", "lt", "rt", "lthumb", "rthumb"};
const char* const kXboxPretty[kControlCount] = {"Xbox A", "Xbox B", "Xbox X", "Xbox Y", "Black", "White", "Start", "Back", "LT", "RT", "L3", "R3"};
const char* const kSwitchNames[kControlCount] = {"a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus", "lstick", "rstick"};
const char* const kSwitchShort[kControlCount] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-", "LS", "RS"};
const char* const kSwitchPretty[kControlCount] = {"Switch A", "Switch B", "Switch X", "Switch Y", "Switch L", "Switch R", "Switch ZL", "Switch ZR", "Switch +", "Switch -", "Left stick", "Right stick"};
}  // namespace

ControlMap::ControlMap() { for (int i = 0; i < kControlCount; ++i) src[static_cast<std::size_t>(i)] = kXboxMap[i]; }

ControlMap preset_map(ControllerPreset p) {
    const SB* t = p == ControllerPreset::Switch ? kSwitchMap : p == ControllerPreset::Classic ? kClassicMap : kXboxMap;
    ControlMap m;
    for (int i = 0; i < kControlCount; ++i) m.src[static_cast<std::size_t>(i)] = t[i];
    return m;
}

bool control_map_valid(const ControlMap& m, std::string* why) {
    int owner[kControlCount];
    for (int& o : owner) o = -1;
    for (int i = 0; i < kControlCount; ++i) {
        const int b = static_cast<int>(m.src[static_cast<std::size_t>(i)]);
        if (b < 0 || b >= kControlCount) {
            if (why) *why = std::string(kXboxPretty[i]) + " has no Switch button";
            return false;
        }
        if (owner[b] >= 0) {
            if (why) *why = std::string(kXboxPretty[owner[b]]) + " and " + kXboxPretty[i] + " both use " + kSwitchPretty[b];
            return false;
        }
        owner[b] = i;
    }
    return true;
}

void assign_control(ControlMap& m, XboxInput in, SwitchButton b) {
    const int bi = static_cast<int>(b);
    if (bi < 0 || bi >= kControlCount) return;
    const std::size_t me = static_cast<std::size_t>(in);
    if (m.src[me] == b) return;
    for (std::size_t i = 0; i < m.src.size(); ++i)
        if (i != me && m.src[i] == b) { m.src[i] = m.src[me]; break; }
    m.src[me] = b;
}

ControlMap effective_control_map(const Input& in) {
    return in.layout_preset == ControllerPreset::Custom ? in.custom : preset_map(in.layout_preset);
}

std::array<std::string, 3> control_diagram(const ControlMap& m) {
    // Each pair reads "the Switch button = the Xbox input it drives". Order of pairs follows the Switch pad: face buttons
    // X Y A B (top, left, right, bottom), then shoulders, then system buttons and stick clicks.
    auto line = [&](std::initializer_list<SB> order) {
        std::string out;
        for (SB sw : order) {
            int xi = -1;
            for (int i = 0; i < kControlCount; ++i)
                if (m.src[static_cast<std::size_t>(i)] == sw) xi = i;
            const char* name = xi < 0 ? "-" : (xi >= 4 && xi <= 5) ? (xi == 4 ? "Black" : "White")
                              : xi == 6 ? "Start" : xi == 7 ? "Back" : xi == 8 ? "LT" : xi == 9 ? "RT"
                              : xi == 10 ? "L3" : xi == 11 ? "R3" : kXboxPretty[xi] + 5;  // "Xbox A" -> "A"
            if (!out.empty()) out += ' ';
            out += std::string(kSwitchShort[static_cast<int>(sw)]) + "=" + name;
        }
        return out;
    };
    return {line({SB::X, SB::Y, SB::A, SB::B}), line({SB::L, SB::R, SB::ZL, SB::ZR}), line({SB::Plus, SB::Minus, SB::LStick, SB::RStick})};
}

const char* to_string(ControllerPreset p) {
    switch (p) {
        case ControllerPreset::Switch: return "switch";
        case ControllerPreset::Xbox: return "xbox";
        case ControllerPreset::Classic: return "classic";
        case ControllerPreset::Custom: return "custom";
    }
    return "xbox";
}
const char* to_string(XboxInput i) { return kXboxNames[static_cast<int>(i)]; }
const char* to_string(SwitchButton b) { return kSwitchNames[static_cast<int>(b)]; }

// ---- quality presets (v6, ADR 0029) --------------------------------------------------------------------------------

namespace {
struct Bundle {
    ResolutionPreset res; double scale; int aniso; ShadowQuality shadow; bool bloom, post; FpsMode fps; MsaaMode msaa; bool lower; TextureDetail tex;
};
// [preset][docked]. texture_detail is Standard in every bundle: its saving is not measured on a console (docs/perf/QUALITY_KNOBS.md).
// Balanced equals the Settings() defaults (a test checks it). Costs: docs/architecture/SETTINGS_GFX_MATRIX.md
// and docs/adr/0029; every number is an estimate, nothing is measured on a console.
const Bundle kBundles[kQualityPresetCount - 1][2] = {
    // Performance (rc10.1): below native (handheld 0.75 of the 480 lines, dynamic resolution may drop to 0.6; docked native
    // 1.0, may drop to 0.75), no AF, no MSAA, shadows on at Low (one compare, no PCF), locked 30 (2-tick when the build can).
    // Shadows are never off in a preset (founder rc10: the lit fallback looks wrong).
    {{ResolutionPreset::Scale, 0.75, 1, ShadowQuality::Low, false, false, FpsMode::TwoTick30, MsaaMode::Off, true, TextureDetail::Standard},
     {ResolutionPreset::Scale, 1.0, 1, ShadowQuality::Low, false, false, FpsMode::TwoTick30, MsaaMode::Off, true, TextureDetail::Standard}},
    // Balanced: the defaults. Texture filtering 4x in both modes (v15; handheld was 2x).
    {{ResolutionPreset::Auto, 2.0, 4, ShadowQuality::Low, true, false, FpsMode::Fps60, MsaaMode::Off, true, TextureDetail::Standard},
     {ResolutionPreset::Auto, 2.0, 4, ShadowQuality::Medium, true, true, FpsMode::Fps60, MsaaMode::Off, true, TextureDetail::Standard}},
    // Quality: higher internal resolution, AF 8x, MSAA 2x.
    {{ResolutionPreset::P1080, 2.0, 8, ShadowQuality::Medium, true, true, FpsMode::Fps60, MsaaMode::X2, true, TextureDetail::Standard},
     {ResolutionPreset::Scale, 2.5, 8, ShadowQuality::High, true, true, FpsMode::Fps60, MsaaMode::X2, true, TextureDetail::Standard}},
    // Enhanced (experimental): the heaviest bundle of the existing keys.
    {{ResolutionPreset::Scale, 2.5, 16, ShadowQuality::High, true, true, FpsMode::Fps60, MsaaMode::X2, true, TextureDetail::Standard},
     {ResolutionPreset::Scale, 3.0, 16, ShadowQuality::High, true, true, FpsMode::Fps60, MsaaMode::X4, true, TextureDetail::Standard}},
};
}  // namespace

void apply_quality_preset(GraphicsProfile& p, QualityPreset q, bool docked, bool two_tick) {
    if (q == QualityPreset::Custom) return;
    const Bundle& b = kBundles[static_cast<int>(q)][docked ? 1 : 0];
    p.resolution_preset = b.res;
    p.resolution_scale = b.scale;   // the default 2.0 for non-scale bundles, so Balanced is exactly the defaults again
    p.anisotropic = b.aniso;
    p.shadow_quality = b.shadow;
    p.bloom = b.bloom;
    p.post_processing = b.post;
    p.fps_mode = (b.fps == FpsMode::TwoTick30 && !two_tick) ? FpsMode::Present30 : b.fps;
    p.msaa = b.msaa;
    p.lower_detail = b.lower;
    p.texture_detail = b.tex;
}

QualityPreset detect_quality_preset(const GraphicsProfile& p, bool docked, bool two_tick) {
    for (int q = 0; q < kQualityPresetCount - 1; ++q) {
        GraphicsProfile t = p;
        apply_quality_preset(t, static_cast<QualityPreset>(q), docked, two_tick);
        // "auto" and the size it resolves to are the same choice: settings::resolve() hands the renderer the normalised preset, and
        // detection must still name Balanced there (rc4 logged preset=custom on a stock Balanced profile).
        const ResolutionPreset autos = docked ? ResolutionPreset::P1080 : ResolutionPreset::P720;
        const auto norm = [&](ResolutionPreset r) { return r == ResolutionPreset::Auto ? autos : r; };
        if (norm(t.resolution_preset) != norm(p.resolution_preset)) continue;
        if (p.resolution_preset == ResolutionPreset::Scale && std::fabs(t.resolution_scale - p.resolution_scale) > 1e-6) continue;
        // Performance accepts either 30 fps variant so a file written by a 2-tick build still reads as Performance.
        const bool fps_ok = t.fps_mode == p.fps_mode ||
                            (static_cast<QualityPreset>(q) == QualityPreset::Performance &&
                             p.fps_mode != FpsMode::Fps60 && t.fps_mode != FpsMode::Fps60);
        if (!fps_ok) continue;
        if (t.anisotropic == p.anisotropic && t.shadow_quality == p.shadow_quality && t.bloom == p.bloom &&
            t.post_processing == p.post_processing && t.msaa == p.msaa && t.lower_detail == p.lower_detail &&
            t.texture_detail == p.texture_detail)
            return static_cast<QualityPreset>(q);
    }
    return QualityPreset::Custom;
}

const char* to_string(QualityPreset q) {
    static const char* const n[] = {"performance", "balanced", "quality", "enhanced", "custom"};
    const int i = static_cast<int>(q);
    return i >= 0 && i < kQualityPresetCount ? n[i] : "custom";
}

const char* to_string(RendererBackend b) { return b == RendererBackend::Deko3d ? "deko3d" : "vulkan"; }

const char* to_string(GameLanguage l) {
    static const char* const names[] = {"auto", "english", "japanese", "german", "french",
                                        "spanish", "italian", "korean", "chinese_trad", "portuguese"};
    const int i = static_cast<int>(l);
    return i >= 0 && i < 10 ? names[i] : "auto";
}

GameLanguage game_language_from_switch(int c) {
    switch (c) {
        case 0: return GameLanguage::Japanese;
        case 1: case 12: return GameLanguage::English;
        case 2: case 13: return GameLanguage::French;
        case 3: return GameLanguage::German;
        case 4: return GameLanguage::Italian;
        case 5: case 14: return GameLanguage::Spanish;
        case 6: case 11: case 15: case 16: return GameLanguage::ChineseTrad;
        case 7: return GameLanguage::Korean;
        case 9: case 17: return GameLanguage::Portuguese;
        default: return GameLanguage::English;  // 8 Dutch, 10 Russian (no Xbox equivalent), unknown
    }
}

GameLanguage game_language_from_locale(const char* locale) {
    if (!locale) return GameLanguage::English;
    std::string l;
    for (const char* p = locale; *p && *p != '.' && *p != '@'; ++p)
        l += *p == '-' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    const std::string lang = l.substr(0, l.find('_'));
    if (lang == "ja") return GameLanguage::Japanese;
    if (lang == "de") return GameLanguage::German;
    if (lang == "fr") return GameLanguage::French;
    if (lang == "es") return GameLanguage::Spanish;
    if (lang == "it") return GameLanguage::Italian;
    if (lang == "ko") return GameLanguage::Korean;
    if (lang == "zh") return GameLanguage::ChineseTrad;
    if (lang == "pt") return GameLanguage::Portuguese;
    return GameLanguage::English;
}

GameLanguage host_game_language() {
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* v = std::getenv(name);
        if (v && *v) return game_language_from_locale(v);
    }
    return GameLanguage::English;
}

GameLanguage resolve_game_language(const General& g, int switch_language, const char* locale) {
    if (g.game_language != GameLanguage::Auto) return g.game_language;
    if (switch_language >= 0) return game_language_from_switch(switch_language);
    return locale ? game_language_from_locale(locale) : host_game_language();
}

uint32_t xbox_language_id(const General& g, int switch_language, const char* locale) {
    return static_cast<uint32_t>(resolve_game_language(g, switch_language, locale));
}

float texture_lod_bias(TextureDetail d) {
    switch (d) {
        case TextureDetail::Reduced: return 0.5f;
        case TextureDetail::Low: return 1.0f;
        default: return 0.0f;
    }
}

const char* to_string(TextureDetail d) {
    switch (d) {
        case TextureDetail::Reduced: return "reduced";
        case TextureDetail::Low: return "low";
        default: return "standard";
    }
}

const char* to_string(MsaaMode m) {
    switch (m) {
        case MsaaMode::Off: return "off";
        case MsaaMode::X2: return "2x";
        case MsaaMode::X4: return "4x";
    }
    return "off";
}
const char* to_string(FpsMode m) {
    switch (m) {
        case FpsMode::Fps60: return "60";
        case FpsMode::Present30: return "30_present";
        case FpsMode::TwoTick30: return "30_2tick";
    }
    return "60";
}

const char* to_string(OverclockProfile p) {
    switch (p) {
        case OverclockProfile::Off: return "off";
        case OverclockProfile::Mild: return "mild";
        case OverclockProfile::Boosted: return "boosted";
        case OverclockProfile::High: return "high";
    }
    return "off";
}

const std::vector<std::string>& chord_button_names() {
    // Canonical order: system buttons, shoulders, face buttons, sticks, d-pad (so the default reads "minus+r").
    static const std::vector<std::string> v = {"plus", "minus", "l",      "r",      "zl", "zr",   "a",    "b",
                                               "x",    "y",     "lstick", "rstick", "up", "down", "left", "right"};
    return v;
}

bool normalize_chord(const std::string& text, std::string* canonical) {
    const std::vector<std::string>& names = chord_button_names();
    std::vector<bool> used(names.size(), false);
    std::string tok;
    int count = 0;
    auto take = [&]() {
        if (tok.empty()) return false;
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == tok) {
                if (used[i]) return false;
                used[i] = true;
                ++count;
                tok.clear();
                return true;
            }
        return false;
    };
    for (char c : text) {
        if (c == ' ' || c == '\t') continue;
        if (c == '+') {
            if (!take()) return false;
            continue;
        }
        tok.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
        if (tok.size() > 8) return false;
    }
    if (!take() || count < 2 || count > 4) return false;
    if (used[0] && used[1]) return false;   // plus+minus is the hold-to-quit combo (src/platform/quit_policy.hpp), never a menu chord
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i)
        if (used[i]) out += (out.empty() ? "" : "+") + names[i];
    if (canonical) *canonical = out;
    return true;
}

const char* to_string(ProfileSelect p) {
    switch (p) {
        case ProfileSelect::Auto: return "auto";
        case ProfileSelect::Handheld: return "handheld";
        case ProfileSelect::Docked: return "docked";
    }
    return "auto";
}

namespace {

template <typename E, size_t N>
bool parse_enum(const std::string& s, const E (&all)[N], E& out) {
    for (E e : all)
        if (s == to_string(e)) { out = e; return true; }
    return false;
}
const ResolutionPreset kPresets[] = {ResolutionPreset::Auto, ResolutionPreset::P480, ResolutionPreset::P720,
                                     ResolutionPreset::P1080, ResolutionPreset::Scale};
const ShadowQuality kShadows[] = {ShadowQuality::Off, ShadowQuality::Low, ShadowQuality::Medium, ShadowQuality::High};
const ControllerLayout kLayouts[] = {ControllerLayout::XboxPosition, ControllerLayout::NintendoLabel};
const ControllerPreset kControllerPresets[] = {ControllerPreset::Switch, ControllerPreset::Xbox, ControllerPreset::Classic, ControllerPreset::Custom};
const SwitchButton kSwitchButtons[] = {SwitchButton::A, SwitchButton::B, SwitchButton::X, SwitchButton::Y, SwitchButton::L, SwitchButton::R,
                                       SwitchButton::ZL, SwitchButton::ZR, SwitchButton::Plus, SwitchButton::Minus, SwitchButton::LStick,
                                       SwitchButton::RStick};
const GameLanguage kGameLanguages[] = {GameLanguage::Auto, GameLanguage::English, GameLanguage::Japanese, GameLanguage::German,
                                       GameLanguage::French, GameLanguage::Spanish, GameLanguage::Italian, GameLanguage::Korean,
                                       GameLanguage::ChineseTrad, GameLanguage::Portuguese};
const RendererBackend kRenderers[] = {RendererBackend::Vulkan, RendererBackend::Deko3d};
const ProfileSelect kSelects[] = {ProfileSelect::Auto, ProfileSelect::Handheld, ProfileSelect::Docked};
const MsaaMode kMsaaModes[] = {MsaaMode::Off, MsaaMode::X2, MsaaMode::X4};
const TextureDetail kTextureDetails[] = {TextureDetail::Standard, TextureDetail::Reduced, TextureDetail::Low};
const OverclockProfile kOverclockProfiles[] = {OverclockProfile::Off, OverclockProfile::Mild, OverclockProfile::Boosted, OverclockProfile::High};
const FpsMode kFpsModes[] = {FpsMode::Fps60, FpsMode::Present30, FpsMode::TwoTick30};

// ---- reading with validation ------------------------------------------------------------------

struct Reader {
    const Document& doc;
    Diagnostics& diag;
    std::vector<std::string> seen;  // "table.key" consumed

    void warn(const std::string& table, const std::string& key, int line, const std::string& msg) {
        diag.warnings.push_back("[" + table + "] " + key + " (line " + std::to_string(line) + "): " + msg);
    }
    const Value* find(const std::string& table, const std::string& key) {
        auto t = doc.tables.find(table);
        if (t == doc.tables.end()) return nullptr;
        auto k = t->second.find(key);
        if (k == t->second.end()) return nullptr;
        seen.push_back(table + "." + key);
        return &k->second;
    }
    void boolean(const std::string& t, const std::string& k, bool& out) {
        const Value* v = find(t, k);
        if (!v) return;
        if (v->type != Value::Type::Bool) return warn(t, k, v->line, "expected true/false, using default");
        out = v->b;
    }
    void integer_in(const std::string& t, const std::string& k, int& out, int lo, int hi) {
        const Value* v = find(t, k);
        if (!v) return;
        if (v->type != Value::Type::Int) return warn(t, k, v->line, "expected an integer, using default");
        long long n = v->i;
        if (n < lo || n > hi) {
            warn(t, k, v->line, "out of range " + std::to_string(lo) + ".." + std::to_string(hi) + ", clamped");
            n = std::min<long long>(hi, std::max<long long>(lo, n));
        }
        out = static_cast<int>(n);
    }
    void one_of(const std::string& t, const std::string& k, int& out, const std::vector<int>& allowed) {
        const Value* v = find(t, k);
        if (!v) return;
        if (v->type != Value::Type::Int) return warn(t, k, v->line, "expected an integer, using default");
        for (int a : allowed)
            if (v->i == a) { out = a; return; }
        warn(t, k, v->line, "not an allowed value, using default");
    }
    void real_in(const std::string& t, const std::string& k, double& out, double lo, double hi) {
        const Value* v = find(t, k);
        if (!v) return;
        double d;
        if (v->type == Value::Type::Float) d = v->f;
        else if (v->type == Value::Type::Int) d = static_cast<double>(v->i);
        else return warn(t, k, v->line, "expected a number, using default");
        if (!(d >= lo && d <= hi)) {
            warn(t, k, v->line, "out of range, clamped");
            d = std::isnan(d) ? out : std::min(hi, std::max(lo, d));
        }
        out = d;
    }
    template <typename E, size_t N>
    void enumeration(const std::string& t, const std::string& k, E& out, const E (&all)[N]) {
        const Value* v = find(t, k);
        if (!v) return;
        E e;
        if (v->type != Value::Type::String || !parse_enum(v->s, all, e))
            return warn(t, k, v->line, "unknown choice, using default");
        out = e;
    }
    void string(const std::string& t, const std::string& k, std::string& out) {
        const Value* v = find(t, k);
        if (!v) return;
        if (v->type != Value::Type::String) return warn(t, k, v->line, "expected a string, using default");
        out = v->s;
    }
};

// ---- key registry ------------------------------------------------------------------------------
// One table says, for every settings.toml key, how it is read (validated, with the warning wording) and how it is written (the
// comment above it and the value format). load_from_string() and to_toml() both walk it, so a key is declared once instead of
// in a reader and again in a writer. A Field is bound to one record type O (General, Input, ..., GraphicsProfile); a Section
// binds a list of Fields to the record inside Settings and to its [table] name. Order matters: it is the order of the file and
// of the warnings. Keys with extra rules (the chord, the legacy layout and [controls], fps_cap, the overclock guard) use
// make_field()'s custom read/write hooks.

std::string num(double d) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", d);
    return buf;
}

template <class O>
struct Field {
    std::function<void(Reader&, const char* table, O&)> read;  // empty: written only
    std::function<void(std::ostream&, const O&)> write;
};

template <class O>
Field<O> make_field(std::function<void(Reader&, const char*, O&)> read, std::function<void(std::ostream&, const O&)> write) {
    return {std::move(read), std::move(write)};
}

template <class O>
Field<O> f_bool(std::string key, std::string comment, bool O::*m) {
    return {[key, m](Reader& r, const char* t, O& o) { r.boolean(t, key, o.*m); },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << (o.*m ? "true" : "false") << "\n"; }};
}
template <class O>
Field<O> f_int(std::string key, std::string comment, int O::*m, int lo, int hi) {
    return {[key, m, lo, hi](Reader& r, const char* t, O& o) { r.integer_in(t, key, o.*m, lo, hi); },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << o.*m << "\n"; }};
}
template <class O>
Field<O> f_one_of(std::string key, std::string comment, int O::*m, std::initializer_list<int> allowed) {
    const std::vector<int> ok(allowed);
    return {[key, m, ok](Reader& r, const char* t, O& o) {
                r.one_of(t, key, o.*m, ok);
            },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << o.*m << "\n"; }};
}
template <class O>
Field<O> f_real(std::string key, std::string comment, double O::*m, double lo, double hi) {
    return {[key, m, lo, hi](Reader& r, const char* t, O& o) { r.real_in(t, key, o.*m, lo, hi); },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << num(o.*m) << "\n"; }};
}
template <class O>
Field<O> f_text(std::string key, std::string comment, std::string O::*m) {
    return {[key, m](Reader& r, const char* t, O& o) { r.string(t, key, o.*m); },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << toml_lite::quote(o.*m) << "\n"; }};
}
template <class O, typename E, size_t N>
Field<O> f_enum(std::string key, std::string comment, E O::*m, const E (&all)[N]) {
    return {[key, m, &all](Reader& r, const char* t, O& o) { r.enumeration(t, key, o.*m, all); },
            [key, comment, m](std::ostream& os, const O& o) { os << comment << key << " = " << toml_lite::quote(to_string(o.*m)) << "\n"; }};
}

struct Section {
    const char* name;
    std::function<void(Reader&, Settings&)> read;
    std::function<void(std::ostream&, const Settings&)> write;  // "[name]", its comments, its keys, a blank line
};

template <class O>
void read_fields(Reader& r, const char* table, const std::vector<Field<O>>& fields, O& o) {
    for (const Field<O>& f : fields)
        if (f.read) f.read(r, table, o);
}
template <class O>
void write_fields(std::ostream& os, const std::vector<Field<O>>& fields, const O& o) {
    for (const Field<O>& f : fields) f.write(os, o);
}

template <class O>
Section make_section(const char* name, std::string head, O Settings::*sub, std::vector<Field<O>> fields) {
    // Built member by member rather than as a braced return: GCC 15 at -O2 -g reports the aggregate temporary of the
    // braced form as uninitialized (a false positive on the std::function members).
    Section sec{name, {}, {}};
    sec.read = [name, sub, fields](Reader& r, Settings& s) { read_fields(r, name, fields, s.*sub); };
    sec.write = [name, head, sub, fields](std::ostream& os, const Settings& s) {
        os << "[" << name << "]\n" << head;
        write_fields(os, fields, s.*sub);
        os << "\n";
    };
    return sec;
}

const std::vector<Field<GraphicsProfile>>& profile_fields() {
    using P = GraphicsProfile;
    static const std::vector<Field<P>> fields = {
        f_enum<P>("resolution_preset", "# resolution_preset: auto (720p handheld / 1080p docked), 480p, 720p, 1080p, scale\n", &P::resolution_preset, kPresets),
        f_real<P>("resolution_scale", "# resolution_scale: used only when preset = \"scale\". Internal height = 480 * scale (0.5 - 4.5).\n", &P::resolution_scale, 0.5, 4.5),
        f_one_of<P>("anisotropic", "# anisotropic: texture filtering, 1 (off), 2, 4, 8 or 16\n", &P::anisotropic, {1, 2, 4, 8, 16}),
        f_enum<P>("shadow_quality",
                  "# shadow_quality: off draws no shadows; low, medium and high draw the game's shadow maps (one level in this build).\n"
                  "# The menu shows it as Shadows off/on.\n",
                  &P::shadow_quality, kShadows),
        f_bool<P>("bloom", "# bloom / post_processing: no effect in this build (not in the menu); kept so files keep loading\n", &P::bloom),
        f_bool<P>("post_processing", "", &P::post_processing),
        f_bool<P>("widescreen", "# widescreen: 16:9 view instead of the original 4:3\n", &P::widescreen),
        make_field<P>(
            [](Reader& r, const char* t, P& p) {
                if (r.find(t, "fps_mode")) {
                    r.enumeration(t, "fps_mode", p.fps_mode, kFpsModes);
                    if (const Value* v = r.find(t, "fps_cap"))
                        r.warn(t, "fps_cap", v->line, "replaced by fps_mode in version 3, ignored");
                } else if (const Value* v = r.find(t, "fps_cap")) {
                    // A file with no or a newer config_version (no migration ran) may still carry the version 2 key.
                    if (v->type == Value::Type::Int && (v->i == 30 || v->i == 60)) {
                        p.fps_mode = v->i == 60 ? FpsMode::Fps60 : FpsMode::Present30;
                        r.warn(t, "fps_cap", v->line, "version 2 key, read as fps_mode \"" + std::string(to_string(p.fps_mode)) + "\"");
                    } else {
                        r.warn(t, "fps_cap", v->line, "not an allowed value, using default");
                    }
                }
            },
            [](std::ostream& os, const P& p) {
                os << "# fps_mode: \"60\" (default); \"30_2tick\" = 30 fps at full game speed using the game's own 2-tick mode (lowers the\n"
                   << "#   per-second render cost; only if this build supports it); \"30_present\" = present cap only: shows every second\n"
                   << "#   frame while the game still runs 60 ticks per second, so it does NOT reduce CPU load or fix slowdown.\n"
                   << "fps_mode = " << toml_lite::quote(to_string(p.fps_mode)) << "\n";
            }),
        f_bool<P>("vsync", "# vsync: no effect in this build, the display always waits for the refresh (not in the menu); kept so files keep loading\n", &P::vsync),
        f_enum<P>("msaa", "# msaa: anti-aliasing, \"off\", \"2x\" or \"4x\" (bandwidth heavy on the Switch GPU; the first change recompiles pipelines)\n", &P::msaa, kMsaaModes),
        f_bool<P>("lower_detail", "# lower_detail: no effect in this build (not in the menu); kept so files keep loading\n", &P::lower_detail),
        f_enum<P>("texture_detail",
                  "# texture_detail: standard, reduced (+0.5 mip level) or low (+1 mip level) on mipmapped textures; less texture bandwidth,\n"
                  "#   softer distant detail. No preset sets it (the saving is not measured on a console yet); it is a file-only knob.\n",
                  &P::texture_detail, kTextureDetails),
        f_bool<P>("upscaling",
                  "# upscaling: FSR 1 upscaler (AMD FidelityFX) from the render size to the screen, sharper than plain scaling; used only\n"
                  "#   while this profile is on the Performance preset (off otherwise). Off by default.\n",
                  &P::upscaling),
        f_bool<P>("movie_upscaling",
                  "# movie_upscaling: FSR 1 on the game's movies (720x480 cutscenes) when they are scaled up to the screen, any preset;\n"
                  "#   the rest of the game is unchanged. On by default.\n",
                  &P::movie_upscaling),
        f_bool<P>("stable30",
                  "# stable30: Stable 30. While gameplay frames miss the 30 fps slot the renderer lowers its own quality step by step\n"
                  "#   (render scale, MSAA, shadow filter, sub-native scale with FSR 1, texture filtering) and restores it when there is\n"
                  "#   headroom. The game itself is untouched. Off by default.\n",
                  &P::stable30),
        f_bool<P>("even30",
                  "# even30: Even 30 pacing. One scheduler decides at every display refresh whether to show a new frame; while the game\n"
                  "#   itself runs at 30 each frame stays for exactly two refreshes. EXPERIMENTAL. Off by default.\n",
                  &P::even30),
    };
    return fields;
}

Section profile_section(const char* name, GraphicsProfile Settings::*sub, const char* blurb, bool docked) {
    Section sec{name, {}, {}};   // member by member, as make_section()
    sec.read = [name, sub](Reader& r, Settings& s) { read_fields(r, name, profile_fields(), s.*sub); };
    sec.write = [name, sub, blurb, docked](std::ostream& os, const Settings& s) {
        const GraphicsProfile& p = s.*sub;
        os << "[" << name << "]\n# " << blurb << "\n"
           << "# Quality preset these values match (not a key; the menu bundles keys into Performance, Balanced, Quality, Enhanced and\n"
           << "# shows Custom when they match none): " << to_string(detect_quality_preset(p, docked, false)) << "\n";
        write_fields(os, profile_fields(), p);
        os << "\n";
    };
    return sec;
}

const std::vector<Section>& sections() {
    static const std::vector<Section> all = [] {
        using G = General;
        using I = Input;
        std::vector<Section> v;
        v.push_back(make_section<G>(
            "general", "", &Settings::general,
            {f_text<G>("language", "# language: \"auto\" follows the console language\n", &G::language),
             f_enum<G>("game_language",
                       "# game_language: language the game runs in: auto (Switch system language), english, japanese, german, french,\n"
                       "# spanish, italian, korean, chinese_trad, portuguese. Applies after a restart. If the disc lacks the language the\n"
                       "# game uses its own default.\n",
                       &G::game_language, kGameLanguages),
             f_enum<G>("renderer",
                       "# renderer: vulkan (default) or deko3d (native Switch backend, EXPERIMENTAL). Applies after a restart; falls back to\n"
                       "# vulkan by itself if deko3d fails to start or crashes before the first game frame. NGB_GFX_BACKEND overrides it.\n",
                       &G::renderer, kRenderers),
             f_enum<G>("profile_select", "# profile_select: auto (follow docked/handheld), handheld or docked (force one profile)\n", &G::profile_select, kSelects),
             f_bool<G>("performance_overlay", "# performance_overlay: show fps / frame time on screen\n", &G::performance_overlay),
             f_bool<G>("overlay_large_text", "# overlay_large_text / overlay_high_contrast: readability of the in-game menu\n", &G::overlay_large_text),
             f_bool<G>("overlay_high_contrast", "", &G::overlay_high_contrast),
             make_field<G>(
                 [](Reader& r, const char* t, G& g) {
                     if (const Value* v = r.find(t, "overlay_chord")) {
                         std::string c;
                         if (v->type != Value::Type::String) r.warn(t, "overlay_chord", v->line, "expected a string, using default");
                         else if (v->s.empty()) g.overlay_chord.clear();
                         else if (normalize_chord(v->s, &c)) g.overlay_chord = c;
                         else r.warn(t, "overlay_chord", v->line,
                                     "needs 2-4 different buttons from: plus minus l r zl zr a b x y lstick rstick up down left right (not plus and minus together: that is the quit hold); using default");
                     }
                 },
                 [](std::ostream& os, const G& g) {
                     os << "# overlay_chord: buttons held together to open the in-game menu (2-4 of: plus minus l r zl zr a b x y lstick\n"
                        << "#   rstick up down left right, joined by +; not plus and minus together, that pair is the hold-to-quit combo). Holding it for\n"
                        << "#   0.5 s opens the menu. Leave it commented out for the default, " << kDefaultOverlayChord << ".\n"
                        << (g.overlay_chord.empty() ? "# overlay_chord = " + toml_lite::quote(kDefaultOverlayChord)
                                                    : "overlay_chord = " + toml_lite::quote(g.overlay_chord))
                        << "\n";
                 }),
             f_bool<G>("hud", "# hud: no effect in this build (the game's own HUD cannot be switched off without patching it; not in the menu); kept so files keep loading\n", &G::hud),
             f_bool<G>("frame_time_hud",
                       "# frame_time_hud: small on-screen frame-time graph with the average and an over-budget warning. It only shows; it never\n"
                       "#   changes a setting (no automatic switching).\n",
                       &G::frame_time_hud),
             f_bool<G>("show_boot_details",
                       "# show_boot_details: the start shows a plain black screen. true draws the full boot screen (steps, progress, elapsed\n"
                       "#   time) from the start; you can also hold Y while the game starts. boot_text_after_s (1 - 120): seconds without a\n"
                       "#   game picture before one small line (\"Loading game data...\") appears at the bottom.\n",
                       &G::show_boot_details),
             f_int<G>("boot_text_after_s", "", &G::boot_text_after_s, 1, 120),
             f_bool<G>("skip_intro",
                       "# skip_intro: press Start for you twice during the game's notice screens and intro movie, so the title screen comes\n"
                       "#   in about 13 s instead of about 58 s. It only sends controller input; the game is not changed. Off by default.\n",
                       &G::skip_intro),
             f_bool<G>("profile",
                       "# profile: sample where the game spends its time and write PROF/HOT/WORST lines to logs/diag-NNN.txt (counters and code\n"
                       "#   offsets only). profile_hz (20 - 2000) is the sampling rate. A file named `profile` next to the NRO also turns it on.\n",
                       &G::profile),
             f_int<G>("profile_hz", "", &G::profile_hz, 20, 2000)}));
        v.push_back(make_section<I>(
            "input", "", &Settings::input,
            {make_field<I>(
                 [](Reader& r, const char* t, I& in) {
                     r.enumeration(t, "layout", in.layout, kLayouts);  // legacy: read so old files raise no warning
                     in.layout_preset = in.layout == ControllerLayout::NintendoLabel ? ControllerPreset::Switch : ControllerPreset::Xbox;
                     r.enumeration(t, "layout_preset", in.layout_preset, kControllerPresets);
                     in.layout = in.layout_preset == ControllerPreset::Switch ? ControllerLayout::NintendoLabel : ControllerLayout::XboxPosition;
                     // [controls] is read here, with the preset it belongs to: one Switch button name per Xbox input. A bad name, or a
                     // table that is not a permutation (an input without a button, or a button used twice), is replaced as a whole by
                     // the default so the pad is never half-mapped.
                     ControlMap m;
                     bool any = false, bad = false;
                     for (int i = 0; i < kControlCount; ++i) {
                         const Value* v = r.find("controls", kXboxNames[i]);
                         if (!v) continue;
                         any = true;
                         SwitchButton b;
                         if (v->type != Value::Type::String || !parse_enum(v->s, kSwitchButtons, b)) {
                             r.warn("controls", kXboxNames[i], v->line, "unknown Switch button, the whole [controls] table is ignored");
                             bad = true;
                             continue;
                         }
                         m.src[static_cast<std::size_t>(i)] = b;
                     }
                     std::string why;
                     if (bad) {
                         m = ControlMap();
                     } else if (any && !control_map_valid(m, &why)) {
                         r.diag.warnings.push_back("[controls]: " + why + ", the table is ignored and the Xbox layout is used for Custom");
                         m = ControlMap();
                     }
                     in.custom = m;
                 },
                 [](std::ostream& os, const I& in) {
                     os << "# layout_preset: switch (Nintendo labels: Switch A/B/X/Y act as the same-named Xbox buttons), xbox (original Xbox\n"
                        << "#   positions, the default: Switch B = Xbox A at the bottom, A = B at the right, Y = X at the left, X = Y at the top),\n"
                        << "#   classic (Xbox positions, triggers on L/R and Black/White on ZL/ZR) or custom (the [controls] table below).\n"
                        << "#   Black/White sit on L/R in switch and xbox. The menu chord (Minus+R by default) is read before any mapping and\n"
                        << "#   cannot be remapped away.\n"
                        << "layout_preset = " << toml_lite::quote(to_string(in.layout_preset)) << "\n";
                 }),
             f_real<I>("deadzone_left", "# deadzone_left / deadzone_right: stick dead zone as a fraction of full travel (0.0 - 0.9)\n", &I::deadzone_left, 0.0, 0.9),
             f_real<I>("deadzone_right", "", &I::deadzone_right, 0.0, 0.9),
             f_int<I>("rumble_strength", "# rumble_strength: 0 (off) to 100\n", &I::rumble_strength, 0, 100),
             f_int<I>("camera_sensitivity", "# camera_sensitivity: percent of the game's own camera speed (25 - 200)\n", &I::camera_sensitivity, 25, 200),
             f_bool<I>("invert_camera_y", "# invert_camera_y: invert the vertical camera axis\n", &I::invert_camera_y)}));
        // Read together with layout_preset above (the order of the warnings); this entry only writes the table.
        v.push_back(make_section<I>(
            "controls",
            "# Used when layout_preset = \"custom\". Each Xbox input names the Switch button that drives it: a b x y l r zl zr plus\n"
            "# minus lstick rstick. Every Switch button must be used exactly once (a swap, never a copy); otherwise the whole table\n"
            "# is ignored with a warning. The D-pad is fixed.\n",
            &Settings::input,
            {make_field<I>(nullptr, [](std::ostream& os, const I& in) {
                for (int i = 0; i < kControlCount; ++i)
                    os << kXboxNames[i] << " = " << toml_lite::quote(kSwitchNames[static_cast<int>(in.custom.src[static_cast<std::size_t>(i)])]) << "\n";
            })}));
        using A = Audio;
        v.push_back(make_section<A>(
            "audio", "", &Settings::audio,
            {f_int<A>("master_volume", "# master_volume: percent (0 - 100) of the console volume; output is stereo (fixed, audout has no 5.1)\n", &A::master_volume, 0, 100),
             f_bool<A>("room_reverb", "# room_reverb: the room echo the original console adds to 3D sounds (footsteps, enemies, ambience); off by default\n", &A::room_reverb)}));
        using C = Cheats;
        v.push_back(make_section<C>(
            "cheats",
            "# Cheats are off at every launch (the master switch is never saved). The patch table is your own cheats.toml next to this file.\n",
            &Settings::cheats,
            {f_bool<C>("block_saves", "# block_saves: while a cheat has been active in a session, the game's save writes are refused so cheats never reach your saves\n", &C::block_saves),
             f_text<C>("rows", "# rows: the cheats you switched on, by id, comma-separated; they apply when you turn the master switch on\n", &C::rows)}));
        using OC = Overclock;
        v.push_back(make_section<OC>(
            "overclock",
            "# Optional and OFF by default. The game never changes clocks unless you chose a profile and ticked remember. The in-game menu (Performance page) can\n"
            "# apply a small overclock, Mild or Boosted, when you select it; it is restored to stock on exit, crash and sleep.\n"
            "# More heat, shorter battery life, possible instability. remember: keep your choice in this file (it is kept\n"
            "# and applied the next time the game starts; hold L+R+Minus at launch to skip once). profile (off, mild, boosted, high) is read only when remember = true.\n",
            &Settings::overclock,
            {f_bool<OC>("remember", "", &OC::remember),
             make_field<OC>(
                 [](Reader& r, const char* t, OC& oc) {
                     r.enumeration(t, "profile", oc.profile, kOverclockProfiles);
                     if (!oc.remember) oc.profile = OverclockProfile::Off;  // a profile in the file without 'remember' is ignored
                 },
                 [](std::ostream& os, const OC& oc) {
                     os << "profile = " << toml_lite::quote(to_string(oc.remember ? oc.profile : OverclockProfile::Off)) << "\n";
                 })}));
        v.push_back(profile_section("docked", &Settings::docked, "Used when the console is docked (TV).", true));
        v.push_back(profile_section("handheld", &Settings::handheld, "Used in handheld / tabletop mode.", false));
        return v;
    }();
    return all;
}

// ---- migration ---------------------------------------------------------------------------------
// Each step upgrades a parsed document from version N to N+1 in place.

// v1 (prototype format) had one shared [graphics] table with integer keys. v2 splits it into
// per-mode [docked]/[handheld] tables with named choices.
void migrate_1_to_2(Document& doc, Diagnostics& d) {
    auto g = doc.tables.find("graphics");
    if (g != doc.tables.end()) {
        Table out;
        auto get = [&](const char* k) -> const Value* {
            auto it = g->second.find(k);
            return it == g->second.end() ? nullptr : &it->second;
        };
        if (const Value* v = get("internal_resolution"); v && v->type == Value::Type::Int) {
            Value s; s.type = Value::Type::String; s.line = v->line;
            switch (v->i) {
                case 480: s.s = "480p"; break;
                case 720: s.s = "720p"; break;
                case 1080: s.s = "1080p"; break;
                default: s.s = "auto"; d.warnings.push_back("migration: internal_resolution had an unknown value, using auto");
            }
            out["resolution_preset"] = s;
        }
        if (const Value* v = get("aniso")) out["anisotropic"] = *v;
        if (const Value* v = get("shadows"); v && v->type == Value::Type::Int) {
            static const char* names[] = {"off", "low", "medium", "high"};
            Value s; s.type = Value::Type::String; s.line = v->line;
            s.s = (v->i >= 0 && v->i <= 3) ? names[v->i] : "medium";
            out["shadow_quality"] = s;
        }
        if (const Value* v = get("bloom")) out["bloom"] = *v;
        if (const Value* v = get("fps_limit")) out["fps_cap"] = *v;
        if (const Value* v = get("vsync")) out["vsync"] = *v;
        doc.tables["docked"] = out;
        doc.tables["handheld"] = out;
        doc.tables.erase("graphics");
        d.warnings.push_back("migration 1->2: [graphics] copied into [docked] and [handheld]");
    }
}

// v3 replaces the per-profile fps_cap (30/60, where 30 was a present-only cap) with fps_mode, which also names the
// game's 2-tick mode (ADR 0004). fps_cap 60 -> "60", 30 -> "30_present" (same behaviour as before; the user must pick
// "30_2tick" explicitly, since it needs build support). Any other value falls back to the default with a warning.
// The overlay keys added in v3 ([general] overlay_*) have defaults and need no migration.
void migrate_2_to_3(Document& doc, Diagnostics& d) {
    for (const char* name : {"docked", "handheld"}) {
        auto t = doc.tables.find(name);
        if (t == doc.tables.end()) continue;
        auto k = t->second.find("fps_cap");
        if (k == t->second.end()) continue;
        const Value old = k->second;
        t->second.erase(k);
        if (t->second.count("fps_mode")) continue;  // already has the new key: keep it, drop the old one
        if (old.type == Value::Type::Int && (old.i == 30 || old.i == 60)) {
            Value s; s.type = Value::Type::String; s.line = old.line;
            s.s = old.i == 60 ? "60" : "30_present";
            t->second["fps_mode"] = s;
        } else {
            d.warnings.push_back(std::string("[") + name + "] fps_cap (line " + std::to_string(old.line) +
                                 "): not an allowed value, using default");
        }
    }
}

// v4 adds keys only ([general] hud, [input] camera_sensitivity / invert_camera_y, [audio] master_volume, per-profile msaa /
// lower_detail); every one has a default, so the step changes nothing in the document.
void migrate_3_to_4(Document&, Diagnostics&) {}
// v5 adds [general] game_language (default "auto"); nothing to rewrite.
void migrate_4_to_5(Document&, Diagnostics&) {}

// v6 (ADR 0029) adds [input] layout_preset, the [controls] table and [general] frame_time_hud. The old two-way `layout` key becomes the
// preset: nintendo_label -> "switch"; xbox_position (or absent) keeps the default "xbox". The old key is no longer written.
void migrate_5_to_6(Document& doc, Diagnostics& d) {
    auto t = doc.tables.find("input");
    if (t == doc.tables.end() || t->second.count("layout_preset")) return;
    auto k = t->second.find("layout");
    if (k == t->second.end()) return;
    if (k->second.type == Value::Type::String && k->second.s == "nintendo_label") {
        Value v; v.type = Value::Type::String; v.line = k->second.line; v.s = "switch";
        t->second["layout_preset"] = v;
        d.warnings.push_back("migration 5->6: layout nintendo_label is now layout_preset \"switch\"");
    }
}

// v7 adds the [overclock] table (remember, profile). Both have defaults (off, off), so a v6 file loads with the overclock Off;
// nothing to rewrite.
void migrate_6_to_7(Document&, Diagnostics&) {}

// v8 adds the per-profile key texture_detail (default "standard", no LOD bias); nothing to rewrite.
void migrate_7_to_8(Document&, Diagnostics&) {}

// v9 adds [general] show_boot_details (default false) and boot_text_after_s (default 8); nothing to rewrite.
void migrate_8_to_9(Document&, Diagnostics&) {}

// v10 adds [general] skip_intro (default false); nothing to rewrite.
void migrate_9_to_10(Document&, Diagnostics&) {}

// v11 adds [general] profile (default false) and profile_hz (default 500); nothing to rewrite.
void migrate_10_to_11(Document&, Diagnostics&) {}

// v12 adds [audio] room_reverb (default false, ADR 0047); nothing to rewrite.
void migrate_11_to_12(Document&, Diagnostics&) {}

// v13 adds the per-profile key upscaling (default false: the FSR1 upscaler, Performance preset only); nothing to rewrite.
void migrate_12_to_13(Document&, Diagnostics&) {}
// v14 adds the per-profile key movie_upscaling (default true: FSR1 on movie frames); nothing to rewrite.
void migrate_13_to_14(Document&, Diagnostics&) {}
// v15 changes the Balanced handheld bundle's anisotropic from 2 to 4 (per-preset texture filtering). The document is
// not rewritten; after the keys are read, a profile that was exactly a preset under the v14 bundles is moved to that
// preset's v15 anisotropy (presets_v15_aniso), so a stock Balanced handheld profile stays Balanced, not Custom.
void migrate_14_to_15(Document&, Diagnostics&) {}
// v16 adds the per-profile key stable30 (default false: the Stable 30 adaptive-quality mode); nothing to rewrite.
void migrate_15_to_16(Document&, Diagnostics&) {}
// v17 adds the per-profile key even30 (default false: the presentation scheduler, EXPERIMENTAL); nothing to rewrite.
void migrate_16_to_17(Document&, Diagnostics&) {}
// v18 adds [general] renderer (default "vulkan", RC13 Renderer row); nothing to rewrite.
void migrate_17_to_18(Document&, Diagnostics&) {}
// v19 adds [cheats] block_saves (default true) and rows (default empty); the master switch is never stored. Nothing to rewrite.
void migrate_18_to_19(Document&, Diagnostics&) {}

// The anisotropic value each preset had before v15 [preset][docked], where it differs from kBundles (0: unchanged).
constexpr int kAnisoBeforeV15[kQualityPresetCount - 1][2] = {{0, 0}, {2, 0}, {0, 0}, {0, 0}};
void presets_v15_aniso(GraphicsProfile& p, bool docked) {
    for (int q = 0; q < kQualityPresetCount - 1; ++q) {
        const int old = kAnisoBeforeV15[q][docked ? 1 : 0];
        if (!old || p.anisotropic != old) continue;
        GraphicsProfile t = p;
        apply_quality_preset(t, static_cast<QualityPreset>(q), docked, false);
        const int now = t.anisotropic;
        t = p;
        t.anisotropic = now;
        // Either fps variant of a preset counts (detection accepts both 30 fps modes for Performance).
        if (detect_quality_preset(t, docked, false) == static_cast<QualityPreset>(q) ||
            detect_quality_preset(t, docked, true) == static_cast<QualityPreset>(q)) {
            p.anisotropic = now;
            return;
        }
    }
}

using Migration = std::function<void(Document&, Diagnostics&)>;
const Migration kMigrations[] = {nullptr /*0*/, migrate_1_to_2 /*1->2*/, migrate_2_to_3 /*2->3*/, migrate_3_to_4 /*3->4*/, migrate_4_to_5 /*4->5*/, migrate_5_to_6 /*5->6*/, migrate_6_to_7 /*6->7*/, migrate_7_to_8 /*7->8*/, migrate_8_to_9 /*8->9*/, migrate_9_to_10 /*9->10*/, migrate_10_to_11 /*10->11*/, migrate_11_to_12 /*11->12*/, migrate_12_to_13 /*12->13*/, migrate_13_to_14 /*13->14*/, migrate_14_to_15 /*14->15*/, migrate_15_to_16 /*15->16*/, migrate_16_to_17 /*16->17*/, migrate_17_to_18 /*17->18*/, migrate_18_to_19 /*18->19*/};
static_assert(sizeof(kMigrations) / sizeof(kMigrations[0]) == kConfigVersion, "one migration per version step");

const char* kKnownTables[] = {"", "general", "input", "controls", "audio", "overclock", "cheats", "docked", "handheld"};

}  // namespace

// ---- load --------------------------------------------------------------------------------------

LoadResult load_from_string(const std::string& text) {
    LoadResult res;
    toml_lite::ParseResult pr = toml_lite::parse(text);
    if (!pr.ok) {
        res.diag.error = pr.error;
        return res;  // defaults
    }
    Document& doc = pr.doc;
    Diagnostics& d = res.diag;

    if (const Value* v = [&]() -> const Value* {
            auto it = doc.root().find("config_version");
            return it == doc.root().end() ? nullptr : &it->second;
        }()) {
        // Clamp before narrowing: a huge value must read as "newer than supported", never wrap to a
        // negative int that would index kMigrations out of bounds.
        if (v->type == Value::Type::Int && v->i >= 1)
            d.file_version = static_cast<int>(std::min<long long>(v->i, std::numeric_limits<int>::max()));
        else d.warnings.push_back("config_version is not a positive integer, assuming current");
    } else {
        d.warnings.push_back("config_version missing, assuming " + std::to_string(kConfigVersion));
    }
    if (d.file_version == 0) d.file_version = kConfigVersion;

    if (d.file_version > kConfigVersion) {
        d.newer_than_supported = true;
        d.warnings.push_back("file is version " + std::to_string(d.file_version) +
                             ", newer than supported " + std::to_string(kConfigVersion) +
                             "; reading known keys, file will not be overwritten by default");
    } else {
        for (int v = d.file_version; v < kConfigVersion; ++v) {
            kMigrations[v](doc, d);
            d.migrated = true;
        }
    }

    Reader r{doc, d, {}};
    Settings& s = res.settings;
    for (const Section& sec : sections()) sec.read(r, s);
    if (d.file_version < 15) {   // v15 per-preset texture filtering: a stock preset profile keeps its preset
        presets_v15_aniso(s.docked, true);
        presets_v15_aniso(s.handheld, false);
    }

    for (const auto& [tname, table] : doc.tables) {
        bool known = false;
        for (const char* k : kKnownTables) known |= (tname == k);
        if (!known) {
            d.warnings.push_back("unknown table [" + tname + "] ignored");
            continue;
        }
        for (const auto& [key, val] : table) {
            if (tname.empty() && key == "config_version") continue;
            std::string id = tname + "." + key;
            if (std::find(r.seen.begin(), r.seen.end(), id) == r.seen.end())
                d.warnings.push_back("unknown key '" + key + "' in [" + tname + "] (line " +
                                     std::to_string(val.line) + ") ignored");
        }
    }
    return res;
}

namespace {
bool file_exists(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0;
}
bool read_all(const std::string& p, std::string* out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return !in.bad();
}
bool posix_write(const std::string& path, const std::string& data) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = std::fflush(f) == 0 && ok;
    ok = ::fsync(fileno(f)) == 0 && ok;
    ok = std::fclose(f) == 0 && ok;
    return ok;
}
bool posix_rename(const std::string& a, const std::string& b) { return std::rename(a.c_str(), b.c_str()) == 0; }
bool posix_remove(const std::string& p) { return std::remove(p.c_str()) == 0; }

// Same states as platform::recover_save. Returns a note for the diagnostics, or an empty string.
std::string recover_file(const std::string& path) {
    const std::string tmp = path + ".tmp", bak = path + ".bak";
    detail::FileOps& ops = detail::file_ops();
    if (file_exists(path)) {
        if (file_exists(tmp) && ops.remove_file(tmp)) return "removed '" + tmp + "' left by an interrupted save";
        return std::string();
    }
    if (file_exists(bak)) {
        // Cut between "path -> bak" and "tmp -> path": tmp was complete and verified before the first rename.
        if (file_exists(tmp) && ops.rename_file(tmp, path)) return "interrupted save completed from '" + tmp + "'";
        if (ops.rename_file(bak, path)) return "interrupted save: previous settings restored from '" + bak + "'";
        return "interrupted save: could not restore '" + bak + "'";
    }
    if (file_exists(tmp) && ops.remove_file(tmp)) return "removed '" + tmp + "' left by an interrupted first save";
    return std::string();
}
}  // namespace

namespace detail {
FileOps& file_ops() {
    static FileOps ops{posix_write, posix_rename, posix_remove};
    return ops;
}
}  // namespace detail

LoadResult load_from_file(const std::string& path) {
    const std::string note = recover_file(path);
    std::string text;
    if (!read_all(path, &text)) {
        LoadResult res;
        if (!note.empty()) res.diag.warnings.push_back(note);
        res.diag.warnings.push_back("no settings file at '" + path + "', using defaults");
        return res;
    }
    LoadResult res = load_from_string(text);
    if (!note.empty()) res.diag.warnings.insert(res.diag.warnings.begin(), note);
    return res;
}

// ---- save --------------------------------------------------------------------------------------

std::string to_toml(const Settings& s) {
    std::ostringstream o;
    o << "# ngb-switch settings. Edit freely; the in-game menu rewrites this file.\n"
      << "# Invalid values are ignored with a warning in the log and replaced by defaults.\n"
      << "config_version = " << kConfigVersion << "\n\n";
    for (const Section& sec : sections()) sec.write(o, s);
    return o.str();
}

bool save_to_file(const std::string& path, const Settings& s, std::string* err) {
    detail::FileOps& ops = detail::file_ops();
    const std::string tmp = path + ".tmp", bak = path + ".bak";
    const std::string text = to_toml(s);
    auto fail = [&](const std::string& why) {
        ops.remove_file(tmp);
        if (err) *err = why;
        return false;
    };
    if (!ops.write_file(tmp, text)) return fail("cannot write '" + tmp + "'");
    std::string back;
    if (!read_all(tmp, &back) || back != text) return fail("verify failed for '" + tmp + "'");
    const bool had_old = file_exists(path);
    if (had_old) {
        if (file_exists(bak) && !ops.remove_file(bak)) return fail("cannot remove '" + bak + "'");
        if (!ops.rename_file(path, bak)) return fail("cannot rename '" + path + "' to '" + bak + "'");
    }
    if (!ops.rename_file(tmp, path)) {
        if (had_old) ops.rename_file(bak, path);  // put the previous file back
        return fail("rename to '" + path + "' failed");
    }
    return true;
}

bool fall_back_to_vulkan(const std::string& path, std::string* err) {
    if (!file_exists(path)) return true;
    LoadResult lr = load_from_file(path);
    if (!lr.diag.ok()) {
        if (err) *err = "settings file is not readable";
        return false;
    }
    if (lr.settings.general.renderer == RendererBackend::Vulkan) return true;
    lr.settings.general.renderer = RendererBackend::Vulkan;
    return save_to_file(path, lr.settings, err);
}

// ---- profile resolution --------------------------------------------------------------------------

const GraphicsProfile& profile_for(const Settings& s, OperationMode m) {
    switch (s.general.profile_select) {
        case ProfileSelect::Handheld: return s.handheld;
        case ProfileSelect::Docked: return s.docked;
        case ProfileSelect::Auto: break;
    }
    return m == OperationMode::Docked ? s.docked : s.handheld;
}

ResolvedGraphics resolve(const Settings& s, OperationMode console_mode) {
    ResolvedGraphics r;
    r.mode = console_mode;  // presentation surface always follows the real console mode
    bool docked = console_mode == OperationMode::Docked;
    r.output_width = docked ? 1920 : 1280;
    r.output_height = docked ? 1080 : 720;
    r.profile = profile_for(s, console_mode);

    // The profile's own mode decides what "auto" means, so a forced docked profile in handheld
    // still renders at 1080p internally (and is downscaled by the presenter).
    bool profile_docked = &profile_for(s, console_mode) == &s.docked;
    int h = 720;
    switch (r.profile.resolution_preset) {
        case ResolutionPreset::Auto:
            h = profile_docked ? 1080 : 720;
            r.profile.resolution_preset = profile_docked ? ResolutionPreset::P1080 : ResolutionPreset::P720;
            break;
        case ResolutionPreset::P480: h = 480; break;
        case ResolutionPreset::P720: h = 720; break;
        case ResolutionPreset::P1080: h = 1080; break;
        case ResolutionPreset::Scale:
            h = static_cast<int>(std::lround(480.0 * r.profile.resolution_scale));
            break;
    }
    h = std::min(2160, std::max(240, h));
    h &= ~1;
    double aspect = r.profile.widescreen ? 16.0 / 9.0 : 4.0 / 3.0;
    int w = static_cast<int>(std::lround(h * aspect / 2.0)) * 2;  // nearest even
    r.render_width = w;
    r.render_height = h;
    return r;
}

}  // namespace ngb::settings
