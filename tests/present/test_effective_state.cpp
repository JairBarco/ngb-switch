// SPDX-License-Identifier: GPL-3.0-or-later
// Settings audit (rc4: "screen size and overclock change nothing"): every screen-size option is changed on a Settings value and
// the effective state it resolves to is asserted: internal render size, swapchain, where the picture lands, the game's
// XC_VIDEO flag, the frame-rate lock, anti-aliasing and filtering. Before/after pairs, docked and handheld. Synthetic only.
#define NGB_TEST_NAME "effective_state"
#include "../platform/check.hpp"

#include "../../src/gfx/effective_state.hpp"
#include "../../src/gfx/quality_map.hpp"

using namespace ngb;
using settings::OperationMode;

namespace {
gfx::EffectiveDisplay eff(const settings::Settings& s, OperationMode m, bool wide_booted = true) {
    return gfx::effective_display(settings::resolve(s, m), gfx::kGuestSurfaceW, gfx::kGuestSurfaceH, 0, 0, wide_booted);
}
}  // namespace

TEST(resolution_choices_change_the_internal_size_on_both_profiles) {
    for (OperationMode m : {OperationMode::Handheld, OperationMode::Docked}) {
        settings::Settings s;
        settings::GraphicsProfile& p = m == OperationMode::Docked ? s.docked : s.handheld;
        struct Row { settings::ResolutionPreset r; double scale; int w, h; };
        const Row rows[] = {
            {settings::ResolutionPreset::P480, 2.0, 720, 480},
            {settings::ResolutionPreset::P720, 2.0, 1080, 720},
            {settings::ResolutionPreset::P1080, 2.0, 1620, 1080},
            {settings::ResolutionPreset::Scale, 2.0, 1440, 960},
            {settings::ResolutionPreset::Scale, 0.5, 360, 240},
            {settings::ResolutionPreset::Scale, 3.0, 2160, 1440},
        };
        int prev_w = -1;
        for (const Row& r : rows) {
            p.resolution_preset = r.r;
            p.resolution_scale = r.scale;
            const gfx::EffectiveDisplay e = eff(s, m);
            CHECK(e.internal_w == r.w && e.internal_h == r.h);
            CHECK(!e.scale_clamped);
            CHECK(e.internal_w != prev_w);   // every choice in the list is a visible change from the one before
            prev_w = e.internal_w;
        }
    }
}

TEST(auto_follows_the_console_mode) {
    settings::Settings s;   // defaults: resolution auto
    const gfx::EffectiveDisplay h = eff(s, OperationMode::Handheld);
    const gfx::EffectiveDisplay d = eff(s, OperationMode::Docked);
    CHECK(h.swapchain_w == 1280 && h.swapchain_h == 720 && h.internal_h == 720);
    CHECK(d.swapchain_w == 1920 && d.swapchain_h == 1080 && d.internal_h == 1080);
    CHECK(h.internal_w == 1080 && d.internal_w == 1620);
}

TEST(a_scale_above_the_renderer_limit_is_reported_not_hidden) {
    settings::Settings s;
    s.handheld.resolution_preset = settings::ResolutionPreset::Scale;
    s.handheld.resolution_scale = 4.5;   // the file and the menu accept it; the renderer delivers 3.0
    const gfx::EffectiveDisplay e = eff(s, OperationMode::Handheld);
    CHECK(e.scale_clamped && e.requested_scale == 4.5 && e.scale == 3.0);
    CHECK(e.internal_w == 2160 && e.internal_h == 1440);
    // the renderer clamps the same way: what the mapping hands it is what the report says
    CHECK(gfx::nv_quality_for(settings::resolve(s, OperationMode::Handheld)).scale == 4.5);   // the request
    CHECK(gfx::describe(e).find("(clamped)") != std::string::npos);
}

TEST(the_swapchain_follows_the_console_not_the_profile) {
    settings::Settings s;
    s.general.profile_select = settings::ProfileSelect::Docked;   // forced docked profile on a handheld console
    const gfx::EffectiveDisplay e = eff(s, OperationMode::Handheld);
    CHECK(e.swapchain_w == 1280 && e.swapchain_h == 720);
    CHECK(e.internal_h == 1080);          // the docked profile's 1080p
    CHECK(e.upscale < 1.0);               // downsampled to the panel
    s.general.profile_select = settings::ProfileSelect::Handheld;
    const gfx::EffectiveDisplay f = eff(s, OperationMode::Docked);
    CHECK(f.swapchain_w == 1920 && f.internal_h == 720 && f.upscale > 1.0);
}

TEST(widescreen_decides_the_picture_rectangle_and_the_game_flag) {
    // The game flag: the key at launch, read once.
    settings::GraphicsProfile p;
    p.widescreen = true;
    CHECK(settings::xbox_video_flags(p) == 0x10000u);
    p.widescreen = false;
    CHECK(settings::xbox_video_flags(p) == 0u);

    settings::Settings s;
    const gfx::EffectiveDisplay wide = eff(s, OperationMode::Handheld, true);
    CHECK(wide.picture == gfx::PicRect({0, 0, 1280, 720}) && !wide.widescreen_restart);
    const gfx::EffectiveDisplay boxed = eff(s, OperationMode::Handheld, false);   // booted 4:3 while the key says 16:9
    CHECK(boxed.picture == gfx::PicRect({160, 0, 1120, 720}));   // 960x720 centred
    CHECK(boxed.widescreen_restart);                              // the key changed: applies after a restart
    s.handheld.widescreen = false;
    CHECK(!eff(s, OperationMode::Handheld, false).widescreen_restart);
    CHECK(gfx::picture_rect(1920, 1080, false) == gfx::PicRect({240, 0, 1680, 1080}));
    CHECK(gfx::picture_rect(1920, 1080, true) == gfx::PicRect({0, 0, 1920, 1080}));
    // a surface narrower than 4:3 boxes top and bottom instead
    const gfx::PicRect tall = gfx::picture_rect(600, 600, false);
    CHECK(tall.x0 == 0 && tall.x1 == 600 && tall.h() == 450 && tall.y0 == 75);
}

TEST(filtering_aa_and_the_frame_lock_reach_the_effective_state) {
    settings::Settings s;
    gfx::EffectiveDisplay base = eff(s, OperationMode::Docked);
    s.docked.anisotropic = 16;
    CHECK(eff(s, OperationMode::Docked).aniso == 16 && base.aniso == 4);
    s.docked.msaa = settings::MsaaMode::X4;
    CHECK(eff(s, OperationMode::Docked).msaa == 4);
    s.docked.texture_detail = settings::TextureDetail::Low;
    CHECK(eff(s, OperationMode::Docked).lod_bias == 1.0f);
    s.docked.fps_mode = settings::FpsMode::Present30;
    CHECK(eff(s, OperationMode::Docked).fps_cap == 30 && base.fps_cap == 60);
    s.docked.fps_mode = settings::FpsMode::TwoTick30;
    CHECK(eff(s, OperationMode::Docked).fps_cap == 30);
}

TEST(each_preset_reports_its_own_size_and_name) {
    const settings::QualityPreset ps[] = {settings::QualityPreset::Performance, settings::QualityPreset::Balanced,
                                          settings::QualityPreset::Quality, settings::QualityPreset::Enhanced};
    const int handheld_h[] = {360, 720, 1080, 1200};   // rc10.1 Performance: 0.75 of the 480 lines handheld, native docked
    const int docked_h[] = {480, 1080, 1200, 1440};
    for (int i = 0; i < 4; ++i)
        for (bool docked : {false, true}) {
            settings::Settings s;
            settings::apply_quality_preset(docked ? s.docked : s.handheld, ps[i], docked, true);
            const gfx::EffectiveDisplay e = eff(s, docked ? OperationMode::Docked : OperationMode::Handheld);
            CHECK(e.internal_h == (docked ? docked_h[i] : handheld_h[i]));
            CHECK(e.preset == ps[i]);
        }
}

TEST(the_log_line_flags_a_renderer_that_disagrees) {
    settings::Settings s;
    const gfx::EffectiveDisplay e = eff(s, OperationMode::Handheld);
    CHECK(gfx::describe(e, e.internal_w, e.internal_h).find("MISMATCH") == std::string::npos);
    CHECK(gfx::describe(e, 720, 480).find("MISMATCH") != std::string::npos);   // the renderer still at 1.0 after a change
    CHECK(gfx::describe(e).find("internal=1080x720") != std::string::npos);
}
