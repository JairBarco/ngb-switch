// SPDX-License-Identifier: GPL-3.0-or-later
// Q-05: settings -> renderer quality. Every renderer-facing field of NvQuality follows the profile the presets and the
// settings file set; shadow_quality off/on turns shadow maps off/on; the keys the renderer does not honour (bloom,
// post_processing, lower_detail) leave the NvQuality untouched. Synthetic settings only.
#define NGB_TEST_NAME "quality_map"
#include "../platform/check.hpp"

#include "../../src/gfx/quality_map.hpp"

using namespace ngb;

TEST(presets_map_to_the_renderer_knobs) {
    struct Row { settings::QualityPreset q; bool docked; double scale; int aniso, msaa; float lod; };
    const Row rows[] = {
        {settings::QualityPreset::Performance, false, 0.75, 1, 1, 0.0f},
        {settings::QualityPreset::Performance, true, 1.0, 1, 1, 0.0f},
        {settings::QualityPreset::Balanced, false, 1.5, 2, 1, 0.0f},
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
