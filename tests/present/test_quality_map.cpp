// SPDX-License-Identifier: GPL-3.0-or-later
// Q-05: settings -> renderer quality. Every renderer-facing field of NvQuality follows the profile the presets and the
// settings file set; shadow_quality off/on turns shadow maps off/on; the keys the renderer does not honour (bloom,
// post_processing, lower_detail) leave the NvQuality untouched. Synthetic settings only.
#define NGB_TEST_NAME "quality_map"
#include "../platform/check.hpp"

#include "../../src/gfx/quality_map.hpp"
#include "../../src/gfx/stable30.hpp"

using namespace ngb;

TEST(presets_map_to_the_renderer_knobs) {
    struct Row { settings::QualityPreset q; bool docked; double scale; int aniso, msaa; float lod; };
    const Row rows[] = {
        {settings::QualityPreset::Performance, false, 0.75, 1, 1, 0.0f},
        {settings::QualityPreset::Performance, true, 1.0, 1, 1, 0.0f},
        {settings::QualityPreset::Balanced, false, 1.5, 4, 1, 0.0f},
        {settings::QualityPreset::Balanced, true, 2.25, 4, 1, 0.0f},
        {settings::QualityPreset::Quality, false, 2.25, 8, 2, 0.0f},
        {settings::QualityPreset::Quality, true, 2.5, 8, 2, 0.0f},
        {settings::QualityPreset::Enhanced, false, 2.5, 16, 2, 0.0f},
        {settings::QualityPreset::Enhanced, true, 3.0, 16, 4, 0.0f},
    };
    for (const Row& r : rows) {
        settings::Settings s;
        settings::GraphicsProfile& p = r.docked ? s.docked : s.handheld;
        settings::apply_quality_preset(p, r.q, r.docked, true);
        const settings::ResolvedGraphics g = settings::resolve(s, r.docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld);
        const gfx::NvQuality q = gfx::nv_quality_for(g);
        CHECK(std::abs(q.scale - r.scale) < 1e-9 && q.anisotropy == r.aniso && q.msaa == r.msaa && q.lod_bias == r.lod);
    }
}

// rc10.1: every preset really adapts. Ceiling = the preset's scale; Performance starts there and may drop to 0.6; native
// ceilings may drop to 0.75; above native starts at 1.0 and supersamples only with headroom, never below 1.0. The budget
// is the lock's frame capped by the GPU knee; legacy is the rc10 controller.
TEST(dyn_res_plan_per_preset) {
    struct Row { settings::QualityPreset q; bool docked; double ceiling, floor, start, budget; };
    const Row rows[] = {
        {settings::QualityPreset::Performance, false, 0.75, 0.6, 0.75, 20.0},
        {settings::QualityPreset::Performance, true, 1.0, 0.75, 1.0, 20.0},
        {settings::QualityPreset::Balanced, false, 1.5, 0.75, 1.0, 1000.0 / 60},
        {settings::QualityPreset::Balanced, true, 2.25, 1.0, 1.0, 1000.0 / 60},
        {settings::QualityPreset::Quality, false, 2.25, 1.0, 1.0, 1000.0 / 60},
        {settings::QualityPreset::Quality, true, 2.5, 1.0, 1.0, 1000.0 / 60},
    };
    for (const Row& r : rows) {
        settings::Settings s;
        settings::GraphicsProfile& p = r.docked ? s.docked : s.handheld;
        settings::apply_quality_preset(p, r.q, r.docked, true);
        const settings::ResolvedGraphics g = settings::resolve(s, r.docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld);
        const gfx::DynResPlan d = gfx::dyn_res_plan_for(g);
        CHECK(std::abs(d.ceiling - r.ceiling) < 1e-9 && std::abs(d.floor - r.floor) < 1e-9 && std::abs(d.start - r.start) < 1e-9);
        CHECK(std::abs(d.budget_ms - r.budget) < 1e-9);
        CHECK(d.floor <= d.start && d.start <= d.ceiling);
        const gfx::DynResPlan l = gfx::dyn_res_plan_for(g, gfx::kDynResGpuKneeMs, true);
        CHECK(std::abs(l.start - l.ceiling) < 1e-9 && l.floor == 1.0 && std::abs(l.budget_ms - 1000.0 / g.profile.fps_cap()) < 1e-9);
        // rc11c: headroom at a 60 fps target only (at 30 the knee is the headroom), the panic step at both; headroom off
        // and legacy are the rc11b thresholds.
        CHECK(std::abs(d.down_at - (g.profile.fps_cap() >= 60 ? gfx::kDynResDownAt60 : gfx::kDynResDownAt)) < 1e-9);
        CHECK(std::abs(d.panic_at - gfx::kDynResPanicAt) < 1e-9);
        const gfx::DynResPlan o = gfx::dyn_res_plan_for(g, gfx::kDynResGpuKneeMs, false, false);
        CHECK(std::abs(o.down_at - gfx::kDynResDownAt) < 1e-9 && o.panic_at == 0 && std::abs(o.budget_ms - d.budget_ms) < 1e-9);
        CHECK(std::abs(l.down_at - gfx::kDynResDownAt) < 1e-9 && l.panic_at == 0);
    }
}

// rc10.1: shadow cost per level. Low compares once; Medium and High keep the 2x2 PCF.
TEST(shadow_level_sets_pcf) {
    settings::Settings s;
    for (auto lv : {settings::ShadowQuality::Low, settings::ShadowQuality::Medium, settings::ShadowQuality::High}) {
        s.handheld.shadow_quality = lv;
        const gfx::NvQuality q = gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Handheld));
        CHECK(q.shadow_maps);
        CHECK(q.shadow_pcf == (lv != settings::ShadowQuality::Low));
    }
}

TEST(unhonoured_keys_do_not_touch_the_renderer) {
    settings::Settings s;
    const gfx::NvQuality base = gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked));
    settings::GraphicsProfile& p = s.docked;
    p.bloom = false;
    p.post_processing = false;
    p.lower_detail = false;
    p.widescreen = !p.widescreen;
    p.vsync = !p.vsync;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)) == base);
    // the knobs it does honour each change it
    CHECK(base.shadow_maps);   // Shadows on by default (both profiles store a level above off)
    p.shadow_quality = settings::ShadowQuality::Off;
    CHECK(!gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)).shadow_maps);
    p.shadow_quality = settings::ShadowQuality::High;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)) == base);   // one level today
    p.anisotropic = 16;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)) != base);
    p.anisotropic = 4;
    p.msaa = settings::MsaaMode::X4;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)).msaa == 4);
    p.msaa = settings::MsaaMode::Off;
    p.texture_detail = settings::TextureDetail::Low;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)).lod_bias == 1.0f);
    p.texture_detail = settings::TextureDetail::Standard;
    p.resolution_preset = settings::ResolutionPreset::P480;
    CHECK(gfx::nv_quality_for(settings::resolve(s, settings::OperationMode::Docked)).scale == 1.0);
}

TEST(a_settings_file_reaches_the_renderer) {
    const settings::LoadResult r = settings::load_from_string(
        "config_version = 8\n[handheld]\nresolution_preset = \"720p\"\nanisotropic = 8\nmsaa = \"2x\"\ntexture_detail = \"reduced\"\n");
    CHECK(r.diag.ok() && r.diag.warnings.empty());
    const gfx::NvQuality q = gfx::nv_quality_for(settings::resolve(r.settings, settings::OperationMode::Handheld));
    CHECK(std::abs(q.scale - 1.5) < 1e-9 && q.anisotropy == 8 && q.msaa == 2 && q.lod_bias == 0.5f);
}

// Stable 30 (v16): the key alone changes nothing the renderer gets (level 0 is the preset); the levels offered per preset
// follow the preset's knobs and its dynamic-resolution floor, and no level raises anything.
TEST(stable30_setting_leaves_the_preset_quality_and_levels_follow_the_preset) {
    for (const bool docked : {false, true})
        for (int qi = 0; qi < settings::kQualityPresetCount - 1; ++qi) {
            settings::Settings s;
            settings::GraphicsProfile& p = docked ? s.docked : s.handheld;
            settings::apply_quality_preset(p, static_cast<settings::QualityPreset>(qi), docked, true);
            const auto mode = docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld;
            const gfx::NvQuality off = gfx::nv_quality_for(settings::resolve(s, mode));
            p.stable30 = true;
            const settings::ResolvedGraphics rg = settings::resolve(s, mode);
            const gfx::NvQuality on = gfx::nv_quality_for(rg);
            CHECK(on == off);
            CHECK(gfx::stable30_apply(on, 0, gfx::dyn_res_plan_for(rg).floor) == off);
            const double floor = gfx::dyn_res_plan_for(rg).floor;
            const unsigned avail = gfx::stable30_available(on, floor);
            CHECK(((avail >> 2) & 1u) == (on.msaa > 1 ? 1u : 0u));
            CHECK(((avail >> 5) & 1u) == (on.anisotropy > 1 ? 1u : 0u));
            gfx::NvQuality prev = on;
            for (int l = 1; l < gfx::kStable30Levels; ++l) {
                const gfx::NvQuality q = gfx::stable30_apply(on, l, floor);
                CHECK(q.scale <= prev.scale && q.msaa <= prev.msaa && q.anisotropy <= prev.anisotropy);
                CHECK(q.shadow_maps == on.shadow_maps && q.movie_fsr == on.movie_fsr && q.lod_bias == on.lod_bias);
                if (!((avail >> l) & 1u)) CHECK(q == prev);   // a level not offered changes nothing
                prev = q;
            }
            CHECK(prev.scale <= gfx::kStable30SubNativeScale + 1e-9 && prev.msaa == 1 && prev.anisotropy == 1 && !prev.shadow_pcf);
        }
}

// rc11 FSR1 upscaler: only the Performance preset with `upscaling` on (supervisor 2026-12-21); Balanced, Quality, Enhanced
// and Custom never, whatever the key or NGB_PGRAPH_FSR says. Off by default. NGB_PGRAPH_FSR=0 wins over the key.
// Movie upscaling (v14): on by default on every preset and mode, per profile, and the renderer quality carries it;
// NGB_PGRAPH_FSR_MOVIE=0/1 forces it.
TEST(movie_fsr_on_every_preset_by_default) {
    for (const bool docked : {false, true})
        for (int qi = 0; qi < settings::kQualityPresetCount - 1; ++qi) {
            settings::Settings s;
            settings::GraphicsProfile& p = docked ? s.docked : s.handheld;
            settings::apply_quality_preset(p, static_cast<settings::QualityPreset>(qi), docked, true);
            const auto mode = docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld;
            CHECK(gfx::movie_fsr_active(settings::resolve(s, mode)) && gfx::nv_quality_for(settings::resolve(s, mode)).movie_fsr);
            CHECK(!gfx::movie_fsr_active(settings::resolve(s, mode), gfx::fsr_override_from("0")));
            p.movie_upscaling = false;
            CHECK(!gfx::movie_fsr_active(settings::resolve(s, mode)) && !gfx::nv_quality_for(settings::resolve(s, mode)).movie_fsr);
            CHECK(gfx::movie_fsr_active(settings::resolve(s, mode), gfx::fsr_override_from("1")));
        }
    gfx::NvQuality a, b;
    b.movie_fsr = false;
    CHECK(a != b);   // a toggle reaches the renderer (set_quality on change)
}

TEST(fsr_only_in_performance_and_only_when_asked) {
    for (const bool docked : {false, true})
        for (const bool two_tick : {false, true})
            for (int qi = 0; qi < settings::kQualityPresetCount - 1; ++qi) {
                const auto q = static_cast<settings::QualityPreset>(qi);
                const bool perf = q == settings::QualityPreset::Performance;
                settings::Settings s;
                settings::GraphicsProfile& p = docked ? s.docked : s.handheld;
                settings::apply_quality_preset(p, q, docked, two_tick);
                const auto mode = docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld;
                CHECK(!gfx::fsr_active(settings::resolve(s, mode)));   // default off
                CHECK(gfx::fsr_active(settings::resolve(s, mode), gfx::FsrOverride::On) == perf);
                p.upscaling = true;
                const settings::ResolvedGraphics g = settings::resolve(s, mode);
                CHECK(gfx::fsr_active(g) == perf);
                CHECK(gfx::fsr_active(g, gfx::FsrOverride::On) == perf);
                CHECK(!gfx::fsr_active(g, gfx::FsrOverride::Off));
                // The other profile's key does not leak into this one.
                settings::Settings o;
                settings::apply_quality_preset(docked ? o.docked : o.handheld, q, docked, two_tick);
                (docked ? o.handheld : o.docked).upscaling = true;
                CHECK(!gfx::fsr_active(settings::resolve(o, mode)));
            }
    // Performance with one option changed is Custom: no FSR.
    settings::Settings s;
    settings::apply_quality_preset(s.handheld, settings::QualityPreset::Performance, false, false);
    s.handheld.upscaling = true;
    CHECK(gfx::fsr_active(settings::resolve(s, settings::OperationMode::Handheld)));
    s.handheld.anisotropic = 16;
    CHECK(!gfx::fsr_active(settings::resolve(s, settings::OperationMode::Handheld)));
    CHECK(gfx::fsr_override_from(nullptr) == gfx::FsrOverride::None && gfx::fsr_override_from("") == gfx::FsrOverride::None);
    CHECK(gfx::fsr_override_from("0") == gfx::FsrOverride::Off && gfx::fsr_override_from("1") == gfx::FsrOverride::On);
    CHECK(gfx::fsr_override_from("x") == gfx::FsrOverride::None);
}
