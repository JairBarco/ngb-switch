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
#include "../../src/platform/overclock.hpp"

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
        c.caps.show_unwired_options = c.caps.shadows_live = true;   // the scripted edits go through rows that are greyed in the console build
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

// ---- opt-in overclock through the session (ADR2-Q6): never on launch, restored on every exit path ----------------

static std::unique_ptr<ngb::overlay::Session> oc_session(const std::string& path, FakeClockBackend* fake, OperationMode mode = OperationMode::Docked) {
    ngb::overlay::SessionConfig c;
    c.settings_path = path;
    c.mode = mode;
    c.clock_backend = fake;
    return std::make_unique<ngb::overlay::Session>(c);
}

TEST(overclock_is_never_applied_on_launch_even_when_remembered) {
    const std::string path = temp_dir("oc-launch") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    {
        auto s = oc_session(path, &fake);
        CHECK(fake.calls.empty());                       // a fresh launch touches no clock
        s->menu().set_value(Field::Overclock, 2);        // the user picks Boosted ...
        s->menu().set_value(Field::OverclockRemember, 1);  // ... and asks to remember it
        CHECK(!fake.calls.empty() && fake.cpu_hz > 1020000000u);
        CHECK(s->menu().hooks.save(s->menu().working(), nullptr));
    }
    CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 768000000u);   // destroying the session (exit) restored stock
    CHECK(slurp(path).find("profile = \"boosted\"") != std::string::npos);
    fake.calls.clear();
    {
        auto s = oc_session(path, &fake);                // next launch
        CHECK(s->menu().working().overclock.remember && s->menu().working().overclock.profile == st::OverclockProfile::Boosted);
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Off);
        for (int i = 0; i < 20; ++i) s->update(16, PadFrame());
        CHECK(fake.calls.empty() && fake.cpu_hz == 1020000000u);   // remembered, offered, not applied
    }
    CHECK(fake.calls.empty());
}

// ---- OC-1 (founder 2026-12-17): a remembered profile is applied after the title is up ---------------------------

static void remember_profile(const std::string& path, int profile) {
    FakeClockBackend fake;
    auto s = oc_session(path, &fake);
    s->menu().set_value(Field::Overclock, profile);
    s->menu().set_value(Field::OverclockRemember, 1);
    CHECK(s->menu().hooks.save(s->menu().working(), nullptr));
}

TEST(oc1_remembered_profile_is_applied_after_the_title_is_up_with_a_footer_notice) {
    const std::string path = temp_dir("oc1-apply") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    remember_profile(path, 2);
    CHECK(!exists(path + ".oc-active"));                 // a clean exit leaves no marker
    FakeClockBackend fake;
    {
        auto s = oc_session(path, &fake);
        for (int i = 0; i < 10; ++i) s->update(16, PadFrame());
        CHECK(fake.calls.empty());                       // not before the title is up
        s->apply_remembered_overclock();
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Boosted && fake.cpu_hz > 1020000000u);
        CHECK(s->menu().notice_text() == "Overclock: Boosted (remembered)");
        CHECK(exists(path + ".oc-active"));              // a profile is active: marker present
        CHECK(!s->menu().dirty());                       // applying does not touch the file
        DrawList dl;
        s->draw(dl);                                     // menu closed: the notice is drawn as a strip
        CHECK(!dl.cmds.empty());
        const auto calls = fake.calls.size();
        s->apply_remembered_overclock();
        CHECK(fake.calls.size() == calls);               // once only
        for (int i = 0; i < 600; ++i) s->update(16, PadFrame());
        CHECK(s->menu().notice_text().empty());          // the notice fades
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Boosted);
        s->clocks_to_stock();                            // sleep: stock, marker gone, not re-applied
        CHECK(fake.cpu_hz == 1020000000u && !exists(path + ".oc-active"));
    }
    CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 768000000u);
    CHECK(slurp(path).find("profile = \"boosted\"") != std::string::npos);   // still remembered
}

TEST(oc1_nothing_applied_unless_chosen_and_remembered) {
    const std::string path = temp_dir("oc1-default") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    {   // default file: Off
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(fake.calls.empty() && s->menu().notice_text().empty() && !exists(path + ".oc-active"));
    }
    {   // chose a profile but did not tick Remember: nothing next launch
        FakeClockBackend fake;
        { auto s = oc_session(path, &fake); s->menu().set_value(Field::Overclock, 1); s->menu().hooks.save(s->menu().working(), nullptr); }
        fake.calls.clear();
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(fake.calls.empty() && s->menu().overclock_active() == st::OverclockProfile::Off);
    }
    {   // remember ticked with Off: nothing
        FakeClockBackend fake;
        { auto s = oc_session(path, &fake); s->menu().set_value(Field::OverclockRemember, 1); s->menu().hooks.save(s->menu().working(), nullptr); }
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(fake.calls.empty());
    }
    {   // a build without clock access keeps the remembered profile and applies nothing
        remember_profile(path, 1);
        auto s = oc_session(path, nullptr);
        s->apply_remembered_overclock();
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Off && s->menu().working().overclock.remember);
    }
}

TEST(oc1_skip_combo_at_boot_skips_once_and_keeps_the_choice) {
    const std::string path = temp_dir("oc1-skip") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    remember_profile(path, 1);
    FakeClockBackend fake;
    {
        auto s = oc_session(path, &fake);
        PadFrame held;
        held.buttons = SW_L | SW_R | SW_MINUS;
        s->update(16, held);
        s->update(16, PadFrame());                       // released before the title is up: still skipped
        s->apply_remembered_overclock();
        CHECK(s->overclock_skipped() && fake.calls.empty() && s->menu().overclock_active() == st::OverclockProfile::Off);
        CHECK(s->menu().notice_text().find("skipped") != std::string::npos);
        CHECK(s->menu().working().overclock.remember && s->menu().working().overclock.profile == st::OverclockProfile::Mild);
    }
    CHECK(slurp(path).find("profile = \"mild\"") != std::string::npos);   // the file is unchanged
    {   // only L+R+Minus counts: Minus+R (the menu chord) does not skip
        auto s = oc_session(path, &fake);
        PadFrame chord;
        chord.buttons = SW_R | SW_MINUS;
        s->update(16, chord);
        s->update(16, PadFrame());
        s->apply_remembered_overclock();
        CHECK(!s->overclock_skipped() && s->menu().overclock_active() == st::OverclockProfile::Mild);
    }
    {   // next launch without the combo applies again
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Mild);
    }
}

TEST(oc1_safe_mode_after_an_unclean_session_clears_the_remember_flag) {
    const std::string path = temp_dir("oc1-safe") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    remember_profile(path, 2);
    {   // session 2 applies the profile and then "crashes": only the emergency hook runs, the marker stays
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Boosted && exists(path + ".oc-active"));
        overclock_emergency_restore();
        CHECK(fake.cpu_hz == 1020000000u);
    }
    spit(path + ".oc-active", "overclock active\n");   // a real crash never runs the destructor: the marker is left behind
    FakeClockBackend fake;
    {
        auto s = oc_session(path, &fake);
        CHECK(s->overclock_safe_mode() && !exists(path + ".oc-active"));
        s->apply_remembered_overclock();
        CHECK(fake.calls.empty() && s->menu().overclock_active() == st::OverclockProfile::Off);
        CHECK(s->menu().notice_text().find("ended unexpectedly") != std::string::npos);
        CHECK(!s->menu().working().overclock.remember && s->menu().working().overclock.profile == st::OverclockProfile::Off);
    }
    const std::string text = slurp(path);
    CHECK(text.find("remember = false") != std::string::npos && text.find("profile = \"off\"") != std::string::npos);
    {   // the launch after that is a normal stock launch, no notice
        auto s = oc_session(path, &fake);
        s->apply_remembered_overclock();
        CHECK(!s->overclock_safe_mode() && fake.calls.empty() && s->menu().notice_text().empty());
    }
}

TEST(oc1_marker_without_a_remembered_profile_changes_nothing_but_is_cleared) {
    const std::string path = temp_dir("oc1-marker") + "/settings.toml";
    std::remove(path.c_str());
    spit(path + ".oc-active", "overclock active\n");
    FakeClockBackend fake;
    auto s = oc_session(path, &fake);
    CHECK(!s->overclock_safe_mode() && !exists(path + ".oc-active"));
    s->apply_remembered_overclock();
    CHECK(fake.calls.empty() && s->menu().notice_text().empty());
}

// ---- OC-2: effective clocks, periodic verify, status text ---------------------------------------------------------

TEST(oc2_handheld_selection_changes_clocks_and_shows_the_effective_status) {
    const std::string path = temp_dir("oc2-eff") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    FakeClockBackend fake;
    fake.gpu_hz = 460800000u;   // the real handheld default that made the old table a no-op
    auto s = oc_session(path, &fake, OperationMode::Handheld);
    std::vector<std::string> log;
    s->on_overclock_event = [&](const std::string& l) { if (l.rfind("OC_PLAN", 0) != 0) log.push_back(l); };
    s->menu().set_value(Field::Overclock, 1);
    CHECK(fake.cpu_hz > 1020000000u && fake.gpu_hz > 460800000u);
    CHECK(s->menu().overclock_status().find("overclock active: CPU 1963 MHz, GPU 691 MHz") == 0);
    CHECK(s->menu().status().find("overclock active") == 0);                       // the footer status says it too
    CHECK(log.size() == 1 && log[0].find("OC_APPLY profile=mild mode=handheld stock_cpu_mhz=1020 stock_gpu_mhz=461") == 0);
    bool row = false;
    s->menu().set_page(Page::Info);
    for (const ItemView& r : s->menu().items()) if (r.label == "Clocks" && r.value.find("overclock active: CPU 1963") == 0) row = true;
    CHECK(row);
    s->menu().set_value(Field::Overclock, 0);
    CHECK(s->menu().overclock_status().empty() && fake.cpu_hz == 1020000000u && fake.gpu_hz == 460800000u);
}

TEST(oc2_rejected_set_shows_failed_rc_and_stays_stock) {
    const std::string path = temp_dir("oc2-fail") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    fake.fail_set_gpu = true;
    auto s = oc_session(path, &fake);
    std::vector<std::string> log, restores;
    s->on_overclock_event = [&](const std::string& l) {
        if (l.rfind("OC_RESTORE", 0) == 0) restores.push_back(l);   // rc10.1: the CPU it had already raised goes back, logged
        else if (l.rfind("OC_PLAN", 0) != 0) log.push_back(l);
    };
    s->menu().set_value(Field::Overclock, 2);
    CHECK(s->menu().overclock_active() == st::OverclockProfile::Off && fake.cpu_hz == 1020000000u);
    CHECK(restores.size() == 1 && restores[0].find("OC_RESTORE where=select-failed dom=cpu") == 0);
    CHECK(s->menu().overclock_status() == "overclock failed rc=0xFAKE");
    CHECK(s->menu().status() == "Overclock failed: rc=0xFAKE");
    CHECK(log.size() == 1 && log[0].find("OC_FAIL") == 0 && log[0].find("error=rc=0xFAKE") != std::string::npos);
}

TEST(oc2_the_os_resetting_clocks_is_undone_within_a_few_seconds_and_stock_is_the_os_value) {
    const std::string path = temp_dir("oc2-verify") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    fake.gpu_hz = 460800000u;
    auto s = oc_session(path, &fake, OperationMode::Handheld);
    std::vector<std::string> log;
    s->on_overclock_event = [&](const std::string& l) { if (l.rfind("OC_PLAN", 0) != 0) log.push_back(l); };
    s->menu().set_value(Field::Overclock, 2);
    const std::uint32_t cpu = fake.cpu_hz, gpu = fake.gpu_hz;
    fake.calls.clear();
    for (int i = 0; i < 100; ++i) s->update(16, PadFrame());      // 1.6 s: not yet time to look
    CHECK(fake.calls.empty());
    fake.os_sets(1020000000u, 384000000u);                         // apm performance mode change / resume
    for (int i = 0; i < 200; ++i) s->update(16, PadFrame());      // past the 3 s check
    CHECK(fake.cpu_hz == cpu && fake.gpu_hz == gpu);
    CHECK(log.size() == 4 && log[1].find("OC_REASSERT") == 0 && log[2].find("OC_REVERT") == 0 && log[1].find("stock_gpu_mhz=384") != std::string::npos);
    const auto calls = fake.calls.size();
    for (int i = 0; i < 400; ++i) s->update(16, PadFrame());
    CHECK(fake.calls.size() == calls);                             // steady state: reads only, no writes
    s->clocks_to_stock();
    CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 384000000u && !exists(path + ".oc-active"));
    for (int i = 0; i < 400; ++i) s->update(16, PadFrame());
    CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 384000000u);   // not re-applied after sleep / HOME
}

// ---- OC-3: High profile, crash-loop safe mode, OC_REVERT through the session --------------------------------------

TEST(oc3_high_profile_applies_and_the_menu_says_what_it_does) {
    const std::string path = temp_dir("oc3-high") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    fake.cpu_hz = 1785000000u; fake.gpu_hz = 614400000u;
    auto s = oc_session(path, &fake, OperationMode::Docked);
    s->menu().set_value(Field::Overclock, 3);
    CHECK(s->menu().overclock_active() == st::OverclockProfile::High && fake.cpu_hz == 2295000000u && fake.gpu_hz == 921600000u);
    bool desc = false;
    for (const ItemView& r : s->menu().items(Page::Performance))
        if (r.field == Field::OcDesc && r.label.find("Max: CPU 2295 / GPU 922 MHz") == 0) desc = true;
    CHECK(desc);
}

TEST(oc3_two_crashed_sessions_in_a_row_lock_boosted_and_high_until_a_clean_exit) {
    const std::string path = temp_dir("oc3-loop") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-crash-count").c_str());
    for (int i = 0; i < 2; ++i) {
        spit(path + ".oc-active", "overclock active\ncrash\n");   // what a crash leaves behind (the crash path adds the note)
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        CHECK(s->crash_loop() == (i == 1));
        CHECK(s->overclock_marker_crash());
    }
    spit(path + ".oc-active", "x");                         // ended from outside: neither counted nor clearing the loop
    FakeClockBackend fake;
    auto s = oc_session(path, &fake);
    CHECK(s->crash_loop() && s->overclock_crashes() == 2 && !s->overclock_marker_crash());
    std::vector<std::string> log;
    s->on_overclock_event = [&](const std::string& l) { log.push_back(l); };
    s->menu().set_value(Field::Overclock, 3);
    CHECK(s->menu().overclock_active() == st::OverclockProfile::Off && s->menu().status().find("Mild only after 2 crashes") != std::string::npos);
    CHECK(fake.calls.empty());                              // refused before any clock call
    bool logged = false;
    for (const std::string& l : log) logged |= l.rfind("OC_FAIL profile=", 0) == 0 && l.find("reason=crash_loop crashes=2") != std::string::npos;
    CHECK(logged);                                          // the reason reaches Export logs
    s->menu().set_value(Field::Overclock, 2);
    CHECK(s->menu().overclock_active() == st::OverclockProfile::Off);
    s->menu().set_value(Field::Overclock, 1);               // Mild stays available
    CHECK(s->menu().overclock_active() == st::OverclockProfile::Mild);
    s.reset();                                              // clean exit with a profile: the loop ends
    CHECK(!exists(path + ".oc-crash-count"));
    auto t = oc_session(path, &fake);
    CHECK(!t->crash_loop());
}

// rc11 console (founder 2026-12-23): Boosted and Max always said "Overclock failed" and only Mild worked. Every session had been
// closed from HOME with a profile active; the old counter took each of those for a crash, reached 2 and never came back down.
TEST(oc3_sessions_closed_from_home_with_a_profile_never_lock_boosted_or_max) {
    const std::string path = temp_dir("oc3-home") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-crash-count").c_str());
    spit(path + ".oc-crashes", "5\n");                      // the pre-fix counter on the founder's SD card
    for (int i = 0; i < 4; ++i) {
        spit(path + ".oc-active", "overclock active\n");    // HOME close while suspended: the marker stays, no crash note
        FakeClockBackend fake;
        auto s = oc_session(path, &fake, OperationMode::Handheld);
        CHECK(!s->crash_loop() && s->overclock_crashes() == 0 && !exists(path + ".oc-crashes"));
        s->menu().set_value(Field::Overclock, 3);
        CHECK(s->menu().overclock_active() == st::OverclockProfile::High);
        CHECK(fake.gpu_hz == 921600000u);                    // Max: GPU at the top of the 12-rung table
        s->menu().set_value(Field::Overclock, 2);
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Boosted);
        CHECK(fake.gpu_hz > 460800000u && fake.gpu_hz < 921600000u);   // a rung between stock and Max
    }
}

TEST(oc3_only_the_crash_paths_mark_the_overclock_marker) {
    const std::string path = temp_dir("oc3-note") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-active").c_str());
    std::remove((path + ".oc-crash-count").c_str());
    FakeClockBackend fake;
    auto s = oc_session(path, &fake, OperationMode::Handheld);
    s->menu().set_value(Field::Overclock, 1);
    CHECK(exists(path + ".oc-active"));
    ngb::platform::overclock_emergency_restore("applet-exit");
    ngb::platform::overclock_emergency_restore("focus-lost");
    CHECK(!ngb::overlay::overclock_marker_says_crash(slurp(path + ".oc-active")));
    ngb::platform::overclock_emergency_restore("crash");
    CHECK(ngb::overlay::overclock_marker_says_crash(slurp(path + ".oc-active")));
    s.reset();
    std::remove((path + ".oc-active").c_str());
    std::remove((path + ".oc-crash-count").c_str());
    ngb::platform::overclock_emergency_restore("crash");    // no session registered: nothing written
    CHECK(!exists(path + ".oc-active"));
}

TEST(a_long_overclock_failure_wraps_onto_two_footer_lines_instead_of_being_cut) {
    const std::string path = temp_dir("oc3-wrap") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-crash-count").c_str());
    spit(path + ".oc-crash-count", "2\n");
    FakeClockBackend fake;
    ngb::overlay::SessionConfig c;
    c.settings_path = path;
    c.mode = OperationMode::Handheld;
    c.clock_backend = &fake;
    c.build_id = "ngb-switch 0.9.0-rc11 (64204385)";
    auto s = std::make_unique<ngb::overlay::Session>(c);
    s->menu().open();
    s->menu().set_value(Field::Overclock, 3);
    const std::string st = s->menu().status();
    CHECK(st.find("Mild only after 2 crashes") != std::string::npos);
    DrawList dl;
    s->draw(dl);
    // The status is on screen word for word (wrapped onto a second line at most), not shortened with "...".
    std::vector<std::string> texts;
    std::string tmp;
    for (const auto& cmd : dl.cmds)
        if (cmd.type == CmdType::Text) texts.push_back(dl.string_of(cmd, &tmp));
    std::string first;
    for (const std::string& t : texts) if (t.rfind("Overclock failed:", 0) == 0) first = t;
    CHECK(!first.empty() && st.rfind(first, 0) == 0 && first.find("...") == std::string::npos);
    bool whole = first == st;
    if (!whole && first.size() + 1 < st.size())
        for (const std::string& t : texts) whole |= t == st.substr(first.size() + 1);
    CHECK(whole);
    std::remove((path + ".oc-crash-count").c_str());
}

// rc11b console (OLED): sys-clk kept the GPU at 614.4 under Max. The player is told once, on screen and in the log, which tool
// caps it and what to do; the game does not override it.
TEST(sys_clk_cap_is_announced_once_on_screen_and_in_the_log) {
    const std::string path = temp_dir("oc-sysclk") + "/settings.toml";
    std::remove(path.c_str());
    std::remove((path + ".oc-crash-count").c_str());
    FakeClockBackend fake;
    fake.cpu_hz = 1020000000u; fake.gpu_hz = 460800000u;
    fake.ext_present = true;
    auto s = oc_session(path, &fake, OperationMode::Handheld);
    CHECK(s->overclock_status().ext_name == "sys-clk");       // found at start, overclock off
    std::vector<std::string> log;
    s->on_overclock_event = [&](const std::string& l) { log.push_back(l); };
    s->menu().set_value(Field::Overclock, 3);
    CHECK(s->menu().overclock_active() == st::OverclockProfile::High);
    for (int i = 0; i < 400; ++i) { fake.ext_tick(); s->update(16, PadFrame()); }
    CHECK(s->menu().notice_text().find("sys-clk caps the GPU at 614 MHz") != std::string::npos);
    int capped = 0;
    for (const std::string& l : log)
        if (l.rfind("OC_EXTCAP manager=sys-clk", 0) == 0) {
            ++capped;
            CHECK(l.find("held_gpu_mhz=614") != std::string::npos && l.find("(handheld on battery)") != std::string::npos);
        }
    CHECK(capped == 1);
    CHECK(fake.ext_present);                                  // never touched: no pause, no override
}

TEST(oc3_revert_lines_reach_the_event_log) {
    const std::string path = temp_dir("oc3-revert") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    fake.cpu_hz = 1785000000u; fake.gpu_hz = 614400000u;
    auto s = oc_session(path, &fake, OperationMode::Handheld);
    std::vector<std::string> log;
    s->on_overclock_event = [&](const std::string& l) { if (l.rfind("OC_PLAN", 0) != 0) log.push_back(l); };
    s->menu().set_value(Field::Overclock, 2);
    fake.os_sets(fake.cpu_hz, 614400000u);
    for (int i = 0; i < 100; ++i) s->update(16, PadFrame());
    bool revert = false;
    for (const std::string& l : log) revert |= l.find("OC_REVERT reason=os_unknown domain=gpu") == 0;
    CHECK(revert && fake.gpu_hz == 844800000u);
}

TEST(overclock_not_remembered_leaves_no_trace_in_the_file) {
    const std::string path = temp_dir("oc-forget") + "/settings.toml";
    std::remove(path.c_str());
    FakeClockBackend fake;
    auto s = oc_session(path, &fake);
    s->menu().set_value(Field::Overclock, 1);
    CHECK(s->menu().hooks.save(s->menu().working(), nullptr));
    s.reset();
    const std::string text = slurp(path);
    CHECK(text.find("remember = false") != std::string::npos && text.find("profile = \"off\"") != std::string::npos);
    CHECK(text.find("mild\"") == std::string::npos);
}

TEST(overclock_restored_on_sleep_exit_crash_and_dock_change) {
    const std::string path = temp_dir("oc-paths") + "/settings.toml";
    std::remove(path.c_str());
    {   // sleep / HOME: the session is told, the menu follows
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        s->menu().set_value(Field::Overclock, 1);
        CHECK(fake.cpu_hz != 1020000000u);
        s->clocks_to_stock();
        CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 768000000u && s->menu().overclock_active() == st::OverclockProfile::Off);
    }
    {   // crash: only the emergency hook runs
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        s->menu().set_value(Field::Overclock, 2);
        CHECK(fake.cpu_hz != 1020000000u);
        overclock_emergency_restore();
        CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 768000000u);
    }
    {   // exit: destruction
        FakeClockBackend fake;
        { auto s = oc_session(path, &fake); s->menu().set_value(Field::Overclock, 2); CHECK(fake.cpu_hz != 1020000000u); }
        CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 768000000u);
        overclock_emergency_restore();   // the session unregistered itself: nothing dangling
    }
    {   // dock change: re-applied with the handheld values, which are lower
        FakeClockBackend fake;
        auto s = oc_session(path, &fake);
        s->menu().set_value(Field::Overclock, 2);
        const std::uint32_t docked_cpu = fake.cpu_hz;
        fake.gpu_hz = 307200000u;   // the system's own handheld clocks after undocking
        fake.cpu_hz = 1020000000u;
        s->set_mode(OperationMode::Handheld);
        CHECK(fake.cpu_hz <= docked_cpu && fake.gpu_hz < 921600000u && fake.cpu_hz > 1020000000u && s->menu().overclock_active() == st::OverclockProfile::Boosted);
        s->clocks_to_stock();
        CHECK(fake.cpu_hz == 1020000000u && fake.gpu_hz == 307200000u);
    }
    {   // a build without a clock backend refuses every profile except Off
        auto s = oc_session(path, nullptr);
        s->menu().set_value(Field::Overclock, 1);
        CHECK(s->menu().overclock_active() == st::OverclockProfile::Off);
    }
}

TEST(script_opens_edits_saves_and_the_file_reloads) {
    Rig r("script");
    const std::string transcript = run_script(r, "scripts/open_edit_save.txt");
    CHECK(golden_text("session-script.txt", transcript));
    Menu& m = r.s->menu();
    CHECK(!m.is_open());
    CHECK(r.saves == 1 && exists(r.path));
    CHECK(r.game_seen == (SW_MINUS | SW_R));  // only the chord itself, during its 0.5 s open hold (a brief press is game input); neither the chord (once open), nor menu navigation, nor the B that closed it reached the game
    CHECK(r.pause.requests == (std::vector<bool>{true, false}));
    // What was edited is what was saved.
    const std::string text = slurp(r.path);
    CHECK(text.find("config_version = 19") != std::string::npos);
    st::LoadResult lr = st::load_from_file(r.path);
    CHECK(lr.diag.ok() && lr.diag.warnings.empty());
    CHECK(lr.settings.docked.anisotropic == 8 && lr.settings.docked.shadow_quality == st::ShadowQuality::Off);
    CHECK(!lr.settings.docked.bloom && lr.settings.docked.msaa == st::MsaaMode::X2);
    CHECK(!lr.settings.docked.vsync);
    CHECK(lr.settings.input.camera_sensitivity == 105 && lr.settings.input.invert_camera_y);
    CHECK(lr.settings.audio.master_volume == 95);
    CHECK(lr.settings.handheld.anisotropic == 4);  // the other profile is untouched (v15 default 4x)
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
    r.hold(640, SW_MINUS | SW_R); r.frame(0);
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
        CHECK(r.s->applied().handheld.anisotropic == 4);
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
    CHECK(seen_h == 720 && seen_aniso == 4);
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
    for (int i = 0; i < 40; ++i) s.update(16, p);   // chord held 640 ms: menu opens, pause requested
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
    r.hold(640, SW_MINUS | SW_R); r.frame(0);
    CHECK(r.s->menu().is_open() && r.s->pause_requested());
    r.s->menu().set_value(Field::ResPreset, 3);   // 1080p: risky, keep-or-revert dialog
    CHECK(r.s->menu().confirming());
    r.hold(48, SW_MINUS | SW_R); r.frame(0);      // the chord is refused while the dialog is up
    CHECK(r.s->menu().is_open() && r.s->pause_requested());
}


// rc10 production gate: a setting the console cannot take. Two launches in a row that never reach the first game frame put the
// graphics profiles back to the defaults; a launch that reaches it (or exits cleanly) ends the loop.
TEST(boot_crash_loop_resets_graphics_after_two_early_exits_and_a_game_frame_ends_it) {
    const std::string path = temp_dir("boot-loop") + "/settings.toml";
    for (const char* ext : {"", ".boot-active", ".boot-crashes", ".crashed"}) std::remove((path + ext).c_str());
    st::Settings bad;
    bad.docked.msaa = st::MsaaMode::X4;
    bad.docked.resolution_preset = st::ResolutionPreset::Scale;
    bad.docked.resolution_scale = 3.5;
    bad.general.skip_intro = true;   // not a graphics setting: kept
    CHECK(st::save_to_file(path, bad));
    const auto crash = [&] { spit(path + ".boot-active", "starting\n"); };   // a real crash never runs the destructor
    {
        auto s = oc_session(path, nullptr);   // first launch: marker written, nothing changed
        CHECK(!s->boot_safe_mode() && exists(path + ".boot-active") && s->menu().working().docked.msaa == st::MsaaMode::X4);
    }
    CHECK(!exists(path + ".boot-active"));   // a clean exit before the first game frame is not a crash
    crash();
    {
        auto s = oc_session(path, nullptr);   // one crash: still the user's settings
        CHECK(!s->boot_safe_mode() && s->menu().working().docked.msaa == st::MsaaMode::X4);
    }
    crash();   // the launch above crashed too (no clean exit in between): the counter it left says one
    spit(path + ".boot-crashes", "1\n");
    {
        auto s = oc_session(path, nullptr);   // second crash in a row: safe
        CHECK(s->boot_safe_mode() && s->menu().working().docked.msaa == st::MsaaMode::Off);
        CHECK(s->menu().working().docked.resolution_preset == st::ResolutionPreset::Auto && s->menu().working().general.skip_intro);
        CHECK(s->menu().notice_text().find("Safe start") != std::string::npos);
        s->game_frame_seen();                 // the game came up: the loop is over
        CHECK(!exists(path + ".boot-active") && !exists(path + ".boot-crashes"));
    }
    CHECK(slurp(path + ".crashed").find("msaa = \"4x\"") != std::string::npos);   // the user's file is kept
    CHECK(slurp(path).find("msaa = \"4x\"") == std::string::npos);
    {
        auto s = oc_session(path, nullptr);
        CHECK(!s->boot_safe_mode() && s->menu().notice_text().empty());
    }
}

// RC13: the front end falls back from deko3d (start failure or a launch that ended early) and says so in the menu.
TEST(a_renderer_fallback_shows_a_notice_and_the_row_reads_vulkan) {
    const std::string path = temp_dir("renderer-fallback") + "/settings.toml";
    for (const char* ext : {"", ".bak"}) std::remove((path + ext).c_str());
    st::Settings dk;
    dk.general.renderer = st::RendererBackend::Deko3d;
    CHECK(st::save_to_file(path, dk));
    CHECK(st::fall_back_to_vulkan(path));   // what the front end does before it opens the session
    ngb::overlay::SessionConfig c;
    c.settings_path = path;
    c.renderer_fell_back = true;
    ngb::overlay::Session s(c);
    CHECK(s.menu().working().general.renderer == st::RendererBackend::Vulkan);
    CHECK(s.menu().notice_text().find("deko3d did not start") != std::string::npos);
    ngb::overlay::SessionConfig plain;
    plain.settings_path = path;
    ngb::overlay::Session quiet(plain);
    CHECK(quiet.menu().notice_text().empty());
}

// RC13 Cheats: the CHEAT ON badge appears only while set, in the top-right corner, and never anywhere else.
TEST(cheat_badge_draws_in_the_top_right_corner_only) {
    const std::string path = temp_dir("cheat-badge") + "/settings.toml";
    std::remove(path.c_str());
    auto s = oc_session(path, nullptr);
    ngb::overlay::Image a, b;
    a.w = b.w = 1280;
    a.h = b.h = 720;
    a.rgba.assign(static_cast<std::size_t>(a.w) * a.h * 4, 40);
    b.rgba = a.rgba;
    s->compose(a);
    s->set_cheat_badge(true);
    s->compose(b);
    int diff = 0, outside = 0;
    for (int y = 0; y < a.h; ++y)
        for (int x = 0; x < a.w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * a.w + x) * 4;
            if (a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2]) {
                ++diff;
                if (x < a.w - 200 || y > 60) ++outside;
            }
        }
    CHECK(diff > 200 && outside == 0);
    s->set_cheat_badge(false);
    ngb::overlay::Image c;
    c.w = 1280; c.h = 720; c.rgba.assign(a.rgba.size(), 40);
    s->compose(c);
    CHECK(c.rgba == a.rgba);
}

// RC13 cheats kill chord (ZL+ZR+Minus held 1 s): only while armed; hidden from the menu (an overlay chord that is a subset of it
// cannot open it); the hold completes once.
TEST(cheat_kill_chord_wins_over_a_subset_overlay_chord_and_fires_once) {
    const std::string path = temp_dir("cheat-kill") + "/settings.toml";
    std::remove(path.c_str());
    st::Settings cfg;
    cfg.general.overlay_chord = "minus+zl";   // a subset of the kill chord
    CHECK(st::save_to_file(path, cfg));
    const std::uint64_t kill = ngb::platform::kCheatKillChord;
    auto hold = [&](ngb::overlay::Session& s, std::uint64_t buttons, int ms) {
        ngb::overlay::PadFrame f;
        f.buttons = buttons;
        for (int t = 0; t < ms; t += 16) s.update(16, f);
    };
    {   // unarmed: the subset chord opens the menu as usual
        auto s = oc_session(path, nullptr);
        hold(*s, kill, 700);
        CHECK(s->menu().is_open() && !s->take_cheat_kill());
    }
    {   // armed: the kill chord wins, the menu stays shut and the hold fires once after a second
        auto s = oc_session(path, nullptr);
        s->set_cheat_kill_armed(true);
        hold(*s, kill, 700);
        CHECK(!s->menu().is_open() && !s->take_cheat_kill());
        hold(*s, kill, 400);
        CHECK(!s->menu().is_open() && s->take_cheat_kill() && !s->take_cheat_kill());
        hold(*s, 0, 100);
        hold(*s, kill, 500);   // a new hold starts from zero
        CHECK(!s->take_cheat_kill());
        // two of the three buttons are not the chord: the subset overlay chord opens the menu
        hold(*s, 0, 100);
        hold(*s, ngb::platform::SW_MINUS | ngb::platform::SW_ZL, 700);
        CHECK(s->menu().is_open());
    }
}

TEST(boot_crash_loop_with_default_graphics_changes_nothing) {
    const std::string path = temp_dir("boot-loop-default") + "/settings.toml";
    for (const char* ext : {"", ".boot-active", ".boot-crashes", ".crashed"}) std::remove((path + ext).c_str());
    spit(path + ".boot-active", "starting\n");
    spit(path + ".boot-crashes", "5\n");
    auto s = oc_session(path, nullptr);
    CHECK(!s->boot_safe_mode() && !exists(path + ".crashed"));
}

// A planned or user exit before the first game frame is never counted: the first-boot setup restart, HOME close on the shader
// preparation or the splash, and the safe-start notice itself.
TEST(planned_early_exits_never_count_as_crashes) {
    const std::string path = temp_dir("boot-loop-planned") + "/settings.toml";
    for (const char* ext : {"", ".boot-active", ".boot-crashes", ".crashed"}) std::remove((path + ext).c_str());
    st::Settings bad;
    bad.docked.msaa = st::MsaaMode::X4;
    CHECK(st::save_to_file(path, bad));
    for (int i = 0; i < 6; ++i) {   // setup restart, HOME close at the splash, HOME close while preparing shaders: all exit by the loop's own path
        auto s = oc_session(path, nullptr);
        CHECK(!s->boot_safe_mode() && s->menu().working().docked.msaa == st::MsaaMode::X4);
        if (i % 2) s->mark_clean_exit();   // the explicit call, then the destructor again: idempotent
    }
    CHECK(!exists(path + ".boot-active") && !exists(path + ".boot-crashes") && !exists(path + ".crashed"));
}

TEST(a_crash_then_a_planned_exit_resets_the_run_and_the_safe_notice_does_not_refire) {
    const std::string path = temp_dir("boot-loop-notice") + "/settings.toml";
    for (const char* ext : {"", ".boot-active", ".boot-crashes", ".crashed"}) std::remove((path + ext).c_str());
    st::Settings bad;
    bad.docked.msaa = st::MsaaMode::X4;
    CHECK(st::save_to_file(path, bad));
    spit(path + ".boot-active", "starting\n");
    { auto s = oc_session(path, nullptr); CHECK(!s->boot_safe_mode()); }   // crash 1, then a planned exit
    spit(path + ".boot-active", "starting\n");
    { auto s = oc_session(path, nullptr); CHECK(!s->boot_safe_mode()); }   // the run was broken: this is crash 1 again, not 2
    spit(path + ".boot-active", "starting\n");
    spit(path + ".boot-crashes", "1\n");
    {
        auto s = oc_session(path, nullptr);   // two real crashes in a row: safe
        CHECK(s->boot_safe_mode());
        // the user then picks a custom setting and leaves from the splash: the next launch must not fire again


    }
    st::Settings custom;
    custom.docked.msaa = st::MsaaMode::X2;
    CHECK(st::save_to_file(path, custom));
    {
        auto s = oc_session(path, nullptr);
        CHECK(!s->boot_safe_mode() && s->menu().working().docked.msaa == st::MsaaMode::X2 && s->menu().notice_text().empty());
    }
}
