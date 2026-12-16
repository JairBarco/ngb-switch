// SPDX-License-Identifier: GPL-3.0-or-later
// Overlay session on the host: an input script drives the overlay (open, change settings, save), then the file is reloaded,
// a corrupt file is survived, handheld/docked switches the profile in use, and the pause hook sees the open/close edges.
// Goldens: tests/overlay/golden/session-script.txt (transcript). NGB_OVERLAY_BLESS=1 rewrites it.
#define NGB_TEST_NAME "overlay_session"
#include "helpers.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

#include "../../src/overlay/png.hpp"
#include "../../src/overlay/session.hpp"
#include "../../src/platform/input_map.hpp"

using namespace ovt;
using namespace ngb::platform;
namespace st = ngb::settings;

static bool bless() { const char* e = std::getenv("NGB_OVERLAY_BLESS"); return e && *e == '1'; }

static std::string temp_dir(const char* tag) {
    mkdir("../../src/overlay/build", 0755);
    const std::string d = std::string("../../src/overlay/build/sess-") + tag + "-" + std::to_string(::getpid());
    mkdir(d.c_str(), 0755);
    return d;
}
static bool exists(const std::string& p) { struct stat s; return ::stat(p.c_str(), &s) == 0; }
static std::string slurp(const std::string& p) { std::ifstream in(p, std::ios::binary); std::stringstream ss; ss << in.rdbuf(); return ss.str(); }
static void spit(const std::string& p, const std::string& t) { std::ofstream o(p, std::ios::binary | std::ios::trunc); o << t; }

static std::uint64_t buttons_of(const std::string& names) {
    static const struct { const char* n; std::uint64_t b; } tbl[] = {
        {"a", SW_A}, {"b", SW_B}, {"x", SW_X}, {"y", SW_Y}, {"l", SW_L}, {"r", SW_R}, {"zl", SW_ZL}, {"zr", SW_ZR},
        {"plus", SW_PLUS}, {"minus", SW_MINUS}, {"up", SW_UP}, {"down", SW_DOWN}, {"left", SW_LEFT}, {"right", SW_RIGHT}};
    if (names == "-") return 0;
    std::uint64_t m = 0;
    std::stringstream ss(names);
    std::string tok;
    while (std::getline(ss, tok, '+')) {
        bool found = false;
        for (const auto& e : tbl) if (tok == e.n) { m |= e.b; found = true; }
        if (!found) std::printf("  unknown button '%s' in script\n", tok.c_str());
    }
    return m;
}

struct Rig {
    std::string dir, path;
    RecordingPause pause;
    int applies = 0, saves = 0;
    std::unique_ptr<ngb::overlay::Session> s;
    std::uint64_t game_seen = 0;   // OR of every button the game was allowed to see during the script

    explicit Rig(const char* tag, OperationMode mode = OperationMode::Docked, bool keep_file = false) {
        dir = temp_dir(tag);
        path = dir + "/settings.toml";
        if (!keep_file) { std::remove(path.c_str()); std::remove((path + ".bad").c_str()); std::remove((path + ".bak").c_str()); }
        open_session(mode);
    }
    void open_session(OperationMode mode) {
        ngb::overlay::SessionConfig c;
        c.settings_path = path;
        c.mode = mode;
        c.pause = &pause;
        s = std::make_unique<ngb::overlay::Session>(c);
        s->on_apply = [this](const Settings&, const st::ResolvedGraphics&) { ++applies; };
        s->on_saved = [this](const std::string&) { ++saves; };
    }
    ngb::overlay::OverlayOutput frame(std::uint64_t b, int dt = 16) {
        PadFrame p;
        p.buttons = b;
        ngb::overlay::OverlayOutput o = s->update(dt, p);
        game_seen |= o.game_buttons;
        return o;
    }
    void tap(std::uint64_t b) { frame(b); frame(0); }
    void hold(int ms, std::uint64_t b) { for (int t = 0; t < ms; t += 16) frame(b); }
};

static std::string state_line(Rig& r, const std::string& cmd) {
    Menu& m = r.s->menu();
    std::string focus = "-";
    if (m.is_open()) { std::vector<ItemView> it = m.items(); if (m.focus() < static_cast<int>(it.size())) focus = it[m.focus()].label; }
    char buf[320];
    std::snprintf(buf, sizeof buf, "%-26s open=%d page=%s focus=\"%s\" pending=%d dirty=%d applies=%d saves=%d game=0x%llx paused=%d",
                  cmd.c_str(), m.is_open() ? 1 : 0, page_name(Lang::En, m.page()), focus.c_str(), m.pending_count(),
                  m.dirty() ? 1 : 0, r.applies, r.saves, static_cast<unsigned long long>(r.game_seen),
                  r.s->pause_requested() ? 1 : 0);
    return buf;
}

// Runs the script; returns the transcript.
static std::string run_script(Rig& r, const std::string& file) {
    std::ifstream in(file);
    std::string line, out;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::stringstream ss(line);
        std::string cmd;
        ss >> cmd;
        if (cmd == "note") { out += "-- " + line.substr(5) + "\n"; continue; }
        std::string label = line;
        if (cmd == "hold") { int ms = 0; std::string b; ss >> ms >> b; r.hold(ms, buttons_of(b)); }
        else if (cmd == "tap") { std::string b; ss >> b; r.tap(buttons_of(b)); }
        out += state_line(r, label) + "\n";
    }
    return out;
}

static bool golden_text(const std::string& name, const std::string& text) {
    const std::string path = "golden/" + name;
    if (bless()) return ngb::overlay::write_file(path, std::vector<std::uint8_t>(text.begin(), text.end()));
    std::vector<std::uint8_t> bytes;
    if (!ngb::overlay::read_file(path, &bytes)) { std::printf("  missing golden %s\n", path.c_str()); return false; }
    const std::string want(bytes.begin(), bytes.end());
    if (want != text) std::printf("  %s differs; actual:\n%s", name.c_str(), text.c_str());
    return want == text;
}

TEST(script_opens_edits_saves_and_the_file_reloads) {
    Rig r("script");
    const std::string transcript = run_script(r, "scripts/open_edit_save.txt");
    CHECK(golden_text("session-script.txt", transcript));
    Menu& m = r.s->menu();
    CHECK(!m.is_open());
    CHECK(r.saves == 1 && exists(r.path));
    CHECK(r.game_seen == 0);  // neither the chord, nor menu navigation, nor the B that closed it reached the game
    CHECK(r.pause.requests == (std::vector<bool>{true, false}));
    // What was edited is what was saved.
    const std::string text = slurp(r.path);
    CHECK(text.find("config_version = 5") != std::string::npos);
    st::LoadResult lr = st::load_from_file(r.path);
    CHECK(lr.diag.ok() && lr.diag.warnings.empty());
    CHECK(lr.settings.docked.anisotropic == 8 && lr.settings.docked.shadow_quality == st::ShadowQuality::Low);
    CHECK(!lr.settings.docked.bloom && lr.settings.docked.msaa == st::MsaaMode::X2);
    CHECK(!lr.settings.docked.vsync);
    CHECK(lr.settings.input.camera_sensitivity == 105 && lr.settings.input.invert_camera_y);
    CHECK(lr.settings.audio.master_volume == 95);
    CHECK(lr.settings.handheld.anisotropic == 2);  // the other profile is untouched
    // A fresh session (a new boot) starts from the file and shows no unsaved changes.
    r.open_session(OperationMode::Docked);
    CHECK(r.s->applied().docked.anisotropic == 8 && !r.s->applied().docked.bloom);
    CHECK(!r.s->menu().dirty() && r.s->load_diag().ok());
}

TEST(a_corrupt_file_is_kept_aside_and_defaults_are_used) {
    Rig r("corrupt");
    spit(r.path, "config_version = 4\n[docked\nbloom = false\n\x01\x02 garbage");
    const std::string broken = slurp(r.path);
    r.open_session(OperationMode::Docked);
    CHECK(!r.s->load_diag().ok() && r.s->corrupt_file_kept());
    CHECK(slurp(r.path + ".bad") == broken && !exists(r.path));
    CHECK(r.s->applied().docked.bloom && r.s->applied().docked.anisotropic == 4);  // defaults
    // The error is visible on the Info page.
    bool shown = false;
    for (const ItemView& i : r.s->menu().items(Page::Info)) shown |= i.label == "Config error";
    CHECK(shown);
    // Saving from here writes a fresh, valid file and leaves the .bad alone.
    r.hold(48, SW_MINUS | SW_R); r.frame(0);
    r.s->menu().set_value(Field::Bloom, 0);
    r.s->menu().set_page(Page::Save);
    r.s->menu().set_focus(0);
    r.s->menu().handle(Nav::Accept);
    CHECK(r.saves == 1 && st::load_from_file(r.path).diag.ok() && !st::load_from_file(r.path).settings.docked.bloom);
    CHECK(slurp(r.path + ".bad") == broken);
    // Other broken shapes: truncated mid-line, empty, binary. None crashes; all give usable defaults.
    for (const char* bad : {"config_version = 4\n[general]\nlanguage = \"e", "", "\xff\xfe\x00\x01 [[[[", "[docked]\nanisotropic = 3\n"}) {
        spit(r.path, std::string(bad, std::strlen(bad)));
        r.open_session(OperationMode::Handheld);
        CHECK(r.s->applied().handheld.anisotropic == 2);
        CHECK(r.s->resolved().render_height == 720);
    }
}

TEST(a_newer_file_is_not_overwritten_by_save) {
    Rig r("newer");
    spit(r.path, "config_version = 99\n[docked]\nbloom = false\n");
    r.open_session(OperationMode::Docked);
    CHECK(r.s->load_diag().newer_than_supported && !r.s->applied().docked.bloom);
    r.s->menu().set_page(Page::Save);
    r.s->menu().set_focus(0);
    r.s->menu().handle(Nav::Accept);
    CHECK(r.saves == 0 && slurp(r.path).find("config_version = 99") == 0);
}

TEST(handheld_and_docked_sets_switch_on_a_mode_change) {
    Rig r("mode", OperationMode::Docked);
    r.s->menu().caps.aniso_live = r.s->menu().caps.shadows_live = true;  // a renderer that applies them live
    r.s->menu().set_value(Field::Aniso, 4);   // docked profile: 16x
    r.s->menu().open();
    r.s->menu().handle(Nav::SwitchProfile);   // edit handheld
    r.s->menu().set_value(Field::Shadows, 0); // handheld: shadows off (inactive profile: nothing visible yet)
    CHECK(r.s->resolved().render_height == 1080 && r.s->resolved().profile.anisotropic == 16);
    int seen_h = 0, seen_aniso = 0;
    r.s->on_apply = [&](const Settings&, const st::ResolvedGraphics& g) { seen_h = g.render_height; seen_aniso = g.profile.anisotropic; };
    r.s->set_mode(OperationMode::Handheld);
    CHECK(r.s->mode() == OperationMode::Handheld);
    CHECK(seen_h == 720 && seen_aniso == 2);
    CHECK(r.s->resolved().profile.shadow_quality == st::ShadowQuality::Off);
    CHECK(r.s->menu().items(Page::Info)[0].value == "Handheld");
    r.s->set_mode(OperationMode::Docked);
    CHECK(seen_h == 1080 && seen_aniso == 16);
    // forced profile ignores the console mode
    r.s->menu().set_page(Page::General);
    r.s->menu().set_value(Field::ProfileSelect, 2);  // docked
    r.s->set_mode(OperationMode::Handheld);
    CHECK(seen_aniso == 16 && r.s->resolved().output_height == 720);
}

TEST(pause_gate_parks_the_guest_thread_until_the_menu_closes) {
    ngb::overlay::PauseGate gate;
    gate.service_point();  // not paused: returns at once
    CHECK(gate.parks() == 0 && !gate.parked());
    ngb::overlay::SessionConfig c;
    c.settings_path = temp_dir("gate") + "/settings.toml";
    c.pause = &gate;
    ngb::overlay::Session s(c);
    std::atomic<int> ticks{0};
    std::atomic<bool> stop{false};
    std::thread guest([&] { while (!stop) { gate.service_point(); ++ticks; std::this_thread::yield(); } });
    PadFrame p;
    p.buttons = SW_MINUS | SW_R;
    s.update(16, p);                       // chord: menu opens, pause requested
    CHECK(gate.paused() && gate.wait_parked(2000));
    const int frozen = ticks.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(ticks.load() == frozen);         // the guest does not advance while parked
    p.buttons = 0; s.update(16, p);
    p.buttons = SW_MINUS | SW_R; s.update(16, p);   // chord again: closes
    p.buttons = 0; s.update(16, p);
    CHECK(!gate.paused());
    for (int i = 0; i < 200 && ticks.load() == frozen; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(ticks.load() > frozen && !gate.parked());
    stop = true;
    gate.set_paused(false);
    guest.join();
    CHECK(gate.parks() >= 1);
}

TEST(a_closing_menu_with_a_pending_keep_dialog_stays_paused) {
    Rig r("keep");
    r.hold(48, SW_MINUS | SW_R); r.frame(0);
    CHECK(r.s->menu().is_open() && r.s->pause_requested());
    r.s->menu().set_value(Field::ResPreset, 3);   // 1080p: risky, keep-or-revert dialog
    CHECK(r.s->menu().confirming());
    r.hold(48, SW_MINUS | SW_R); r.frame(0);      // the chord is refused while the dialog is up
    CHECK(r.s->menu().is_open() && r.s->pause_requested());
}

