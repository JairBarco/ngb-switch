// SPDX-License-Identifier: GPL-3.0-or-later
// Effective display state: what a settings choice really turns into, in pixels. One pure function from the resolved profile
// (settings::resolve) plus the facts only the running console knows (the game's own surface size, the swapchain size, whether
// the game was booted widescreen) to the numbers the renderer, the swapchain and the compositor use. The console build logs
// it (EFFECTIVE in boot-ui.log and the diag file), the Minus+R overlay's Info page shows it, and the host tests change an
// option and assert the effective state (tests/present/test_effective_state.cpp), so "the option changed nothing" cannot
// pass unnoticed again (rc4: the screen-size options did nothing visible, docs/architecture/SETTINGS.md section 11).
//
// Rules this mirrors, kept in one place so the renderer and the presenter cannot drift from what is reported:
//   - internal size = guest surface x scale, each side rounded and clamped like VkNvRenderer::scaled (1..4096);
//   - scale = render height / 480 of the resolved profile, clamped to render_scale.hpp's 0.5..3.0 (the settings accept up to 4.5;
//     the part above 3.0 is not delivered, and `scale_clamped` says so);
//   - the swapchain is the console mode's size (1920x1080 docked, 1280x720 handheld), never the profile's;
//   - the game picture fills the swapchain when the game was booted widescreen (it draws 16:9 anamorphic into its 4:3 surface),
//     else it is a centred 4:3 pillarbox. It follows the value the game was booted with, not the live key: the game reads
//     XC_VIDEO once, so a later change of `widescreen` applies after a restart (`widescreen_restart` is true meanwhile).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "../settings/settings.hpp"
#include "render_scale.hpp"

namespace ngb::gfx {

// The title's own display surface: 720x480 (rc4 console log: FIRST_GAME_FRAME 720x480 at scale 1.0).
constexpr int kGuestSurfaceW = 720;
constexpr int kGuestSurfaceH = 480;

// Same rule as VkNvRenderer::scaled(): round(guest * scale), clamped to 1..4096.
inline int scaled_dim(int guest, double scale) {
    const long v = std::lround(guest * scale);
    return static_cast<int>(std::max(1L, std::min(4096L, v)));
}

// Half-open pixel rectangle on the swapchain where the game picture lands.
struct PicRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int w() const { return x1 - x0; }
    int h() const { return y1 - y0; }
    bool operator==(const PicRect& o) const { return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1; }
    bool operator!=(const PicRect& o) const { return !(*this == o); }
};

// The picture rectangle: the whole swapchain for a widescreen game, else the largest 4:3 rectangle centred, even-sized.
inline PicRect picture_rect(int out_w, int out_h, bool widescreen) {
    PicRect r{0, 0, out_w, out_h};
    if (widescreen || out_w <= 0 || out_h <= 0) return r;
    int w = static_cast<int>(std::lround(out_h * 4.0 / 3.0 / 2.0)) * 2;   // nearest even
    int h = out_h;
    if (w > out_w) {   // a swapchain narrower than 4:3: letterbox instead
        w = out_w;
        h = static_cast<int>(std::lround(out_w * 3.0 / 4.0 / 2.0)) * 2;
    }
    r.x0 = (out_w - w) / 2;
    r.y0 = (out_h - h) / 2;
    r.x1 = r.x0 + w;
    r.y1 = r.y0 + h;
    return r;
}

struct EffectiveDisplay {
    settings::OperationMode console_mode = settings::OperationMode::Handheld;   // decides the swapchain
    int guest_w = kGuestSurfaceW, guest_h = kGuestSurfaceH;
    double requested_scale = 1.0;   // render height / 480 of the resolved profile
    double scale = 1.0;             // after the renderer's clamp
    bool scale_clamped = false;     // the request was above (or below) what the renderer delivers
    int internal_w = 0, internal_h = 0;   // the render target the game draws into
    int swapchain_w = 0, swapchain_h = 0;
    PicRect picture;                // where the picture lands on the swapchain
    bool widescreen_booted = true;  // what the game was told at launch
    bool widescreen_wanted = true;  // the live key
    bool widescreen_restart = false;   // differ: applies after a restart
    int fps_cap = 60;               // presented frames per second (the lock)
    settings::FpsMode fps_mode = settings::FpsMode::Fps60;
    int aniso = 1;
    int msaa = 1;
    float lod_bias = 0.0f;
    settings::QualityPreset preset = settings::QualityPreset::Custom;
    double upscale = 1.0;           // picture width over internal width: above 1 the display is stretching the render, below 1 downsampling
};

// `g` is settings::resolve() of the settings in force and the console mode. `guest_w/h` is the game's surface (the actual
// first flip, else the 720x480 default). `swapchain_w/h` is the presenter's extent (0: the size resolve() reports).
// `widescreen_booted` is what the game was booted with (settings::xbox_video_flags of the profile in use at launch).
inline EffectiveDisplay effective_display(const settings::ResolvedGraphics& g, int guest_w, int guest_h, int swapchain_w, int swapchain_h,
                                          bool widescreen_booted, bool two_tick = false) {
    EffectiveDisplay e;
    e.console_mode = g.mode;
    e.guest_w = guest_w > 0 ? guest_w : kGuestSurfaceW;
    e.guest_h = guest_h > 0 ? guest_h : kGuestSurfaceH;
    e.requested_scale = g.render_height > 0 ? g.render_height / 480.0 : 1.0;
    e.scale = std::max(kMinCustomScale, std::min(kMaxCustomScale, e.requested_scale));
    e.scale_clamped = std::fabs(e.scale - e.requested_scale) > 1e-9;
    e.internal_w = scaled_dim(e.guest_w, e.scale);
    e.internal_h = scaled_dim(e.guest_h, e.scale);
    e.swapchain_w = swapchain_w > 0 ? swapchain_w : g.output_width;
    e.swapchain_h = swapchain_h > 0 ? swapchain_h : g.output_height;
    e.widescreen_booted = widescreen_booted;
    e.widescreen_wanted = g.profile.widescreen;
    e.widescreen_restart = widescreen_booted != g.profile.widescreen;
    e.picture = picture_rect(e.swapchain_w, e.swapchain_h, widescreen_booted);
    e.fps_cap = g.profile.fps_cap();
    e.fps_mode = g.profile.fps_mode;
    e.aniso = g.profile.anisotropic;
    e.msaa = g.profile.msaa == settings::MsaaMode::X4 ? 4 : g.profile.msaa == settings::MsaaMode::X2 ? 2 : 1;
    e.lod_bias = settings::texture_lod_bias(g.profile.texture_detail);
    e.preset = settings::detect_quality_preset(g.profile, g.mode == settings::OperationMode::Docked, two_tick);
    e.upscale = e.internal_w > 0 ? static_cast<double>(e.picture.w()) / e.internal_w : 1.0;
    return e;
}

// One log line: every number a screen-size or quality choice ends up as. `actual_w/h` is the size of the frame the renderer really
// produced (0: not seen yet); the line says MISMATCH when it differs from the prediction.
inline std::string describe(const EffectiveDisplay& e, int actual_w = 0, int actual_h = 0) {
    char b[384];
    std::snprintf(b, sizeof b,
                  "mode=%s guest=%dx%d scale=%.3f%s internal=%dx%d%s swapchain=%dx%d picture=%dx%d@%d,%d wide=%d/%d%s fps_lock=%d "
                  "aniso=%d msaa=%d lod=%.1f preset=%s",
                  e.console_mode == settings::OperationMode::Docked ? "docked" : "handheld", e.guest_w, e.guest_h, e.scale,
                  e.scale_clamped ? "(clamped)" : "", e.internal_w, e.internal_h,
                  actual_w > 0 && (actual_w != e.internal_w || actual_h != e.internal_h) ? " MISMATCH" : "", e.swapchain_w,
                  e.swapchain_h, e.picture.w(), e.picture.h(), e.picture.x0, e.picture.y0, e.widescreen_booted ? 1 : 0,
                  e.widescreen_wanted ? 1 : 0, e.widescreen_restart ? "(restart)" : "", e.fps_cap, e.aniso, e.msaa,
                  static_cast<double>(e.lod_bias), settings::to_string(e.preset));
    return b;
}

}  // namespace ngb::gfx
