// SPDX-License-Identifier: GPL-3.0-or-later
#include "scenes.hpp"

#include <cstdint>

#include "frame_hud.hpp"
#include "menu_view.hpp"
#include "overlay.hpp"

namespace ngb::overlay {
namespace {

using ngb::settings::Diagnostics;
using ngb::settings::Settings;

struct Setup {
    Settings s;
    Menu* m = nullptr;
};

// A menu whose saved copy is the defaults, then a few edits, so the change markers show.
void make_menu(Menu& m, Page p, int focus) {
    m.caps.two_tick = true;
    m.open();
    m.set_value(Field::Bloom, 0);
    m.set_value(Field::Aniso, 3);       // 8x, applied at the next frame
    m.set_value(Field::Layout, 0);      // Switch (Nintendo labels): the default is Xbox, so the row shows as changed
    m.set_page(p);
    m.set_focus(focus);
}

void menu_scene(DrawList& dl, int w, int h, Page p, int focus, bool docked, const char* lang, bool large, bool hc) {
    Settings s;
    s.general.language = lang;
    Menu m(s, docked ? ngb::settings::OperationMode::Docked : ngb::settings::OperationMode::Handheld);
    make_menu(m, p, focus);
    if (large) m.set_value(Field::LargeText, 1);
    if (hc) m.set_value(Field::HighContrast, 1);
    Diagnostics d;
    d.warnings = {"line 12: [docked] anisotropic = 3 is not allowed, using default 4",
                  "line 31: unknown key 'bloom_strength' ignored",
                  "migrated config_version 1 -> 2"};
    m.set_diagnostics(d);
    m.set_page(p);
    m.set_focus(focus);
    draw_menu(m, dl, w, h);
}

void b_graphics_docked(DrawList& d) { menu_scene(d, 1280, 720, Page::Graphics, 1, true, "en", false, false); }
void b_graphics_handheld(DrawList& d) { menu_scene(d, 1280, 720, Page::Graphics, 3, false, "en", false, false); }
void b_performance(DrawList& d) { menu_scene(d, 1280, 720, Page::Performance, 1, true, "en", false, false); }
void b_input(DrawList& d) { menu_scene(d, 1280, 720, Page::Input, 1, true, "en", false, false); }
void b_general(DrawList& d) { menu_scene(d, 1280, 720, Page::General, 0, true, "en", false, false); }
void b_info(DrawList& d) { menu_scene(d, 1280, 720, Page::Info, 0, true, "en", false, false); }
void b_save(DrawList& d) { menu_scene(d, 1280, 720, Page::Save, 0, true, "en", false, false); }
void b_graphics_es(DrawList& d) { menu_scene(d, 1280, 720, Page::Graphics, 3, true, "es", false, false); }
void b_performance_es(DrawList& d) { menu_scene(d, 1280, 720, Page::Performance, 1, true, "es", false, false); }
void b_graphics_large_hc(DrawList& d) { menu_scene(d, 1280, 720, Page::Graphics, 1, true, "en", true, true); }
void b_general_es_large(DrawList& d) { menu_scene(d, 1280, 720, Page::General, 0, true, "es", true, false); }
// Cheats page: the one-time notice, then the list with the master on and one synthetic row on (labels are placeholders).
void cheats_scene(DrawList& d, bool accepted, const char* lang) {
    Settings s;
    s.general.language = lang;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.caps.two_tick = true;
    m.open();
    m.hooks.cheat_master = [](bool) { return true; };
    m.hooks.cheat_row = [](int, bool) { return true; };
    m.set_cheat_rows({{"row-a", "Example cheat A", "A placeholder row from the demo table."},
                      {"row-b", "Example cheat B", ""},
                      {"row-c", "Example cheat C", "Another placeholder."}});
    m.set_page(Page::Cheats);
    if (accepted) {
        m.set_focus(3);
        m.handle(Nav::Accept);
        m.set_value(Field::CheatsMaster, 1);
        m.set_value(Field::CheatRow0, 1);
        m.set_focus(2);
    }
    draw_menu(m, d, 1280, 720);
}
void b_cheats_notice(DrawList& d) { cheats_scene(d, false, "en"); }
void b_cheats_en(DrawList& d) { cheats_scene(d, true, "en"); }
void b_cheats_es(DrawList& d) { cheats_scene(d, true, "es"); }
void b_graphics_1080(DrawList& d) { menu_scene(d, 1920, 1080, Page::Graphics, 1, true, "en", false, false); }
// Experiments page: shadows set to map (restart needed), room reverb forced on (live), after an Export logs.
void experiments_scene(DrawList& d, const char* lang, bool focus_export) {
    Settings s;
    s.general.language = lang;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.hooks.experiment = [](const std::string&, const std::string&, bool, std::string*) { return true; };
    m.hooks.export_logs = [](std::string* p) { *p = "sdmc:/switch/ngb-switch/ngb-logs-20261222-041500.txt"; return true; };
    std::vector<std::string> boot(experiments().size());
    boot[2] = "1";   // NGB_IO_NONBLOCK=1 already in the file at launch
    m.set_experiment_values(boot);
    m.open();
    m.set_page(Page::Experiments);
    m.set_value(Field::Exp5, 1);    // NGB_PGRAPH_SHADOWS=map
    m.set_value(Field::Exp8, 1);    // NGB_APU_REVERB=1 (live)
    const std::vector<ItemView> it = m.items();
    for (std::size_t i = 0; i < it.size(); ++i)
        if (it[i].field == Field::ActExportLogs) m.set_focus(static_cast<int>(i));
    m.handle(Nav::Accept);
    m.update(9000);                 // the status line has cleared; the path stays on the row
    if (!focus_export) m.set_focus(6);   // the shadows row (else the focus stays on Export logs: the list scrolls down)
    draw_menu(m, d, 1280, 720);
}
void b_experiments_en(DrawList& d) { experiments_scene(d, "en", true); }
void b_experiments_es(DrawList& d) { experiments_scene(d, "es", false); }

void b_input_custom(DrawList& d) {
    Settings s;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.open();
    m.set_page(Page::Input);
    m.set_value(Field::Layout, 3);
    m.set_value(Field::MapA, 0);        // Xbox A on Switch A; Xbox B takes Switch B
    m.set_value(Field::MapY, 7);        // Xbox Y on ZR; Xbox RT takes Switch X
    m.set_focus(5);
    draw_menu(m, d, 1280, 720);
}

// Performance page with the opt-in overclock: Mild selected for this session and remembered in the file (the profile is offered
// again next launch but never applied by itself). A stub hook stands in for the clock backend.
void overclock_scene(DrawList& d, const char* lang, bool remembered) {
    Settings s;
    s.general.language = lang;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.hooks.overclock = [](ngb::settings::OverclockProfile, std::string*) { return true; };
    m.open();
    m.set_page(Page::Performance);
    m.set_value(Field::Overclock, 1);
    if (remembered) m.set_value(Field::OverclockRemember, 1);
    m.set_focus(5);
    draw_menu(m, d, 1280, 720);
}
// OC-1: menu closed, the remembered profile was just applied at launch; the footer notice is a strip at the bottom edge.
void b_overclock_notice_en(DrawList& d) {
    Settings s;
    OverlayController c(s, ngb::settings::OperationMode::Docked);
    c.menu.notice(Str::NoticeOcRemembered, "Mild");
    c.draw(d, 1280, 720);
}
void b_overclock_en(DrawList& d) { overclock_scene(d, "en", true); }
void b_overclock_es(DrawList& d) { overclock_scene(d, "es", false); }

void b_graphics_quality(DrawList& d) {
    Settings s;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.caps.two_tick = true;
    m.open();
    m.set_value(Field::Quality, 2);     // Quality: 1200p, 8x, MSAA 2x (starts the keep-or-revert dialog, accepted below)
    m.handle(Nav::Accept);
    m.set_value(Field::Aniso, 4);       // 16x: no preset matches any more
    m.set_page(Page::Graphics);
    m.set_focus(1);
    draw_menu(m, d, 1280, 720);
}

void b_graphics_enhanced(DrawList& d) {
    Settings s;
    s.general.language = "es";
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.caps.two_tick = true;
    m.set_headroom(true);
    m.open();
    m.set_value(Field::Quality, 3);
    m.handle(Nav::Accept);
    m.set_page(Page::Graphics);
    m.set_focus(1);
    draw_menu(m, d, 1280, 720);
}

// Synthetic frames: 60 fps budget, a slow stretch and two hitches, so the warning shows.
void b_hud_over(DrawList& d) {
    FrameHud h;
    std::uint32_t rng = 777;
    for (int i = 0; i < 120; ++i) {
        rng = rng * 1664525u + 1013904223u;
        double ms = 16.7 + ((rng >> 16) % 100) / 100.0 * 0.6;
        if (i >= 70) ms = 20.5 + ((rng >> 16) % 100) / 100.0 * 2.0;
        if (i == 40 || i == 95) ms = 41.0;
        h.push(FrameSample{ms, 0});
    }
    h.draw(d, 1280, 720, Lang::En, false, frame_budget_ms(true), 2);
}

void b_hud_ok_es_hc(DrawList& d) {
    FrameHud h;
    for (int i = 0; i < 90; ++i) h.push(FrameSample{i % 2 ? 33.4 : 33.3, 21.0});
    h.draw(d, 1280, 720, Lang::Es, true, frame_budget_ms(false), 2);
}

void b_confirm(DrawList& d) {
    Settings s;
    Menu m(s, ngb::settings::OperationMode::Docked);
    m.open();
    m.set_value(Field::ResPreset, 2);  // 720p: risky, starts the keep-or-revert dialog
    m.update(3200);
    draw_menu(m, d, 1280, 720);
}

void b_perf(DrawList& d) {
    PerfOverlay p;
    std::uint32_t rng = 12345;
    for (int i = 0; i < 150; ++i) {
        rng = rng * 1664525u + 1013904223u;
        double jitter = ((rng >> 16) % 100) / 100.0;  // 0..0.99 ms
        double frame = 16.7 + jitter * 0.4;
        if (i % 37 == 20) frame = 33.4;
        if (i == 90) frame = 52.0;
        p.push(PerfSample{frame, 8.6 + jitter * 1.5, 11.8 + jitter * 2.0});
    }
    p.set_pacer_counters(3, 150, gfx::RateMode::Fps60);
    p.draw(d, 1280, 720, Lang::En, false, 2);
}

void b_perf_es_hc(DrawList& d) {
    PerfOverlay p;
    for (int i = 0; i < 120; ++i) p.push(PerfSample{i % 2 ? 33.4 : 33.3, 21.0, 28.5});
    p.set_pacer_counters(0, 120, gfx::RateMode::FullSpeed30);
    p.draw(d, 1280, 720, Lang::Es, true, 2);
}

}  // namespace

const std::vector<Scene>& scenes() {
    static const std::vector<Scene> v = {
        {"graphics-docked-en", 1280, 720, "Graphics page, editing the docked profile (edited rows marked *)", b_graphics_docked},
        {"graphics-handheld-en", 1280, 720, "Graphics page, handheld console mode, resolution scale row greyed", b_graphics_handheld},
        {"performance-en", 1280, 720, "Performance page: frame-rate mode, V-Sync, performance overlay", b_performance},
        {"overclock-en", 1280, 720, "Performance page: opt-in Overclock (Mild chosen, remembered), heat/battery/stability warning", b_overclock_en},
        {"overclock-notice-en", 1280, 720, "Menu closed: footer notice 'Overclock: Mild (remembered)' after a remembered profile was applied at launch", b_overclock_notice_en},
        {"overclock-es", 1280, 720, "Performance page in Spanish: Overclock Mild chosen, not remembered", b_overclock_es},
        {"input-en", 1280, 720, "Input page", b_input},
        {"cheats-notice-en", 1280, 720, "Cheats page: the one-time notice before the list", b_cheats_notice},
        {"cheats-en", 1280, 720, "Cheats page: master on, one placeholder row on (greyed rows when the master is off)", b_cheats_en},
        {"cheats-es", 1280, 720, "Cheats page in Spanish", b_cheats_es},
        {"general-en", 1280, 720, "General page", b_general},
        {"experiments-en", 1280, 720, "Lab page (Experiments), scrolled down: restart note and Export logs with the path it wrote", b_experiments_en},
        {"experiments-es", 1280, 720, "Lab page (Experiments) in Spanish: A/B switches of ngb-env.txt (yellow: restart needed, green: live)", b_experiments_es},
        {"info-en", 1280, 720, "Info page with warnings from loading", b_info},
        {"save-en", 1280, 720, "Save page with unsaved and pending changes", b_save},
        {"graphics-es", 1280, 720, "Graphics page in Spanish", b_graphics_es},
        {"performance-es", 1280, 720, "Performance page in Spanish", b_performance_es},
        {"graphics-large-contrast", 1280, 720, "Large text and high contrast", b_graphics_large_hc},
        {"general-es-large", 1280, 720, "Spanish, large text (compact tab header, scrolling)", b_general_es_large},
        {"graphics-1080", 1920, 1080, "Graphics page at 1920x1080 (docked output)", b_graphics_1080},
        {"input-custom-en", 1280, 720, "Input page with the Custom layout: one row per Xbox input, the diagram follows the table", b_input_custom},
        {"graphics-quality-en", 1280, 720, "Graphics page: quality preset row showing Custom after an override", b_graphics_quality},
        {"graphics-enhanced-es", 1280, 720, "Graphics page in Spanish: Enhanced (experimental) with its note", b_graphics_enhanced},
        {"frame-hud-over", 1280, 720, "Frame-time readout over a synthetic 60 fps budget: slow stretch, two hitches, warning", b_hud_over},
        {"frame-hud-ok-es-contrast", 1280, 720, "Frame-time readout, Spanish, high contrast, steady 30 fps within budget", b_hud_ok_es_hc},
        {"confirm", 1280, 720, "Keep-or-revert dialog after a resolution change", b_confirm},
        {"perf-overlay", 1280, 720, "Performance overlay (60 fps with one 52 ms hitch)", b_perf},
        {"perf-overlay-es-contrast", 1280, 720, "Performance overlay, Spanish, high contrast, 2-tick 30 fps", b_perf_es_hc},
    };
    return v;
}

Image render_scene(const Scene& s) {
    Image img(s.w, s.h);
    fill_test_backdrop(img);
    DrawList dl;
    s.build(dl);
    render(dl, img);
    return img;
}

}  // namespace ngb::overlay
