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
        {settings::QualityPreset::Performance, false, 1.0, 1, 1, 0.0f},
        {settings::QualityPreset::Performance, true, 1.5, 1, 1, 0.0f},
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
