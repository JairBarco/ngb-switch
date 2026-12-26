// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_menu"
#include "helpers.hpp"

#include <algorithm>
#include <cstdio>

#include "../../src/settings/settings.hpp"

using namespace ovt;

static Menu make(Settings s = Settings(), OperationMode mode = OperationMode::Docked) {
    Menu m(s, mode);
    m.caps.show_unwired_options = true;   // these tests exercise the menu's mechanics on rows that, in the console build, are greyed
    m.caps.shadows_live = true;
    m.open();
    return m;
}

TEST(page_layout_and_defaults) {
    Menu m = make();
    CHECK(m.is_open());
    CHECK(m.page() == Page::Graphics);
    auto g = m.items(Page::Graphics);
    CHECK(g.size() == 17);   // + Renderer (RC13), Upscaling (rc11 FSR1, greyed out outside Performance), Movie upscaling (v14), Stable 30 (v16), Even 30 pacing (v17)
    CHECK(g[0].field == Field::EditProfile && g[0].policy == ApplyPolicy::Local);
    CHECK(find_item(g, Field::ResPreset)->value == "Auto");
    CHECK(find_item(g, Field::Aniso)->value == "4x");
    CHECK(find_item(g, Field::Shadows)->value == "On");   // Shadows: a toggle (shadow maps on by default)
    CHECK(find_item(g, Field::ResScale)->value == "2.00x (960p)");
    CHECK(m.items(Page::Performance).size() == 10);
    CHECK(m.items(Page::Input).size() == 9);
    CHECK(m.items(Page::General).size() == 8);  // + Room reverb (ADR 0047), + Profiler (RC12)
    CHECK(m.items(Page::Save).size() == 5);
    CHECK(find_item(m.items(Page::Input), Field::DeadzoneLeft)->value == "15%");
    CHECK(!m.dirty() && m.pending_count() == 0);
    CHECK(m.editing_profile() == 0);  // docked console: editing docked
    CHECK(make(Settings(), OperationMode::Handheld).editing_profile() == 1);
}

TEST(toggle_applies_immediately_and_tracks_change) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    CHECK(focus_field(m, Field::Bloom));
    CHECK(find_item(m.items(), Field::Bloom)->policy == ApplyPolicy::Immediate);
    m.handle(Nav::Right);
    CHECK(!m.working().docked.bloom);
    CHECK(!m.applied().docked.bloom);
    CHECK(m.working().handheld.bloom);  // the other profile is untouched
    CHECK(r.applies == 1 && !r.last_applied.docked.bloom);
    CHECK(m.dirty() && m.page_dirty(Page::Graphics) && !m.page_dirty(Page::Input));
    CHECK(find_item(m.items(), Field::Bloom)->changed);
    CHECK(!find_item(m.items(), Field::Shadows)->changed);
    m.handle(Nav::Accept);  // A toggles back
    CHECK(m.working().docked.bloom);
    CHECK(!m.dirty());
    CHECK(!find_item(m.items(), Field::Bloom)->changed);
}

TEST(anisotropy_and_msaa_apply_live_by_default) {
    Menu m = make();
    CHECK(focus_field(m, Field::Aniso));
    CHECK(find_item(m.items(), Field::Aniso)->policy == ApplyPolicy::Immediate);
    CHECK(focus_field(m, Field::Msaa));
    CHECK(find_item(m.items(), Field::Msaa)->policy == ApplyPolicy::Immediate);
    m.caps.shadows_live = false;
    CHECK(find_item(m.items(), Field::Shadows)->policy == ApplyPolicy::Later);
}

TEST(options_without_a_consumer_are_not_listed_and_the_wired_ones_are) {
    Menu m(Settings(), OperationMode::Docked);   // the console build's capabilities
    m.open();
    const Field hidden[] = {Field::VSync, Field::Bloom, Field::PostProcessing, Field::LowerDetail, Field::Hud};
    const Field wired[] = {Field::Shadows, Field::MasterVolume, Field::RoomReverb, Field::CameraSens, Field::InvertY, Field::Aniso, Field::Msaa, Field::ResPreset,
                           Field::Widescreen, Field::FpsMode, Field::Rumble};
    for (Field f : hidden) {
        bool seen = false;
        for (Page p : {Page::Graphics, Page::Performance, Page::Input, Page::General}) seen |= find_item(m.items(p), f) != nullptr;
        CHECK(!seen);
    }
    for (Field f : wired) {
        bool seen = false;
        for (Page p : {Page::Graphics, Page::Performance, Page::Input, Page::General}) seen |= find_item(m.items(p), f) != nullptr;
        CHECK(seen);
    }
    // the keys survive in the settings (a file that sets them still parses and round-trips)
    CHECK(m.working().docked.bloom);
    m.caps.show_unwired_options = true;   // a front end that wires them gets the rows back
    CHECK(find_item(m.items(Page::Graphics), Field::Bloom) != nullptr);
}

TEST(restart_needed_fields_wait_until_applied) {
    Menu m = make();
    m.caps.aniso_live = false;   // a renderer that cannot change samplers live
    Recorder r;
    r.attach(m);
    CHECK(focus_field(m, Field::Aniso));
    CHECK(find_item(m.items(), Field::Aniso)->policy == ApplyPolicy::Later);
    m.handle(Nav::Right);  // 4x -> 8x
    CHECK(m.working().docked.anisotropic == 8);
    CHECK(m.applied().docked.anisotropic == 4);
    CHECK(r.applies == 0);
    CHECK(m.pending_count() == 1);
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActApply));
    CHECK(find_item(m.items(), Field::ActApply)->value == "1");
    m.handle(Nav::Accept);
    CHECK(m.applied().docked.anisotropic == 8 && r.applies == 1 && m.pending_count() == 0);
    CHECK(m.status() == "Applied");
    m.handle(Nav::Accept);
    CHECK(m.status() == "Nothing pending" && r.applies == 1);
    // capabilities can make a field live
    Menu live = make();
    live.caps.shadows_live = true;
    live.set_page(Page::Graphics);
    CHECK(find_item(live.items(), Field::Shadows)->policy == ApplyPolicy::Immediate);
}

TEST(save_clears_dirty_and_failure_keeps_it) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_value(Field::Bloom, 0);
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActSave));
    r.save_ok = false;
    m.handle(Nav::Accept);
    CHECK(r.saves == 1 && m.dirty());
    CHECK(m.status() == "Save failed: disk full");
    r.save_ok = true;
    m.handle(Nav::Accept);
    CHECK(r.saves == 2 && !m.dirty() && m.status() == "Saved to file");
    CHECK(!r.last_saved.docked.bloom);
    CHECK(!m.saved().docked.bloom);
    m.update(5000);  // status message expires
    CHECK(m.status().empty());
    Menu nohook = make();
    nohook.set_page(Page::Save);
    nohook.handle(Nav::Accept);
    CHECK(nohook.status() == "Not available in this build");
}

TEST(discard_restores_saved_state) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_value(Field::Bloom, 0);
    m.set_value(Field::Rumble, 50);
    m.set_value(Field::Aniso, 0);
    CHECK(m.dirty());
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActDiscard));
    m.handle(Nav::Accept);
    CHECK(!m.dirty());
    CHECK(m.working().docked.bloom && m.applied().docked.bloom && m.working().input.rumble_strength == 100);
    CHECK(r.last_applied.input.rumble_strength == 100);
    CHECK(m.status() == "Unsaved changes discarded");
}

TEST(number_steps_and_limits_follow_the_schema) {
    Menu m = make();
    m.set_page(Page::Input);
    CHECK(focus_field(m, Field::DeadzoneLeft));
    m.handle(Nav::Right);
    CHECK(m.value_of(Field::DeadzoneLeft) == 20 && m.working().input.deadzone_left == 0.20);
    for (int i = 0; i < 30; ++i) m.handle(Nav::Right);
    CHECK(m.working().input.deadzone_left == 0.9);   // schema maximum
    auto it = *find_item(m.items(), Field::DeadzoneLeft);
    CHECK(!it.can_inc && it.can_dec);
    for (int i = 0; i < 30; ++i) m.handle(Nav::Left);
    CHECK(m.working().input.deadzone_left == 0.0);   // schema minimum
    CHECK(focus_field(m, Field::Rumble));
    m.handle(Nav::Left);
    CHECK(m.working().input.rumble_strength == 90);
    for (int i = 0; i < 20; ++i) m.handle(Nav::Left);
    CHECK(m.working().input.rumble_strength == 0);
    m.set_value(Field::Rumble, 1000);                 // direct sets clamp too
    CHECK(m.working().input.rumble_strength == 100);
    m.set_value(Field::DeadzoneRight, -5);
    CHECK(m.working().input.deadzone_right == 0.0);
    // values written are always valid for the library: round trip through to_toml/load
    auto lr = ngb::settings::load_from_string(ngb::settings::to_toml(m.working()));
    CHECK(lr.diag.ok() && lr.diag.warnings.empty());
}

TEST(resolution_scale_row_needs_the_scale_preset) {
    Menu m = make();
    auto g = m.items();
    CHECK(!find_item(g, Field::ResScale)->focusable);
    CHECK(find_item(g, Field::ResScale)->policy == ApplyPolicy::ReadOnly);
    CHECK(focus_field(m, Field::ResPreset));
    m.handle(Nav::Down);  // skips the disabled row
    CHECK(m.items()[m.focus()].field == Field::Aniso);
    m.set_value(Field::ResPreset, 4);
    m.handle(Nav::Accept);  // dismiss dialog (keep)
    CHECK(find_item(m.items(), Field::ResScale)->focusable);
    CHECK(focus_field(m, Field::ResScale));
    m.handle(Nav::Right);  // 2.00 -> 2.25 = 1080 lines: no dialog
    CHECK(!m.confirming());
    m.handle(Nav::Right);  // 2.50 = 1200 lines: heavy, asks
    CHECK(m.confirming());
    m.handle(Nav::Accept);
    for (int i = 0; i < 40; ++i) {
        m.handle(Nav::Right);
        if (m.confirming()) m.handle(Nav::Accept);
    }
    CHECK(m.working().docked.resolution_scale == 4.5);
    CHECK(find_item(m.items(), Field::ResScale)->value == "4.50x (2160p)");
    for (int i = 0; i < 40; ++i) m.handle(Nav::Left);  // going down never asks
    CHECK(!m.confirming() && m.working().docked.resolution_scale == 0.5);
}

TEST(off_grid_values_snap_to_the_step_grid) {
    Settings s;
    s.docked.resolution_preset = ngb::settings::ResolutionPreset::Scale;
    s.docked.resolution_scale = 1.37;
    Menu m = make(s);
    CHECK(focus_field(m, Field::ResScale));
    m.handle(Nav::Right);
    CHECK(m.value_of(Field::ResScale) == 150);
    m.handle(Nav::Accept);  // keep
    Settings s2 = s;
    Menu m2 = make(s2);
    CHECK(focus_field(m2, Field::ResScale));
    m2.handle(Nav::Left);
    CHECK(m2.value_of(Field::ResScale) == 125);
}

TEST(risky_change_asks_to_keep_and_reverts_on_timeout) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_value(Field::ResPreset, 2);  // 720p
    CHECK(m.confirming());
    CHECK(m.confirm_remaining_ms() == 10000);
    CHECK(m.applied().docked.resolution_preset == ngb::settings::ResolutionPreset::P720);
    CHECK(r.applies == 1);
    m.update(9999);
    CHECK(m.confirming() && m.confirm_remaining_ms() == 1);
    CHECK(!m.close());  // cannot close while the dialog is up
    CHECK(m.is_open());
    m.update(1);
    CHECK(!m.confirming());
    CHECK(m.working().docked.resolution_preset == ngb::settings::ResolutionPreset::Auto);
    CHECK(m.applied().docked.resolution_preset == ngb::settings::ResolutionPreset::Auto);
    CHECK(r.applies == 2 && r.last_applied.docked.resolution_preset == ngb::settings::ResolutionPreset::Auto);
    CHECK(m.status() == "Reverted");
    CHECK(!m.dirty());
}

TEST(risky_change_keep_and_back) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_value(Field::VSync, 0);
    CHECK(m.confirming());
    // while the dialog is up only Accept / Back act
    m.handle(Nav::Right);
    m.handle(Nav::PageNext);
    CHECK(m.page() == Page::Graphics && m.confirming());
    m.handle(Nav::Accept);
    CHECK(!m.confirming() && !m.working().docked.vsync && !m.applied().docked.vsync);
    CHECK(m.close());
    m.open();
    m.set_value(Field::VSync, 1);
    CHECK(m.confirming());
    m.handle(Nav::Back);  // B reverts at once
    CHECK(!m.confirming() && !m.working().docked.vsync);
}

TEST(second_risky_edit_keeps_the_first_snapshot) {
    Menu m = make();
    m.set_value(Field::ResPreset, 2);
    m.update(6000);
    m.set_value(Field::ResPreset, 1);  // another risky edit while waiting: timer restarts, snapshot stays the original
    CHECK(m.confirming() && m.confirm_remaining_ms() == 10000);
    m.update(10000);
    CHECK(m.working().docked.resolution_preset == ngb::settings::ResolutionPreset::Auto);
}

TEST(risky_flag_not_raised_for_safe_or_inactive_edits) {
    Menu m = make();
    m.set_value(Field::Bloom, 0);
    m.set_value(Field::Rumble, 20);
    CHECK(!m.confirming());
    // editing the handheld profile while docked cannot black-screen the user: no dialog
    m.handle(Nav::SwitchProfile);
    CHECK(m.editing_profile() == 1);
    m.set_value(Field::ResPreset, 1);
    CHECK(!m.confirming());
    CHECK(m.applied().handheld.resolution_preset == ngb::settings::ResolutionPreset::P480);
}

TEST(fps_mode_choices_and_two_tick) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_page(Page::Performance);
    CHECK(focus_field(m, Field::FpsMode));
    CHECK(find_item(m.items(), Field::FpsMode)->value == "60 fps");
    m.handle(Nav::Right);
    CHECK(m.working().docked.fps_mode == FpsChoice::Present30 && m.fps_choice(0) == FpsChoice::Present30);
    CHECK(find_item(m.items(), Field::FpsMode)->value == "30 (no CPU saving)");  // present cap, ADR 0004
    CHECK(m.confirming());
    m.handle(Nav::Accept);
    m.handle(Nav::Right);  // 2-tick is not supported by this build: skipped, wraps to 60
    CHECK(m.working().docked.fps_cap() == 60 && m.fps_choice(0) == FpsChoice::Fps60);
    m.handle(Nav::Accept);
    m.set_value(Field::FpsMode, 2);
    CHECK(m.working().docked.fps_cap() == 60);  // refused
    m.caps.two_tick = true;
    m.set_value(Field::FpsMode, 2);
    CHECK(m.working().docked.fps_mode == FpsChoice::TwoTick30 && m.working().handheld.fps_mode == FpsChoice::Fps60);
    CHECK(m.fps_choice(0) == FpsChoice::TwoTick30);
    CHECK(r.last_applied.docked.fps_mode == FpsChoice::TwoTick30);  // persisted through the schema (settings v3)
    CHECK(find_item(m.items(), Field::FpsMode)->value == "30 fps (2-tick)");
    m.handle(Nav::Accept);
    m.handle(Nav::Right);  // wraps 2-tick -> 60
    CHECK(m.working().docked.fps_mode == FpsChoice::Fps60);
}

TEST(profile_switching_and_mode_following) {
    Menu m = make(Settings(), OperationMode::Docked);
    CHECK(m.active_profile() == 0 && m.editing_profile() == 0);
    m.set_console_mode(OperationMode::Handheld);   // undocked while the menu is open: editing follows
    CHECK(m.active_profile() == 1 && m.editing_profile() == 1);
    m.handle(Nav::SwitchProfile);                  // user picks docked manually
    CHECK(m.editing_profile() == 0);
    m.set_console_mode(OperationMode::Docked);
    m.set_console_mode(OperationMode::Handheld);
    CHECK(m.editing_profile() == 0);               // no longer follows
    CHECK(find_item(m.items(), Field::Bloom)->policy == ApplyPolicy::Inactive);
    CHECK(focus_field(m, Field::EditProfile));
    m.handle(Nav::Reset);                          // reset on the selector: back to following the console
    CHECK(m.editing_profile() == 1);
    CHECK(find_item(m.items(), Field::Bloom)->policy == ApplyPolicy::Immediate);
    // forced profile selection changes which profile is active
    m.set_page(Page::General);
    CHECK(focus_field(m, Field::ProfileSelect));
    m.handle(Nav::Right);  // Auto -> Handheld
    CHECK(m.working().general.profile_select == ngb::settings::ProfileSelect::Handheld);
    m.handle(Nav::Right);  // -> Docked
    CHECK(m.active_profile() == 0);
}

TEST(edits_go_to_the_edited_profile_only) {
    Menu m = make(Settings(), OperationMode::Handheld);
    CHECK(m.editing_profile() == 1);
    m.set_value(Field::Aniso, 4);  // 16x
    CHECK(m.working().handheld.anisotropic == 16 && m.working().docked.anisotropic == 4);
    m.handle(Nav::SwitchProfile);
    CHECK(find_item(m.items(), Field::Aniso)->value == "4x");
    CHECK(find_item(m.items(), Field::Aniso)->changed == false);
    m.handle(Nav::SwitchProfile);
    CHECK(find_item(m.items(), Field::Aniso)->value == "16x" && find_item(m.items(), Field::Aniso)->changed);
}

// Upscaling (rc11 FSR1): a live per-profile toggle, enabled only while the edited profile is on the Performance preset;
// on any other preset the row is greyed out ("Performance preset only"), cannot be changed, and the stored value is kept.
// Switching the preset never changes the key.
TEST(upscaling_toggle_only_in_performance) {
    Menu m = make(Settings(), OperationMode::Handheld);
    auto row = [](const Menu& mm) { const auto it = mm.items(Page::Graphics); const ItemView* p = find_item(it, Field::Upscaling); return p ? *p : ItemView{}; };
    ItemView v = row(m);
    const ItemView* u = &v;
    CHECK(u->field == Field::Upscaling && !u->focusable && u->policy == ApplyPolicy::ReadOnly && u->value == "Performance preset only");
    m.set_value(Field::Upscaling, 1);
    CHECK(!m.working().handheld.upscaling && !m.dirty());
    int applies = 0;
    m.hooks.apply = [&](const Settings& s) { ++applies; CHECK(s.handheld.upscaling == m.applied().handheld.upscaling); };
    m.set_value(Field::Quality, static_cast<int>(ngb::settings::QualityPreset::Performance));
    v = row(m);
    CHECK(u->focusable && u->policy == ApplyPolicy::Immediate && u->value == "Off");
    const int before = applies;
    m.set_value(Field::Upscaling, 1);
    CHECK(m.working().handheld.upscaling && m.applied().handheld.upscaling && applies == before + 1);   // live
    CHECK(!m.working().docked.upscaling);   // per profile
    v = row(m);
    CHECK(u->value == "On" && u->changed && m.dirty());
    m.set_value(Field::Quality, static_cast<int>(ngb::settings::QualityPreset::Balanced));
    v = row(m);
    CHECK(!u->focusable && u->value == "Performance preset only" && m.working().handheld.upscaling);
    m.set_value(Field::Upscaling, 0);
    CHECK(m.working().handheld.upscaling);   // refused off Performance
    Settings es;
    es.general.language = "es";
    Menu e = make(es, OperationMode::Handheld);
    v = row(e);
    CHECK(u->label == "Escalado (FSR 1)" && u->value == "Solo con el ajuste Rendimiento");
}

// Movie upscaling (settings v14): a live per-profile toggle on every preset, on by default; choosing a preset keeps it.
TEST(movie_upscaling_toggle_on_every_preset) {
    Menu m = make(Settings(), OperationMode::Docked);
    auto row = [](const Menu& mm) { const auto it = mm.items(Page::Graphics); const ItemView* p = find_item(it, Field::MovieUpscaling); return p ? *p : ItemView{}; };
    ItemView v = row(m);
    CHECK(v.field == Field::MovieUpscaling && v.focusable && v.policy == ApplyPolicy::Immediate && v.value == "On");
    int applies = 0;
    m.hooks.apply = [&](const Settings& s) { ++applies; CHECK(s.docked.movie_upscaling == m.applied().docked.movie_upscaling); };
    m.set_value(Field::MovieUpscaling, 0);
    CHECK(!m.working().docked.movie_upscaling && !m.applied().docked.movie_upscaling && applies == 1);   // live
    CHECK(m.working().handheld.movie_upscaling);   // per profile
    v = row(m);
    CHECK(v.value == "Off" && v.changed && m.dirty());
    for (int q = 0; q < 4; ++q) {
        m.set_value(Field::Quality, q);
        v = row(m);
        CHECK(v.focusable && v.value == "Off" && !m.working().docked.movie_upscaling);
    }
    m.set_value(Field::MovieUpscaling, 1);
    CHECK(m.working().docked.movie_upscaling);
    Settings es;
    es.general.language = "es";
    Menu e = make(es, OperationMode::Handheld);
    v = row(e);
    CHECK(v.label == "Escalado de vídeos (FSR 1)" && v.value == "Sí");
}

// Even 30 pacing (settings v17): a live per-profile toggle on every preset, off by default.
TEST(even30_toggle_on_every_preset) {
    Menu m = make(Settings(), OperationMode::Handheld);
    auto row = [](const Menu& mm) { const auto it = mm.items(Page::Graphics); const ItemView* p = find_item(it, Field::Even30); return p ? *p : ItemView(); };
    ItemView v = row(m);
    CHECK(v.field == Field::Even30 && v.focusable && v.policy == ApplyPolicy::Immediate && v.value == "Off");
    int applies = 0;
    m.hooks.apply = [&](const Settings& s) { ++applies; CHECK(s.handheld.even30 == m.applied().handheld.even30); };
    m.set_value(Field::Even30, 1);
    CHECK(m.working().handheld.even30 && m.applied().handheld.even30 && applies == 1);   // live
    CHECK(!m.working().docked.even30);                                                    // per profile
    CHECK(!m.working().handheld.stable30);                                                // its own key
    CHECK(row(m).value == "On");
}

// Stable 30 (settings v16): a live per-profile toggle on every preset, off by default; choosing a preset keeps it.
TEST(stable30_toggle_on_every_preset) {
    Menu m = make(Settings(), OperationMode::Handheld);
    auto row = [](const Menu& mm) { const auto it = mm.items(Page::Graphics); const ItemView* p = find_item(it, Field::Stable30); return p ? *p : ItemView{}; };
    ItemView v = row(m);
    CHECK(v.field == Field::Stable30 && v.focusable && v.policy == ApplyPolicy::Immediate && v.value == "Off");
    CHECK(v.label == "Stable 30 (adaptive, EXPERIMENTAL)");
    int applies = 0;
    m.hooks.apply = [&](const Settings& s) { ++applies; CHECK(s.handheld.stable30 == m.applied().handheld.stable30); };
    m.set_value(Field::Stable30, 1);
    CHECK(m.working().handheld.stable30 && m.applied().handheld.stable30 && applies == 1);   // live
    CHECK(!m.working().docked.stable30);   // per profile
    v = row(m);
    CHECK(v.value == "On" && v.changed && m.dirty());
    for (int q = 0; q < 4; ++q) {
        m.set_value(Field::Quality, q);
        v = row(m);
        CHECK(v.focusable && v.value == "On" && m.working().handheld.stable30);
    }
    Settings es;
    es.general.language = "es";
    Menu e = make(es, OperationMode::Docked);
    v = row(e);
    CHECK(v.label == "30 estable (adaptativo, EXPERIMENTAL)" && v.value == "No");
}

// Texture filtering (v15): the anisotropy row, Off for 1x (the game's sampler), live; presets set Off / 4x / 8x (/ 16x).
TEST(texture_filtering_row_per_preset) {
    Menu m = make(Settings(), OperationMode::Handheld);
    const auto row = [&]() { return *find_item(m.items(Page::Graphics), Field::Aniso); };
    CHECK(row().label == "Texture filtering" && row().value == "4x" && row().policy == ApplyPolicy::Immediate);
    const char* want[3] = {"Off", "4x", "8x"};   // Enhanced (16x) is locked behind its own confirmation
    for (int q = 0; q < 3; ++q) {
        m.set_value(Field::Quality, q);
        if (m.confirming()) m.handle(Nav::Accept);
        CHECK(row().value == want[q]);
    }
    Settings es;
    es.general.language = "es";
    Menu e = make(es, OperationMode::Handheld);
    CHECK(find_item(e.items(Page::Graphics), Field::Aniso)->label == "Filtrado de texturas");
}

// Shadows is an off/on toggle over shadow_quality: off stores Off, on restores the profile's Balanced level (docked
// Medium, handheld Low) and keeps a level that is already on; it applies at once (renderer quality).
TEST(shadows_toggle_maps_onto_shadow_quality) {
    Menu m = make(Settings(), OperationMode::Docked);
    CHECK(find_item(m.items(Page::Graphics), Field::Shadows)->value == "On");
    CHECK(find_item(m.items(Page::Graphics), Field::Shadows)->policy == ApplyPolicy::Immediate);
    m.set_value(Field::Shadows, 0);
    CHECK(m.working().docked.shadow_quality == ngb::settings::ShadowQuality::Off);
    CHECK(find_item(m.items(Page::Graphics), Field::Shadows)->value == "Off");
    m.set_value(Field::Shadows, 1);
    CHECK(m.working().docked.shadow_quality == ngb::settings::ShadowQuality::Medium);
    Settings hi;
    hi.handheld.shadow_quality = ngb::settings::ShadowQuality::High;
    Menu h = make(hi, OperationMode::Handheld);
    h.set_value(Field::Shadows, 1);
    CHECK(h.working().handheld.shadow_quality == ngb::settings::ShadowQuality::High);
    h.set_value(Field::Shadows, 0);
    h.set_value(Field::Shadows, 1);
    CHECK(h.working().handheld.shadow_quality == ngb::settings::ShadowQuality::Low);
}

TEST(reset_item_page_and_all) {
    Menu m = make(Settings(), OperationMode::Handheld);
    m.set_value(Field::Aniso, 4);
    m.set_value(Field::Shadows, 0);
    m.set_value(Field::Bloom, 0);
    CHECK(focus_field(m, Field::Aniso));
    m.handle(Nav::Reset);
    CHECK(m.working().handheld.anisotropic == 4);    // v15: Balanced 4x in both modes
    CHECK(m.working().handheld.shadow_quality == ngb::settings::ShadowQuality::Off);
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActResetPage));
    CHECK(find_item(m.items(), Field::ActResetPage)->value == "Graphics");
    m.handle(Nav::Accept);
    CHECK(m.working().handheld.shadow_quality == ngb::settings::ShadowQuality::Low && m.working().handheld.bloom);
    CHECK(!m.dirty());
    m.set_value(Field::Rumble, 10);
    m.set_page(Page::Input);
    m.set_page(Page::Save);
    CHECK(find_item(m.items(), Field::ActResetPage)->value == "Input");  // last edited page
    m.set_value(Field::Language, 2);
    CHECK(m.dirty());
    CHECK(focus_field(m, Field::ActResetAll));
    m.handle(Nav::Accept);
    CHECK(!m.dirty() && m.working().general.language == "auto" && m.working().input.rumble_strength == 100);
}

// Audit R15: the per-field data (kind, range, label, help, chip) is pinned, wherever it lives. NGB_OVERLAY_BLESS=1 rewrites the golden.
TEST(per_field_data_matches_the_golden) {
    const std::string now = describe_fields();
    std::string want;
    if (std::FILE* f = std::fopen("golden/fields.txt", "rb")) {
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) want.append(buf, n);
        std::fclose(f);
    }
    if (const char* e = std::getenv("NGB_OVERLAY_BLESS"); e && *e == '1') {
        if (std::FILE* f = std::fopen("golden/fields.txt", "wb")) { std::fwrite(now.data(), 1, now.size(), f); std::fclose(f); }
        want = now;
    }
    CHECK(now == want);
}

// RC13: the Renderer row on the Graphics page: Vulkan by default, deko3d marked experimental, a restart setting that
// reaches the file only through Save, hidden in a build without a second renderer.
TEST(renderer_row_is_an_experimental_restart_setting) {
    Menu m = make();
    CHECK(m.page() == Page::Graphics);
    const std::vector<ItemView> gi = m.items(Page::Graphics);
    const ItemView* r = find_item(gi, Field::Renderer);
    CHECK(r && r->value == "Vulkan" && r->chip == "EXP" && r->policy == ApplyPolicy::Later && !r->help.empty());
    Recorder rec;
    rec.attach(m);
    CHECK(focus_field(m, Field::Renderer));
    m.handle(Nav::Right);
    CHECK(m.working().general.renderer == ngb::settings::RendererBackend::Deko3d);
    const std::vector<ItemView> after = m.items(Page::Graphics);
    CHECK(find_item(after, Field::Renderer)->value == "deko3d (experimental)");
    CHECK(m.status() == "Renderer changes after saving and restarting the game");
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActSave));
    m.handle(Nav::Accept);
    CHECK(rec.saves == 1 && rec.last_saved.general.renderer == ngb::settings::RendererBackend::Deko3d);
    Menu es = make();
    CHECK(es.caps.renderer_choice);
    es.caps.renderer_choice = false;
    const std::vector<ItemView> hidden = es.items(Page::Graphics);
    CHECK(find_item(hidden, Field::Renderer) == nullptr);
}

// RC13: "Save and restart now" appears under the Renderer row only while the choice differs from what this launch opened and
// the front end can restart; it saves first and only then asks the front end to end the run.
TEST(restart_row_saves_then_restarts_only_when_the_renderer_changed) {
    Menu m = make();
    Recorder rec;
    rec.attach(m);
    int restarts = 0;
    bool chain = true;
    m.hooks.restart_request = [&] { ++restarts; return chain; };
    std::vector<ItemView> gi = m.items(Page::Graphics);
    CHECK(find_item(gi, Field::ActRestart) == nullptr);   // same renderer as the launch: no row
    m.set_value(Field::Renderer, 1);
    gi = m.items(Page::Graphics);
    CHECK(find_item(gi, Field::ActRestart) != nullptr && !find_item(gi, Field::ActRestart)->help.empty());
    CHECK(focus_field(m, Field::ActRestart));
    m.handle(Nav::Accept);
    CHECK(rec.saves == 1 && rec.last_saved.general.renderer == ngb::settings::RendererBackend::Deko3d && restarts == 1);
    CHECK(m.status() == "Restarting...");
    // a failed save never restarts
    Menu f = make();
    Recorder bad;
    bad.save_ok = false;
    bad.attach(f);
    f.hooks.restart_request = [&] { ++restarts; return false; };
    f.set_value(Field::Renderer, 1);
    CHECK(focus_field(f, Field::ActRestart));
    f.handle(Nav::Accept);
    CHECK(restarts == 1 && f.status().find("Save failed") == 0);
    // no front-end support: no row
    Menu n = make();
    n.set_value(Field::Renderer, 1);
    gi = n.items(Page::Graphics);
    CHECK(find_item(gi, Field::ActRestart) == nullptr);
    chain = false;
}

// RC13 Cheats page: a one-time notice first, the master switch is session-only, rows follow the table and are greyed while
// the master is off, a row that cannot apply goes back off, and nothing but the row preferences reaches the file.
TEST(cheats_page_notice_master_rows_and_preferences) {
    Menu m = make();
    Recorder rec;
    rec.attach(m);
    std::vector<std::pair<int, bool>> calls;
    bool master_calls = false, fail_row = false;
    m.hooks.cheat_master = [&](bool on) { master_calls = on; return true; };
    m.hooks.cheat_row = [&](int i, bool on) { calls.emplace_back(i, on); return !fail_row; };
    m.set_cheat_rows({{"god", "God mode", "Never lose health."}, {"ki", "Infinite ki", ""}});
    m.set_page(Page::Cheats);
    // the notice comes first: three Info lines and Continue; the list is not there yet
    std::vector<ItemView> v = m.items();
    CHECK(v.size() == 4 && v[0].field == Field::CheatsNote1 && v[3].field == Field::CheatsAck && v[3].kind == ItemKind::Action);
    CHECK(find_item(v, Field::CheatsMaster) == nullptr);
    CHECK(focus_field(m, Field::CheatsAck));
    m.handle(Nav::Accept);
    v = m.items();
    CHECK(find_item(v, Field::CheatsNote1) == nullptr && find_item(v, Field::CheatsMaster) && find_item(v, Field::CheatsBlockSaves));
    CHECK(find_item(v, Field::CheatsMaster)->value == "Off" && !m.cheats_master());
    CHECK(find_item(v, Field::CheatsBlockSaves)->value == "On");   // blocking is the default
    // rows are greyed while the master is off but can be wished (recorded) through the hook
    CHECK(find_item(v, Field::CheatRow0)->label == "God mode" && !find_item(v, Field::CheatRow0)->focusable);
    CHECK(find_item(v, Field::CheatRow1)->help == "Applies while Enable cheats is on.");   // default help for an empty one
    CHECK(find_item(v, Field::CheatRow2) == nullptr);
    m.handle(Nav::Up);
    CHECK(focus_field(m, Field::CheatsMaster));
    m.handle(Nav::Accept);
    CHECK(m.cheats_master() && master_calls);
    v = m.items();
    CHECK(find_item(v, Field::CheatRow0)->focusable);
    CHECK(focus_field(m, Field::CheatRow0));
    m.handle(Nav::Accept);
    CHECK(calls.size() == 1 && calls[0].first == 0 && calls[0].second && m.working().cheats.rows == "god");
    fail_row = true;
    CHECK(focus_field(m, Field::CheatRow1));
    m.handle(Nav::Accept);
    CHECK(m.working().cheats.rows == "god" && m.status() == "That cheat could not be applied");   // refused: back off
    // saving writes the preferences, never the master switch
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActSave));
    m.handle(Nav::Accept);
    CHECK(rec.saves == 1 && rec.last_saved.cheats.rows == "god" && rec.last_saved.cheats.block_saves);
    // outside kill (chord, crash): the master reads off again
    m.cheats_killed();
    CHECK(!m.cheats_master());
    // no table for this disc: one line says so, no rows
    Menu none = make();
    none.hooks.cheat_master = [](bool) { return true; };
    none.set_page(Page::Cheats);
    CHECK(focus_field(none, Field::CheatsAck));
    none.handle(Nav::Accept);
    v = none.items();
    CHECK(find_item(v, Field::CheatsNone) && !find_item(v, Field::CheatsNone)->focusable && find_item(v, Field::CheatRow0) == nullptr);
    // a build without the engine says so and stays off
    Menu bare = make();
    bare.set_page(Page::Cheats);
    CHECK(focus_field(bare, Field::CheatsAck));
    bare.handle(Nav::Accept);
    CHECK(focus_field(bare, Field::CheatsMaster));
    bare.handle(Nav::Accept);
    CHECK(!bare.cheats_master() && bare.status() == "Cheats are not available in this build");
}

TEST(game_language_row_is_a_restart_setting_with_help) {
    Menu m = make();
    m.set_page(Page::General);
    CHECK(focus_field(m, Field::GameLanguage));
    const auto items = m.items();
    const ItemView* it = find_item(items, Field::GameLanguage);
    CHECK(it->label == "Game language" && it->value == "Automatic (system)" && it->policy == ApplyPolicy::Later);
    m.handle(Nav::Right);
    CHECK(m.working().general.game_language == ngb::settings::GameLanguage::English && m.pending_count() == 1);
    for (int i = 0; i < 8; ++i) m.handle(Nav::Right);
    CHECK(m.working().general.game_language == ngb::settings::GameLanguage::Portuguese);
    CHECK(find_item(m.items(), Field::GameLanguage)->value == "Portuguese");
    m.handle(Nav::Right);  // wraps to auto
    CHECK(m.working().general.game_language == ngb::settings::GameLanguage::Auto);
    CHECK(m.working().general.language == "auto");  // the overlay's own language is a separate row
}

TEST(profiler_row_turns_the_sampler_on_after_a_restart) {
    // RC12: a settings.toml carried over from an older build keeps profile = false (an update copies only the NRO), so the
    // profiler is switchable from the menu: [general] profile, read at launch, saved with the rest.
    Menu m = make();
    m.set_page(Page::General);
    CHECK(focus_field(m, Field::Profiler));
    const auto items = m.items();
    const ItemView* it = find_item(items, Field::Profiler);
    CHECK(it->label == "Profiler in logs" && it->value == "Off" && it->policy == ApplyPolicy::Later);
    m.handle(Nav::Right);
    CHECK(m.working().general.profile && m.pending_count() == 1);
    CHECK(ngb::settings::to_toml(m.working()).find("profile = true") != std::string::npos);
}

TEST(language_switch_is_immediate_for_the_overlay_only) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_page(Page::General);
    CHECK(focus_field(m, Field::Language));
    CHECK(m.items()[m.focus()].label == "Language" && m.items()[m.focus()].value == "Automatic");
    CHECK(find_item(m.items(), Field::Language)->policy == ApplyPolicy::Later);  // the game's text needs a restart
    m.handle(Nav::Right);  // auto -> en
    m.handle(Nav::Right);  // en -> es
    CHECK(m.working().general.language == "es" && m.lang() == Lang::Es);
    CHECK(find_item(m.items(), Field::Language)->label == "Idioma");
    CHECK(find_item(m.items(), Field::Language)->value == "Español");
    CHECK(r.applies == 0 && m.pending_count() == 1);
    // an unknown language already in the file is kept and shown raw
    Settings s;
    s.general.language = "fr";
    Menu f = make(s);
    f.set_page(Page::General);
    CHECK(find_item(f.items(), Field::Language)->value == "fr");
    CHECK(f.lang() == Lang::En);
    f.set_system_lang(Lang::Es);
    CHECK(f.lang() == Lang::En);
    Settings a;
    Menu autom = make(a);
    autom.set_system_lang(Lang::Es);
    CHECK(autom.lang() == Lang::Es);
}

TEST(accessibility_flags) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    m.set_page(Page::General);
    CHECK(!m.large_text() && !m.high_contrast());
    CHECK(focus_field(m, Field::LargeText));
    m.handle(Nav::Accept);
    CHECK(m.large_text() && r.last_applied.general.overlay_large_text);
    CHECK(focus_field(m, Field::HighContrast));
    m.handle(Nav::Accept);
    CHECK(m.high_contrast() && m.applied().general.overlay_high_contrast);
    CHECK(m.dirty());
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActSave));
    m.handle(Nav::Accept);  // saved through the schema now (settings v3), so it survives a restart
    CHECK(r.saves == 1 && r.last_saved.general.overlay_large_text && r.last_saved.general.overlay_high_contrast);
    CHECK(!m.dirty());
    m.set_page(Page::General);
    CHECK(focus_field(m, Field::HighContrast));
    m.handle(Nav::Reset);
    CHECK(!m.high_contrast());
}

TEST(newer_config_is_not_overwritten_without_confirmation) {
    Menu m = make();
    Recorder r;
    r.attach(m);
    ngb::settings::Diagnostics d;
    d.newer_than_supported = true;
    m.set_diagnostics(d);
    m.set_page(Page::Save);
    CHECK(m.items().size() == 6);
    CHECK(focus_field(m, Field::ActSave));
    m.handle(Nav::Accept);
    CHECK(r.saves == 0 && m.status() == "File is from a newer version; not overwritten");
    CHECK(focus_field(m, Field::ActOverwrite));
    m.handle(Nav::Accept);
    CHECK(r.saves == 1 && m.status() == "Saved to file");
}

TEST(info_page_shows_resolved_state_and_warnings) {
    Settings s;
    Menu m = make(s, OperationMode::Handheld);
    ngb::settings::Diagnostics d;
    d.warnings = {"line 3: x", "line 9: y"};
    d.error = "line 4: syntax";
    m.set_diagnostics(d);
    auto v = m.items(Page::Info);
    CHECK(v[0].value == "Handheld" && v[1].value == "1280x720" && v[2].value == "1280x720");
    bool has_err = false;
    int warn_rows = 0;
    for (const ItemView& i : v) {
        if (i.value == "line 4: syntax") has_err = true;
        if (i.info_index >= 0) ++warn_rows;
    }
    CHECK(has_err && warn_rows == 2);
    m.set_value(Field::ResPreset, 3);  // 1080p in handheld: render res changes at once
    m.handle(Nav::Accept);
    CHECK(m.items(Page::Info)[1].value == "1920x1080");
    for (const ItemView& i : m.items(Page::Info)) CHECK(i.policy == ApplyPolicy::ReadOnly);
}

TEST(navigation_wraps_skips_and_remembers_focus) {
    Menu m = make();
    CHECK(m.focus() == 0);
    m.handle(Nav::Up);  // wraps to the last row
    CHECK(m.items()[m.focus()].field == Field::Renderer);
    m.handle(Nav::Down);
    CHECK(m.focus() == 0);
    m.handle(Nav::PageNext);
    CHECK(m.page() == Page::Performance);
    m.handle(Nav::Down);
    m.handle(Nav::PagePrev);
    CHECK(m.page() == Page::Graphics && m.focus() == 0);
    m.handle(Nav::PageNext);
    CHECK(m.focus() == 1);  // remembered per page
    for (int i = 0; i < kPageCount; ++i) m.handle(Nav::PagePrev);
    CHECK(m.page() == Page::Performance);  // wrapped around all pages
    CHECK(page_name(Lang::En, Page::Save) == std::string("Save"));
}

TEST(scroll_window_keeps_focus_visible) {
    Menu m = make();
    CHECK(m.first_visible(4) == 0);
    for (int i = 0; i < 6; ++i) m.handle(Nav::Down);
    int f = m.focus();
    int fv = m.first_visible(4);
    CHECK(f >= fv && f < fv + 4);
    m.set_focus(0);
    CHECK(m.first_visible(4) == 0);
    CHECK(m.first_visible(100) == 0);
    CHECK(m.first_visible(0) >= 0);
}

TEST(closed_menu_ignores_input_and_close_reopen) {
    Menu m = make();
    CHECK(m.close());
    m.handle(Nav::Right);
    m.handle(Nav::PageNext);
    CHECK(m.page() == Page::Graphics && !m.dirty());
    m.open();
    CHECK(m.is_open());
}

TEST(touch_taps_hit_tabs_rows_and_dialog) {
    Menu m = make();
    Layout l = compute_layout(m, 1280, 720);
    CHECK(!l.compact_tabs && l.rows.size() >= 8);
    // tab
    const Rect& t = l.tabs[static_cast<int>(Page::Input)];
    CHECK(touch_menu(m, l, t.x + 2, t.y + 2));
    CHECK(m.page() == Page::Input);
    l = compute_layout(m, 1280, 720);
    // right half of a number row's value increments
    const RowRect& rr = l.rows[4];  // dead zone left (after the layout row and its three diagram rows)
    CHECK(touch_menu(m, l, rr.value.x + rr.value.w - 4, rr.r.y + 4));
    CHECK(m.value_of(Field::DeadzoneLeft) == 20);
    CHECK(touch_menu(m, l, rr.value.x + 4, rr.r.y + 4));
    CHECK(m.value_of(Field::DeadzoneLeft) == 15);
    // outside everything
    CHECK(!touch_menu(m, l, 2, 2));
    // toggle on a row: any tap flips
    m.set_page(Page::General);
    l = compute_layout(m, 1280, 720);
    CHECK(touch_menu(m, l, l.rows[5].r.x + 30, l.rows[5].r.y + 4));  // large text (after Room reverb)
    CHECK(m.large_text());
    l = compute_layout(m, 1280, 720);
    // dialog buttons
    m.set_page(Page::Graphics);
    m.set_value(Field::ResPreset, 2);
    l = compute_layout(m, 1280, 720);
    CHECK(touch_menu(m, l, 3, 3));  // modal: swallowed
    CHECK(m.confirming());
    CHECK(touch_menu(m, l, l.revert_btn.x + 3, l.revert_btn.y + 3));
    CHECK(!m.confirming() && m.working().docked.resolution_preset == ngb::settings::ResolutionPreset::Auto);
    m.set_value(Field::ResPreset, 2);
    CHECK(touch_menu(m, l, l.keep_btn.x + 3, l.keep_btn.y + 3));
    CHECK(!m.confirming() && m.working().docked.resolution_preset == ngb::settings::ResolutionPreset::P720);
    m.close();
    CHECK(!touch_menu(m, l, 100, 100));
}

TEST(layout_adapts_to_size_and_large_text) {
    Menu m = make();
    Layout a = compute_layout(m, 1280, 720);
    CHECK(a.scale == 2 && a.visible_rows >= 8);
    Layout small = compute_layout(m, 640, 360);
    CHECK(small.scale == 1 && !small.rows.empty());
    Layout big = compute_layout(m, 1920, 1080);
    CHECK(big.scale == 2 && big.visible_rows >= a.visible_rows);
    m.set_value(Field::LargeText, 1);
    Layout large = compute_layout(m, 1280, 720);
    CHECK(large.scale == 3 && large.visible_rows < a.visible_rows && large.visible_rows >= 1);
    CHECK(large.compact_tabs);
    for (const RowRect& r : large.rows) CHECK(r.r.y + r.r.h <= large.panel.y + large.panel.h);
    CHECK(ui_scale(1080, false) == 2 && ui_scale(400, false) == 1 && ui_scale(400, true) == 2);
    Layout tiny = compute_layout(m, 200, 100);  // degenerate surface: must not crash
    CHECK(tiny.visible_rows >= 1);
}

// rc13: the help strip at every scale (normal and large text, 720p and 1080p, both languages): the focused row's help is
// never cut, and no text line of the menu overlaps another one (the list shrinks instead of running into the hint row).
TEST(help_strip_fits_at_both_text_scales) {
    int checked = 0;
    for (const char* lang : {"en", "es"}) {
        for (bool large : {false, true}) {
            for (int h : {720, 1080}) {
                const int w = h * 16 / 9;
                Settings st;
                st.general.language = lang;
                st.input.layout_preset = ngb::settings::ControllerPreset::Custom;
                Menu m(st, OperationMode::Docked);
                m.caps.show_unwired_options = false;
                m.open();
                if (large) m.set_value(Field::LargeText, 1);
                for (int p = 0; p < kPageCount; ++p) {
                    if (static_cast<Page>(p) == Page::Info) continue;
                    m.set_page(static_cast<Page>(p));
                    const std::vector<ItemView> items = m.items();
                    for (std::size_t i = 0; i < items.size(); ++i) {
                        if (!items[i].focusable || items[i].help.empty()) continue;
                        m.set_focus(static_cast<int>(i));
                        const Layout l = compute_layout(m, w, h);
                        CHECK(l.visible_rows >= 2);
                        DrawList dl;
                        draw_menu(m, l, dl);
                        // the help text appears whole (wrapped over at most two lines, never cut with "...")
                        std::string joined, tmp;
                        int help_lines = 0;
                        std::vector<std::pair<int, int>> bands;   // [y, y + glyph height) of every text line
                        for (const DrawCmd& c : dl.cmds) {
                            if (c.type != CmdType::Text) continue;
                            const std::string t = dl.string_of(c, &tmp);
                            if (t == "^" || t == "v") continue;   // the scroll arrows sit in the right gutter beside the rows
                            bands.emplace_back(c.y, c.y + kGlyphH * c.scale);
                            if (c.color == theme_for(m.high_contrast()).accent && c.x == l.panel.x + 6 * l.scale &&
                                items[i].help.find(t) != std::string::npos) {
                                joined += (joined.empty() ? "" : " ") + t;
                                ++help_lines;
                            }
                        }
                        CHECK(help_lines >= 1 && help_lines <= 2);
                        CHECK(joined == items[i].help);
                        std::sort(bands.begin(), bands.end());
                        for (std::size_t b = 1; b < bands.size(); ++b)
                            CHECK(bands[b].first >= bands[b - 1].second || bands[b].first == bands[b - 1].first);
                        ++checked;
                    }
                }
            }
        }
    }
    CHECK(checked > 300);
}

TEST(saves_through_the_settings_library_and_reloads) {
    const char* path = "overlay_roundtrip_tmp.toml";
    Menu m = make(Settings(), OperationMode::Docked);
    m.hooks.save = [path](const Settings& s, std::string* err) { return ngb::settings::save_to_file(path, s, err); };
    m.set_value(Field::Bloom, 0);
    m.set_value(Field::Aniso, 4);
    m.set_value(Field::Shadows, 0);
    m.set_value(Field::DeadzoneLeft, 25);
    m.set_page(Page::Save);
    CHECK(focus_field(m, Field::ActSave));
    m.handle(Nav::Accept);
    CHECK(m.status() == "Saved to file");
    auto lr = ngb::settings::load_from_file(path);
    CHECK(lr.diag.ok() && lr.diag.warnings.empty());
    CHECK(!lr.settings.docked.bloom && lr.settings.docked.anisotropic == 16 && lr.settings.input.deadzone_left == 0.25);
    CHECK(lr.settings.docked.shadow_quality == ngb::settings::ShadowQuality::Off);
    std::remove(path);
}

// ---- controls layouts, quality presets, frame-time readout row (ADR 0029) -----------------------------------------------

static std::string rows_text(const std::vector<ItemView>& v) {
    std::string t;
    for (const ItemView& i : v) t += i.label + " | " + i.value + "\n";
    return t;
}

TEST(layout_row_diagram_text_for_each_preset) {
    Menu m = make();
    m.set_page(Page::Input);
    auto v = m.items();
    CHECK(v[0].field == Field::Layout && v[0].value == "Xbox (positions)");
    CHECK(v[1].label == "Face buttons (Switch=Xbox)" && v[1].value == "X=Y Y=X A=B B=A" && !v[1].focusable);
    CHECK(v[2].value == "L=Black R=White ZL=LT ZR=RT" && v[3].value == "+=Start -=Back LS=L3 RS=R3");
    m.set_value(Field::Layout, 0);
    CHECK(m.items()[0].value == "Switch (Nintendo labels)" && m.items()[1].value == "X=X Y=Y A=A B=B");
    m.set_value(Field::Layout, 2);
    CHECK(m.items()[0].value == "Classic (triggers on L/R)" && m.items()[2].value == "L=LT R=RT ZL=Black ZR=White");
    CHECK(m.items().size() == 9);   // no custom rows for a preset
    m.set_value(Field::Layout, 0);
    const std::string t = rows_text(m.items());
    CHECK(t.find("Controller layout | Switch (Nintendo labels)\n") == 0);
    CHECK(t.find("Face buttons (Switch=Xbox) | X=X Y=Y A=A B=B\n") != std::string::npos);
}

TEST(layout_applies_live_and_tracks_changes) {
    ovt::Recorder rec;
    Menu m = make();
    rec.attach(m);
    m.set_page(Page::Input);
    m.set_value(Field::Layout, 0);
    CHECK(rec.applies == 1 && rec.last_applied.input.layout_preset == ngb::settings::ControllerPreset::Switch);
    CHECK(rec.last_applied.input.layout == ngb::settings::ControllerLayout::NintendoLabel);
    CHECK(m.dirty() && m.pending_count() == 0 && m.items()[0].policy == ApplyPolicy::Immediate);
    m.set_value(Field::Layout, 99);   // clamps to Custom
    CHECK(m.value_of(Field::Layout) == 3);
}

TEST(custom_rows_swap_and_reset) {
    Menu m = make();
    m.set_page(Page::Input);
    m.set_value(Field::Layout, 3);
    auto v = m.items();
    CHECK(v.size() == 9 + 13);
    CHECK(find_item(v, Field::MapA)->label == "Custom: Xbox A" && find_item(v, Field::MapA)->value == "B");
    // Xbox A takes Switch A: Xbox B (which had A) takes B, so nothing is lost
    m.set_value(Field::MapA, 0);
    { auto r = m.items(); CHECK(find_item(r, Field::MapA)->value == "A" && find_item(r, Field::MapB)->value == "B"); }
    CHECK(ngb::settings::control_map_valid(m.working().input.custom));
    CHECK(m.items()[1].value == "X=Y Y=X A=A B=B");
    // stepping through every value of one row never breaks the map
    ovt::focus_field(m, Field::MapStart);
    for (int i = 0; i < 40; ++i) {
        m.handle(Nav::Right);
        CHECK(ngb::settings::control_map_valid(m.working().input.custom));
    }
    // the reset action restores the Xbox table
    ovt::focus_field(m, Field::ActResetCustom);
    m.handle(Nav::Accept);
    CHECK(m.working().input.custom == ngb::settings::ControlMap() && m.status() == "Custom layout reset");
    // back to a preset hides the rows again but keeps the table
    m.set_value(Field::MapY, 7);
    const ngb::settings::ControlMap keep = m.working().input.custom;
    m.set_value(Field::Layout, 1);
    CHECK(m.items().size() == 9 && m.working().input.custom == keep);
}

TEST(any_custom_table_stays_valid_and_leaves_the_chord_alone) {
    // Menu navigation reads raw Switch buttons (overlay.cpp), so a custom layout cannot lock the player out.
    Menu m = make();
    m.set_page(Page::Input);
    m.set_value(Field::Layout, 3);
    for (int i = 0; i < 12; ++i) m.set_value(static_cast<Field>(static_cast<int>(Field::MapA) + i), (i * 5 + 3) % 12);
    CHECK(ngb::settings::control_map_valid(m.working().input.custom));
    CHECK(m.working().general.overlay_chord.empty());   // the chord is not part of the map; empty = Minus+R
}

TEST(quality_row_applies_bundles_detects_custom_and_locks_enhanced) {
    ovt::Recorder rec;
    Menu m = make();
    m.caps.two_tick = true;
    rec.attach(m);
    auto q = [&]() { struct R { std::string value; }; return R{find_item(m.items(Page::Graphics), Field::Quality)->value}; };
    CHECK(q().value == "Balanced");
    m.set_value(Field::Quality, 0);   // Performance
    CHECK(q().value == "Performance" && m.working().docked.fps_mode == ngb::settings::FpsMode::TwoTick30);
    CHECK(m.working().docked.anisotropic == 1 && m.working().docked.msaa == ngb::settings::MsaaMode::Off);
    CHECK(m.working().handheld.anisotropic == 4);   // only the edited profile changes
    CHECK(m.confirming());                          // the resolution changed: keep-or-revert
    m.handle(Nav::Accept);
    m.set_value(Field::Quality, 2);
    CHECK(q().value == "Quality" && m.working().docked.msaa == ngb::settings::MsaaMode::X2);
    m.handle(Nav::Accept);
    m.set_value(Field::Aniso, 1);                   // any single override
    CHECK(q().value == "Custom");
    m.set_value(Field::Quality, 4);                 // Custom is never chosen
    CHECK(q().value == "Custom");
    m.set_value(Field::Quality, 3);                 // Enhanced is locked until headroom is proven
    CHECK(q().value == "Custom" && m.status().find("locked") != std::string::npos);
    m.set_value(Field::Quality, 1);
    m.handle(Nav::Accept);
    for (int i = 0; i < 6; ++i) {
        m.set_page(Page::Graphics);
        ovt::focus_field(m, Field::Quality);
        m.handle(Nav::Right);
        m.handle(Nav::Accept);
        CHECK(q().value != "Enhanced (experimental)");   // stepping skips it
    }
    m.set_headroom(true);
    m.set_value(Field::Quality, 3);
    m.handle(Nav::Accept);
    CHECK(q().value == "Enhanced (experimental)");
    CHECK(find_item(m.items(Page::Graphics), Field::QualityNote) != nullptr);
    CHECK(m.items(Page::Graphics)[2].label == "Experimental: check the frame-time readout");
    ovt::focus_field(m, Field::Quality);
    m.handle(Nav::Reset);   // X on the row returns to Balanced
    m.handle(Nav::Accept);
    CHECK(q().value == "Balanced" && !m.dirty());
}

TEST(performance_preset_notes_when_two_tick_is_missing) {
    Menu m = make();   // caps.two_tick false
    m.set_value(Field::Quality, 0);
    m.handle(Nav::Accept);
    CHECK(m.working().docked.fps_mode == ngb::settings::FpsMode::Present30);
    auto rows = m.items(Page::Graphics);
    auto n = find_item(rows, Field::QualityNote);
    CHECK(n && n->label.find("no CPU saving") != std::string::npos);
}

TEST(frame_hud_toggle_row_and_edit_profile_target) {
    Menu m = make();
    m.set_page(Page::Performance);
    { auto r = m.items(); CHECK(find_item(r, Field::FrameHud)->value == "Off"); }
    m.set_value(Field::FrameHud, 1);
    CHECK(m.applied().general.frame_time_hud);
    m.handle(Nav::SwitchProfile);   // editing handheld while docked
    m.set_page(Page::Graphics);
    m.set_value(Field::Quality, 2);
    CHECK(m.working().handheld.msaa == ngb::settings::MsaaMode::X2 && m.working().docked.msaa == ngb::settings::MsaaMode::Off);
    { auto r = m.items(); CHECK(find_item(r, Field::Quality)->policy == ApplyPolicy::Inactive); }
}

// ---- opt-in overclock (ADR2-Q6, founder 2026-12-16) -----------------------------------------------------------

namespace {
struct OcRig {
    int calls = 0;
    ngb::settings::OverclockProfile last = ngb::settings::OverclockProfile::Off;
    bool ok = true;
    void attach(Menu& m) {
        m.hooks.overclock = [this](ngb::settings::OverclockProfile p, std::string* err) {
            ++calls;
            if (!ok) { *err = "refused"; return false; }
            last = p;
            return true;
        };
    }
};
}  // namespace

TEST(overclock_row_is_off_and_untouched_on_open) {
    OcRig rig;
    Menu m = make();
    rig.attach(m);
    m.set_page(Page::Performance);
    auto rows = m.items();
    auto oc = find_item(rows, Field::Overclock);
    CHECK(oc && oc->value == "Off (stock)" && oc->label == "Overclock (optional)");
    CHECK(find_item(rows, Field::OcWarn1) && find_item(rows, Field::OcWarn1)->label.find("heat") != std::string::npos);
    CHECK(find_item(rows, Field::OcWarn1)->label.find("battery") != std::string::npos);
    CHECK(find_item(rows, Field::OcWarn1)->label.find("unstable") != std::string::npos);
    CHECK(find_item(rows, Field::OcWarn2)->label.find("exit") != std::string::npos);
    CHECK(rig.calls == 0 && m.overclock_active() == ngb::settings::OverclockProfile::Off);  // opening the menu applies nothing
    CHECK(!m.dirty());
}

TEST(overclock_applies_only_on_selection_and_steps_through_profiles) {
    OcRig rig;
    Menu m = make();
    rig.attach(m);
    m.set_page(Page::Performance);
    ovt::focus_field(m, Field::Overclock);
    m.handle(Nav::Right);
    CHECK(rig.calls == 1 && rig.last == ngb::settings::OverclockProfile::Mild);
    CHECK(find_item(m.items(), Field::Overclock)->value == "Mild");
    m.handle(Nav::Right);
    CHECK(rig.last == ngb::settings::OverclockProfile::Boosted);
    CHECK(m.status().find("Boosted") != std::string::npos);
    m.handle(Nav::Reset);   // X: back to Off, stock clocks
    CHECK(rig.last == ngb::settings::OverclockProfile::Off && m.overclock_active() == ngb::settings::OverclockProfile::Off);
    CHECK(!m.dirty());      // not remembered: nothing to save
    m.set_value(Field::Overclock, 1);
    m.set_page(Page::Info);
    bool shown = false;
    for (const ItemView& r : m.items()) if (r.label == "Clocks" && r.value.find("overclock mild") != std::string::npos) shown = true;
    CHECK(shown);
}

TEST(overclock_without_a_backend_is_refused_and_a_failure_keeps_off) {
    Menu m = make();    // no hook
    m.set_value(Field::Overclock, 2);
    CHECK(m.overclock_active() == ngb::settings::OverclockProfile::Off && m.status() == "Not available in this build");
    OcRig rig;
    rig.ok = false;
    rig.attach(m);
    m.set_value(Field::Overclock, 1);
    CHECK(rig.calls == 1 && m.overclock_active() == ngb::settings::OverclockProfile::Off);
    CHECK(m.status() == "Overclock failed: refused");
}

TEST(overclock_is_persisted_only_when_remember_is_on) {
    OcRig rig;
    Recorder rec;
    Menu m = make();
    rig.attach(m);
    rec.attach(m);
    m.set_value(Field::Overclock, 1);
    CHECK(!m.dirty() && m.working().overclock.profile == ngb::settings::OverclockProfile::Off);
    m.set_value(Field::OverclockRemember, 1);   // now the choice in force is remembered
    CHECK(m.dirty() && m.working().overclock.remember && m.working().overclock.profile == ngb::settings::OverclockProfile::Mild);
    m.set_value(Field::Overclock, 2);
    CHECK(m.working().overclock.profile == ngb::settings::OverclockProfile::Boosted);
    m.set_page(Page::Save);
    ovt::focus_field(m, Field::ActSave);
    m.handle(Nav::Accept);
    CHECK(rec.saves == 1 && rec.last_saved.overclock.remember && rec.last_saved.overclock.profile == ngb::settings::OverclockProfile::Boosted);
    // The remembered profile is shown as a note; the menu itself never applies it (the Session does, OC-1): a fresh menu starts Off with no hook call.
    OcRig rig2;
    Menu m2 = make(rec.last_saved);
    rig2.attach(m2);
    m2.set_page(Page::Performance);
    CHECK(m2.overclock_active() == ngb::settings::OverclockProfile::Off && rig2.calls == 0);
    auto rows = m2.items();
    auto note = find_item(rows, Field::OcNote);
    CHECK(note && note->label.find("boosted") != std::string::npos && note->label.find("applied at launch") != std::string::npos);
    m2.set_value(Field::OverclockRemember, 0);   // turning remember off forgets it again
    CHECK(m2.working().overclock.profile == ngb::settings::OverclockProfile::Off && !find_item(m2.items(), Field::OcNote));
}

TEST(overclock_released_by_the_session_updates_the_menu) {
    OcRig rig;
    Menu m = make();
    rig.attach(m);
    m.set_value(Field::Overclock, 1);
    m.overclock_released();
    CHECK(m.overclock_active() == ngb::settings::OverclockProfile::Off && m.status().find("restored") != std::string::npos);
}

// Info page "Effective values": the front end's rows replace the nominal render/output sizes (which are not what the renderer
// produces) and show up in order; without rows the old nominal rows stay (host tests, before the first refresh).
TEST(info_page_shows_the_effective_rows_when_given) {
    Menu m = make(Settings(), OperationMode::Handheld);
    auto has = [&](const char* label) {
        for (const ItemView& v : m.items(Page::Info))
            if (v.label == label) return true;
        return false;
    };
    CHECK(has("Render resolution") && has("Output resolution") && !has("Internal resolution"));
    m.set_effective_rows({{"Internal resolution", "1080x720"}, {"Game fps (guest flips/s)", "31.0"}, {"Clocks (read back)", "CPU 1020 / GPU 307 / EMC 1331 MHz"}});
    CHECK(has("Internal resolution") && has("Game fps (guest flips/s)") && has("Clocks (read back)"));
    CHECK(!has("Render resolution") && !has("Output resolution"));
    bool value_ok = false;
    for (const ItemView& v : m.items(Page::Info))
        if (v.label == "Internal resolution") value_ok = v.value == "1080x720";
    CHECK(value_ok);
}

// RC15: an external clock manager that holds clocks ngb's overclock can't raise gets one Info row; none, no row.
TEST(rc15_info_page_notes_clocks_held_by_sys_clk) {
    Menu m = make(Settings(), OperationMode::Handheld);
    auto row = [&](const char* label) -> std::string {
        for (const ItemView& v : m.items(Page::Info))
            if (v.label == label) return v.value;
        return "<none>";
    };
    CHECK(row("Clock manager") == "<none>");
    m.set_ext_clocks("sys-clk", "GPU 614 MHz, CPU 1785 MHz");
    CHECK(row("Clock manager") == "sys-clk holds GPU 614 MHz, CPU 1785 MHz; ngb's overclock can't raise it");
    m.set_ext_clocks("sys-clk", "");
    CHECK(row("Clock manager") == "<none>");
}

TEST(rc10_1_info_page_explains_the_game_speed_cadence) {
    auto label_of = [](const std::vector<ItemView>& v, const std::string& label) -> const ItemView* {
        for (const ItemView& i : v) if (i.label == label) return &i;
        return nullptr;
    };
    Settings s;   // 60 fps (default): the controller holds 60 where it can, the exact 30 lock where it cannot
    Menu m = make(s);
    const auto v = m.items(Page::Info);
    CHECK(label_of(v, "Game speed") && label_of(v, "Game speed")->value == "60 / 30 lock");
    CHECK(label_of(v, "60 when light scenes allow, 30 locked otherwise") != nullptr);
    Settings es;
    es.general.language = "es";
    Menu e = make(es);
    const auto ve = e.items(Page::Info);
    CHECK(label_of(ve, "Velocidad del juego") && label_of(ve, "Velocidad del juego")->value == "60 / 30 fijo");
    CHECK(label_of(ve, "60 si la escena es ligera; si no, fijo a 30") != nullptr);
    Settings two;   // the 2-tick option: always the 30 lock
    two.docked.fps_mode = ngb::settings::FpsMode::TwoTick30;
    two.handheld.fps_mode = ngb::settings::FpsMode::TwoTick30;
    Menu t = make(two);
    const auto vt = t.items(Page::Info);
    CHECK(label_of(vt, "Game speed") && label_of(vt, "Game speed")->value == "30 locked");
    CHECK(label_of(vt, "30 locked, game logic at full speed") != nullptr);
    Settings cap;   // "30 (no CPU saving)": the screen is capped at 30, the logic still runs as at 60
    cap.docked.fps_mode = ngb::settings::FpsMode::Present30;
    Menu c = make(cap);
    const auto vc = c.items(Page::Info);
    CHECK(label_of(vc, "Game speed") && label_of(vc, "Game speed")->value == "30 shown (cap)");
    CHECK(label_of(vc, "Screen capped at 30; game logic runs as at 60 (no CPU saving)") != nullptr);
    CHECK(label_of(vc, "60 when light scenes allow, 30 locked otherwise") == nullptr);
    Menu ch = make(cap, OperationMode::Handheld);   // the handheld profile is still 60: the usual text
    CHECK(label_of(ch.items(Page::Info), "Game speed")->value == "60 / 30 lock");
}

// Experiments page ("Lab" tab): each row writes one ngb-env.txt key through hooks.experiment; restart-required rows are
// counted against the launch values; the live one (room reverb) is marked "applies now".
TEST(experiments_page_writes_keys_and_counts_restarts) {
    Menu m = make();
    struct Call { std::string key, value; bool live; };
    std::vector<Call> calls;
    bool fail = false;
    m.hooks.experiment = [&](const std::string& k, const std::string& v, bool live, std::string* err) {
        if (fail) { *err = "CommitFailed"; return false; }
        calls.push_back({k, v, live});
        return true;
    };
    std::vector<std::string> boot(experiments().size());
    boot[7] = "0";       // NGB_RENDER_SPLIT=0 from the file at launch
    boot[9] = "zoh";     // a hand-written value outside the list
    m.set_experiment_values(boot);
    m.set_page(Page::Experiments);
    auto it = m.items();
    CHECK(it.front().field == Field::ExpIntro && !it.front().focusable);
    CHECK(find_item(it, Field::ActExportLogs) == nullptr);   // no export hook: no row
    CHECK(find_item(it, Field::ExpRestart) == nullptr);
    const ItemView* shadows = find_item(it, Field::Exp5);
    CHECK(shadows && shadows->label == "Shadow path (NGB_PGRAPH_SHADOWS)" && shadows->value == "Default");
    CHECK(shadows->policy == ApplyPolicy::Later);
    CHECK(find_item(it, Field::Exp8)->policy == ApplyPolicy::Immediate);   // NGB_APU_REVERB: live
    CHECK(find_item(it, Field::Exp7)->value == "Off");
    CHECK(find_item(it, Field::Exp9)->value == "zoh");
    CHECK(experiments().size() <= static_cast<std::size_t>(kMaxExperiments));
    const ItemView* grace = find_item(it, Field::Exp10);   // F4: NGB_PACE_GRACE_MS, Default then 2..8 ms, restart needed
    CHECK(grace && grace->label == "Pacing grace (ms) (NGB_PACE_GRACE_MS)" && grace->value == "Default" &&
          grace->policy == ApplyPolicy::Later);
    const ItemView* park = find_item(it, Field::Exp11);   // #339: NGB_PUSHER_PARK, Default (off) / On (=1), restart needed
    CHECK(park && park->label == "Pusher spin-then-park (NGB_PUSHER_PARK)" && park->value == "Default" &&
          park->policy == ApplyPolicy::Later);
    CHECK(experiments()[11].choices.size() == 2 && std::string(experiments()[11].choices[1]) == "1");
    const ItemView* gfx = find_item(it, Field::Exp12);   // RC13: NGB_GFX_BACKEND, Default / vulkan / deko3d, restart needed
    CHECK(gfx && gfx->label == "Renderer (test override) (NGB_GFX_BACKEND)" && gfx->value == "Default" && gfx->policy == ApplyPolicy::Later);
    CHECK(experiments()[12].choices.size() == 3 && std::string(experiments()[12].choices[2]) == "deko3d" && std::string(experiments()[12].choices[1]) == "vulkan");
    const ItemView* ryu = find_item(it, Field::Exp13);   // RC13 Ryu A/B: three lines of ngb-env.txt behind one row
    CHECK(ryu && ryu->label == "Ryu A/B (test) (GUARD_CLIP / CPU_FF+GPU_VP)" && ryu->value == "Off" && ryu->policy == ApplyPolicy::Later);
    CHECK(experiments()[13].choices.size() == 3 && grouped_sets(experiments()[13]) && grouped_sets(experiments()[13])->size() == 3 && !grouped_sets(experiments()[12]));

    m.set_value(Field::Exp13, 1);   // Guard clip: GUARD_CLIP=8, the control keys removed
    CHECK(calls.size() >= 3 && calls[calls.size() - 3].key == "NGB_PGRAPH_GUARD_CLIP" && calls[calls.size() - 3].value == "8" &&
          calls[calls.size() - 2].key == "NGB_PGRAPH_CPU_FF" && calls[calls.size() - 2].value.empty() &&
          calls[calls.size() - 1].key == "NGB_PGRAPH_GPU_VP" && calls[calls.size() - 1].value.empty());
    CHECK(m.experiment_value(13) == "Guard clip" && m.experiments_restart_count() == 1 &&
          find_item(m.items(), Field::Exp13)->value == "Guard clip");
    m.set_value(Field::Exp13, 2);   // CPU path control: CPU_FF=1 + GPU_VP=0, GUARD_CLIP removed
    CHECK(calls[calls.size() - 3].key == "NGB_PGRAPH_GUARD_CLIP" && calls[calls.size() - 3].value.empty() &&
          calls[calls.size() - 2].key == "NGB_PGRAPH_CPU_FF" && calls[calls.size() - 2].value == "1" &&
          calls[calls.size() - 1].key == "NGB_PGRAPH_GPU_VP" && calls[calls.size() - 1].value == "0");
    m.set_value(Field::Exp13, 0);   // Off: all three removed, back to the launch value, no restart pending
    CHECK(calls[calls.size() - 3].value.empty() && calls[calls.size() - 2].value.empty() && calls[calls.size() - 1].value.empty() &&
          m.experiments_restart_count() == 0);
    {   // RC13 console visit, menu-driven: the self-test chain row and the forced-fallback row
        const std::size_t before = calls.size();
        m.set_value(Field::Exp14, 1);   // M0-M3: the four keys the chain reads
        CHECK(calls.size() == before + 4 && calls[before].key == "NGB_SELFTEST" && calls[before].value == "1" &&
              calls[before + 1].key == "NGB_SELFTEST_MODES" && calls[before + 1].value == "M0,M1,M2,M3" &&
              calls[before + 2].key == "NGB_SELFTEST_FLIPS" && calls[before + 2].value == "600,1500,3000,7000,12720,19440,21000" &&
              calls[before + 3].key == "NGB_SELFTEST_MODE_MS" && calls[before + 3].value == "480000");
        m.set_value(Field::Exp14, 2);   // M0-M1: shorter chain
        CHECK(calls[calls.size() - 3].key == "NGB_SELFTEST_MODES" && calls[calls.size() - 3].value == "M0,M1");
        m.set_value(Field::Exp14, 0);   // Off removes all four
        CHECK(calls[calls.size() - 4].key == "NGB_SELFTEST" && calls[calls.size() - 4].value.empty() &&
              calls[calls.size() - 1].key == "NGB_SELFTEST_MODE_MS" && calls[calls.size() - 1].value.empty());
        m.set_value(Field::Exp15, 1);   // forced fallback: deko3d requested, its open forced to fail
        CHECK(calls[calls.size() - 2].key == "NGB_GFX_BACKEND" && calls[calls.size() - 2].value == "deko3d" &&
              calls[calls.size() - 1].key == "NGB_GFX_DEKO3D_FAIL" && calls[calls.size() - 1].value == "1");
        m.set_value(Field::Exp15, 0);   // Off clears only the fail switch (a renderer override of the user's own stays)
        CHECK(calls.size() >= 1 && calls.back().key == "NGB_GFX_DEKO3D_FAIL" && calls.back().value.empty() &&
              calls[calls.size() - 1 - 0].key != "NGB_GFX_BACKEND");
        const std::function<const char*(const char*)> none = [](const char*) -> const char* { return nullptr; };
        CHECK(experiment_launch_value(experiments()[14], none).empty() && experiment_launch_value(experiments()[15], none).empty());
        auto chain = [](const char* modes) {
            return std::function<const char*(const char*)>([modes](const char* k) -> const char* {
                const std::string s = k;
                if (s == "NGB_SELFTEST") return "1";
                if (s == "NGB_SELFTEST_MODES") return modes;
                if (s == "NGB_SELFTEST_FLIPS") return "600,1500,3000,7000,12720,19440,21000";
                if (s == "NGB_SELFTEST_MODE_MS") return "480000";
                return nullptr;
            });
        };
        CHECK(experiment_launch_value(experiments()[14], chain("M0,M1,M2,M3")) == "M0-M3" &&
              experiment_launch_value(experiments()[14], chain("M0,M1")) == "M0-M1" &&
              experiment_launch_value(experiments()[14], chain("M2")).empty());   // a hand-made chain is not this row's value
        const std::function<const char*(const char*)> dk = [](const char* k) -> const char* {
            const std::string s = k;
            return s == "NGB_GFX_BACKEND" ? "deko3d" : s == "NGB_GFX_DEKO3D_FAIL" ? "1" : nullptr;
        };
        CHECK(experiment_launch_value(experiments()[15], dk) == "One launch");
        CHECK(experiments().size() == 20 && experiments().size() <= static_cast<std::size_t>(kMaxExperiments));
    }
    {   // Replay / Probe checks: hidden without a hook, run and report PASS / FAIL on the row and in the status
        Menu c = make();
        c.set_page(Page::Experiments);
        CHECK(find_item(c.items(), Field::ActReplayCheck) == nullptr && find_item(c.items(), Field::ActProbeCheck) == nullptr);
        c.hooks.replay_check = [](std::string* d) { *d = "8 frames"; return true; };
        c.hooks.probe_check = [](std::string* d) { *d = "ts_unit ok=0"; return false; };
        CHECK(find_item(c.items(), Field::ActReplayCheck) && find_item(c.items(), Field::ActProbeCheck));
        CHECK(focus_field(c, Field::ActReplayCheck));
        c.handle(Nav::Accept);
        CHECK(c.status().find("PASS") != std::string::npos && find_item(c.items(), Field::ActReplayCheck)->label.find("PASS (8 frames)") != std::string::npos);
        CHECK(focus_field(c, Field::ActProbeCheck));
        c.handle(Nav::Accept);
        CHECK(c.status().find("FAIL") != std::string::npos && find_item(c.items(), Field::ActProbeCheck)->label.find("FAIL (ts_unit ok=0)") != std::string::npos);
    }
    {   // Shadow PCF test: Off / 4096, one key
        const auto pcf_items = m.items();
        const ItemView* pcf = find_item(pcf_items, Field::Exp16);
        CHECK(pcf && pcf->label == "Shadow PCF test (NGB_PGRAPH_SHADOW_PCF_MIN_PX)" && pcf->value == "Off" && pcf->policy == ApplyPolicy::Later);
        calls.clear();
        m.set_value(Field::Exp16, 1);
        CHECK(calls.size() == 1 && calls[0].key == "NGB_PGRAPH_SHADOW_PCF_MIN_PX" && calls[0].value == "4096" && !calls[0].live);
        CHECK(find_item(m.items(), Field::Exp16)->value == "4096" && m.experiments_restart_count() == 1);
        m.set_value(Field::Exp16, 0);
        CHECK(calls.size() == 2 && calls[1].value.empty() && m.experiments_restart_count() == 0);
        const std::function<const char*(const char*)> on = [](const char* k) -> const char* {
            return std::string(k) == "NGB_PGRAPH_SHADOW_PCF_MIN_PX" ? "4096" : nullptr;
        };
        CHECK(experiment_launch_value(experiments()[16], on) == "4096");
        CHECK(experiment_launch_value(experiments()[16], [](const char*) -> const char* { return nullptr; }).empty());
    }
    {   // Device hold cap (test): Default / 2 ms / 0 ms, one key
        const auto hold_items = m.items();
        const ItemView* hold = find_item(hold_items, Field::Exp17);
        CHECK(hold && hold->label == "Device hold cap (test) (NGB_SCHED_DEVICE_HOLD_MS)" && hold->value == "Default" && hold->policy == ApplyPolicy::Later);
        calls.clear();
        m.set_value(Field::Exp17, 1);
        CHECK(calls.size() == 1 && calls[0].key == "NGB_SCHED_DEVICE_HOLD_MS" && calls[0].value == "2" && m.experiment_value(17) == "2 ms");
        m.set_value(Field::Exp17, 2);
        CHECK(calls.size() == 2 && calls[1].value == "0" && m.experiments_restart_count() == 1);
        m.set_value(Field::Exp17, 0);
        CHECK(calls.size() == 3 && calls[2].value.empty() && m.experiments_restart_count() == 0);
        auto env = [](const char* v) { return std::function<const char*(const char*)>([v](const char* k) -> const char* { return std::string(k) == "NGB_SCHED_DEVICE_HOLD_MS" ? v : nullptr; }); };
        CHECK(experiment_launch_value(experiments()[17], env("2")) == "2 ms" && experiment_launch_value(experiments()[17], env("0")) == "0 ms" &&
              experiment_launch_value(experiments()[17], env(nullptr)).empty() && experiment_launch_value(experiments()[17], env("7")).empty());
    }
    {   // Dyn-res cadence (test): Off / On, one key
        const auto cad_items = m.items();
        const ItemView* cad = find_item(cad_items, Field::Exp18);
        CHECK(cad && cad->label == "Dyn-res cadence (test) (NGB_DYN_RES_CADENCE)" && cad->value == "Off" && cad->policy == ApplyPolicy::Later);
        calls.clear();
        m.set_value(Field::Exp18, 1);
        CHECK(calls.size() == 1 && calls[0].key == "NGB_DYN_RES_CADENCE" && calls[0].value == "1" && find_item(m.items(), Field::Exp18)->value == "On");
        m.set_value(Field::Exp18, 0);
        CHECK(calls.size() == 2 && calls[1].value.empty() && m.experiments_restart_count() == 0);
        auto env = [](const char* v) { return std::function<const char*(const char*)>([v](const char* k) -> const char* { return std::string(k) == "NGB_DYN_RES_CADENCE" ? v : nullptr; }); };
        CHECK(experiment_launch_value(experiments()[18], env("1")) == "1" && experiment_launch_value(experiments()[18], env(nullptr)).empty());
    }
    {   // Load caches (test): Default / Off, three keys
        const auto lc_items = m.items();
        const ItemView* lc = find_item(lc_items, Field::Exp19);
        CHECK(lc && lc->label == "Load caches (test) (NGB_IO_WR_CACHE / FAST_LIST / HDR_KEEP)" && lc->value == "Default" && lc->policy == ApplyPolicy::Later);
        calls.clear();
        m.set_value(Field::Exp19, 1);   // Off: the three switches written as 0
        CHECK(calls.size() == 3 && calls[0].key == "NGB_IO_WR_CACHE" && calls[0].value == "0" && calls[1].key == "NGB_IO_FAST_LIST" && calls[1].value == "0" &&
              calls[2].key == "NGB_IO_HDR_KEEP" && calls[2].value == "0" && m.experiment_value(19) == "Off" && m.experiments_restart_count() == 1);
        m.set_value(Field::Exp19, 0);   // Default: the lines leave the file
        CHECK(calls.size() == 6 && calls[3].value.empty() && calls[4].value.empty() && calls[5].value.empty() && m.experiments_restart_count() == 0);
        auto env = [](bool a, bool b, bool c) {
            return std::function<const char*(const char*)>([a, b, c](const char* k) -> const char* {
                const std::string s = k;
                return s == "NGB_IO_WR_CACHE" ? (a ? "0" : nullptr) : s == "NGB_IO_FAST_LIST" ? (b ? "0" : nullptr) : s == "NGB_IO_HDR_KEEP" ? (c ? "0" : nullptr) : nullptr;
            });
        };
        CHECK(experiment_launch_value(experiments()[19], env(true, true, true)) == "Off" && experiment_launch_value(experiments()[19], env(false, false, false)).empty() &&
              experiment_launch_value(experiments()[19], env(true, false, true)).empty());   // a partial hand edit is not this row's value
    }
    calls.clear();
    {   // launch values come from the three environment variables
        const Experiment& e = experiments()[13];
        auto env = [](std::initializer_list<std::pair<const char*, const char*>> kv) {
            return [kv](const char* k) -> const char* {
                for (const auto& p : kv)
                    if (std::string(p.first) == k) return p.second;
                return nullptr;
            };
        };
        CHECK(experiment_launch_value(e, env({})).empty());
        CHECK(experiment_launch_value(e, env({{"NGB_PGRAPH_GUARD_CLIP", "8"}})) == "Guard clip");
        CHECK(experiment_launch_value(e, env({{"NGB_PGRAPH_CPU_FF", "1"}, {"NGB_PGRAPH_GPU_VP", "0"}})) == "CPU path control");
        CHECK(experiment_launch_value(e, env({{"NGB_PGRAPH_CPU_FF", "1"}})).empty());   // half of the control is not the control
        CHECK(experiment_launch_value(e, env({{"NGB_PGRAPH_GUARD_CLIP", "4"}})).empty());   // another G: not this row's value
        CHECK(experiment_launch_value(experiments()[12], env({{"NGB_GFX_BACKEND", "deko3d"}})) == "deko3d");   // single keys as before
        CHECK(experiment_writes(experiments()[12], 2).size() == 1 && experiment_writes(experiments()[12], 2)[0].second == "deko3d");
        CHECK(experiment_writes(e, 3).empty());
    }
    calls.clear();   // the rows below count their own calls

    m.set_focus(6);   // intro + 5: the shadows row
    CHECK(m.items()[m.focus()].field == Field::Exp5);
    m.handle(Nav::Right);
    CHECK(calls.size() == 1 && calls[0].key == "NGB_PGRAPH_SHADOWS" && calls[0].value == "map" && !calls[0].live);
    CHECK(m.experiment_value(5) == "map" && m.experiments_restart_count() == 1);
    CHECK(m.status() == "Saved to ngb-env.txt: restart needed");
    it = m.items();
    CHECK(find_item(it, Field::Exp5)->changed && find_item(it, Field::ExpRestart) != nullptr);
    CHECK(find_item(it, Field::ExpRestart)->label == "Restart needed: 1 change(s) apply at the next start");
    m.handle(Nav::Left);   // back to Default: the key leaves the file, no restart pending
    CHECK(calls.back().value.empty() && m.experiments_restart_count() == 0);

    m.set_value(Field::Exp8, 1);   // room reverb forced on: live, not a restart
    CHECK(calls.back().key == "NGB_APU_REVERB" && calls.back().value == "1" && calls.back().live);
    CHECK(m.experiments_restart_count() == 0 && m.status() == "Applied now, saved to ngb-env.txt");

    m.set_value(Field::Exp7, 0);   // NGB_RENDER_SPLIT back to Default: differs from launch
    CHECK(m.experiments_restart_count() == 1);
    m.set_focus(10);   // the resampler row with the hand-written value: a step lands on the list
    m.handle(Nav::Right);
    CHECK(m.experiment_value(9) == "");

    fail = true;      // a failed write keeps the old value and says why
    const std::size_t n = calls.size();
    m.set_value(Field::Exp1, 1);
    CHECK(calls.size() == n && m.experiment_value(1).empty() && m.status() == "Could not write ngb-env.txt: CommitFailed");
    fail = false;
    m.set_value(Field::Exp1, 1);
    m.handle(Nav::Reset);   // X on the focused row (resampler): Default
    CHECK(m.experiment_value(1) == "64");
    // settings.toml is untouched by the page
    CHECK(!m.dirty() && m.pending_count() == 0);
}

TEST(experiments_page_without_hooks_is_read_only) {
    Menu m = make();
    m.set_page(Page::Experiments);
    const auto it = m.items();
    CHECK(it.size() == experiments().size() + 1);
    for (const ItemView& v : it) CHECK(!v.focusable && (v.policy == ApplyPolicy::ReadOnly));
    m.set_value(Field::Exp0, 1);
    CHECK(m.experiment_value(0).empty());
}

TEST(capture_frame_row_arms_or_says_why) {
    Menu m = make();
    m.hooks.experiment = [](const std::string&, const std::string&, bool, std::string*) { return true; };
    m.hooks.export_logs = [](std::string* r) { *r = "x"; return true; };
    m.set_page(Page::Experiments);
    CHECK(find_item(m.items(), Field::ActCaptureFrame) == nullptr);   // no capture hook: no row
    int armed = 0;
    m.hooks.capture_frame = [&](std::string* r) {
        if (armed++) { *r = "a capture is pending"; return false; }
        *r = "sdmc:/switch/ngb-switch/capture/frame-20261223-120000.ngbcap.zst";
        return true;
    };
    auto it = m.items();
    CHECK(it.size() >= 2 && it[it.size() - 2].field == Field::ActCaptureFrame && it.back().field == Field::ActExportLogs);
    CHECK(it[it.size() - 2].label == "Capture next frame (developer, stays on SD)");
    m.set_focus(static_cast<int>(it.size()) - 2);
    m.handle(Nav::Accept);
    CHECK(m.status() == "Close the menu: the next frame goes to sdmc:/switch/ngb-switch/capture/frame-20261223-120000.ngbcap.zst");
    m.handle(Nav::Accept);
    CHECK(m.status() == "Capture not started: a capture is pending");
    CHECK(armed == 2);
}

TEST(export_logs_shows_the_path_or_the_reason) {
    Menu m = make();
    bool ok = false;
    m.hooks.experiment = [](const std::string&, const std::string&, bool, std::string*) { return true; };
    m.hooks.export_logs = [&](std::string* r) {
        *r = ok ? "sdmc:/switch/ngb-switch/ngb-logs-20261222-041500.txt" : "TmpWriteFailed";
        return ok;
    };
    m.set_page(Page::Experiments);
    auto it = m.items();
    CHECK(it.back().field == Field::ActExportLogs && it.back().label == "Export logs (one file to send)");
    m.set_focus(static_cast<int>(it.size()) - 1);
    m.handle(Nav::Accept);
    CHECK(m.status() == "Export failed: TmpWriteFailed" && m.exported_path().empty());
    ok = true;
    m.handle(Nav::Accept);
    CHECK(m.status() == "Logs saved: sdmc:/switch/ngb-switch/ngb-logs-20261222-041500.txt");
    m.update(9000);
    CHECK(m.status().empty());
    CHECK(m.items().back().label == "Logs saved: sdmc:/switch/ngb-switch/ngb-logs-20261222-041500.txt");
    m.set_value(Field::LargeText, 0);
    m.set_value(Field::Language, 2);   // Spanish
    CHECK(page_name(m.lang(), Page::Experiments) == std::string("Lab"));
    CHECK(m.items().back().label == "Registros guardados: sdmc:/switch/ngb-switch/ngb-logs-20261222-041500.txt");
}

// rc13: every row the user can focus carries a one-line help (en + es) for the fixed help strip, short enough for 70 columns.
// Hidden / unwired options (caps.show_unwired_options false, the console build) are not listed, so need no help.
TEST(every_visible_field_has_help_in_both_languages) {
    int rows = 0;
    for (const char* lang : {"en", "es"}) {
        for (OperationMode mode : {OperationMode::Docked, OperationMode::Handheld}) {
            Settings s;
            s.general.language = lang;
            s.input.layout_preset = ngb::settings::ControllerPreset::Custom;   // lists the Xbox mapping rows too
            Menu m(s, mode);
            m.caps.show_unwired_options = false;
            m.hooks.exit_request = [] {};
            m.hooks.capture_frame = [](std::string*) { return true; };
            m.hooks.export_logs = [](std::string*) { return true; };
            m.hooks.experiment = [](const std::string&, const std::string&, bool, std::string*) { return true; };
            m.open();
            for (int p = 0; p < kPageCount; ++p) {
                if (static_cast<Page>(p) == Page::Info) continue;
                for (const ItemView& it : m.items(static_cast<Page>(p))) {
                    if (!it.focusable || it.kind == ItemKind::Info) continue;
                    ++rows;
                    CHECK(!it.help.empty());
                    CHECK(ngb::overlay::utf8_length(it.help.c_str()) <= 70);
                    if (it.help.empty()) std::printf("  no help: lang %s page %d label %s\n", lang, p, it.label.c_str());
                }
            }
        }
    }
    CHECK(rows > 80);
    // the two languages differ and the unwired rows stay hidden
    Settings en, es;
    es.general.language = "es";
    Menu a(en, OperationMode::Docked), b(es, OperationMode::Docked);
    CHECK(find_item(a.items(Page::Graphics), Field::Aniso)->help != find_item(b.items(Page::Graphics), Field::Aniso)->help);
    CHECK(find_item(a.items(Page::Graphics), Field::Bloom) == nullptr);
    CHECK(find_item(a.items(Page::Graphics), Field::Msaa)->chip == "-GPU");
    CHECK(find_item(a.items(Page::Performance), Field::FpsMode)->chip == "+FPS");
}
