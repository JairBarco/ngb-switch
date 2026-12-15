// SPDX-License-Identifier: GPL-3.0-or-later
#include "render_scale.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <stdexcept>

namespace ngb::gfx {

namespace {
int round_even(double v) {
    int r = static_cast<int>(std::floor(v / 2.0 + 0.5)) * 2;
    return r < 2 ? 2 : r;
}
}  // namespace

double aspect_ratio(Aspect a) {
    switch (a) {
        case Aspect::Original4x3: return 4.0 / 3.0;
        case Aspect::Wide16x9: return 16.0 / 9.0;
        case Aspect::Wide16x10: return 16.0 / 10.0;
    }
    return 4.0 / 3.0;
}

int width_for_lines(int lines, Aspect a) { return round_even(lines * aspect_ratio(a)); }

Size scene_size_for_lines(int lines, Aspect a) { return {width_for_lines(lines, a), lines}; }

Size scene_size_for_scale(double scale, Aspect a) {
    if (!(scale == scale)) scale = 1.0;  // NaN
    scale = std::min(std::max(scale, kMinCustomScale), kMaxCustomScale);
    int lines = round_even(kGuestBackBuffer.h * scale);
    return scene_size_for_lines(lines, a);
}

const std::vector<Preset>& presets() {
    // RENDERER.md §13 table. Output sizes follow NWindow (1280x720 handheld, 1920x1080 docked).
    static const std::vector<Preset> p = {
        {PresetId::Handheld, "Handheld", OperationMode::Handheld, {1280, 720}, 720, false, 4, AaMode::Fxaa, 1,
         BloomMode::Corrected, 460.8},
        {PresetId::HandheldBattery, "Handheld battery", OperationMode::Handheld, {1280, 720}, 540, false, 2,
         AaMode::Off, 1, BloomMode::Corrected, 307.2},
        {PresetId::Docked, "Docked", OperationMode::Docked, {1920, 1080}, 1080, false, 8, AaMode::Fxaa, 2,
         BloomMode::Corrected, 768.0},
        {PresetId::DockedQuality, "Docked quality", OperationMode::Docked, {1920, 1080}, 1440, false, 16,
         AaMode::Msaa2, 2, BloomMode::High, 768.0},
        {PresetId::Original, "Original", OperationMode::Handheld, {1280, 720}, 480, true, 0, AaMode::Off, 1,
         BloomMode::Original, 307.2},
    };
    return p;
}

const Preset& preset(PresetId id) {
    for (const auto& p : presets())
        if (p.id == id) return p;
    throw std::out_of_range("preset");
}

PresetId default_preset(OperationMode mode) {
    return mode == OperationMode::Docked ? PresetId::Docked : PresetId::Handheld;
}

IRect content_rect(Size output, Aspect a) {
    double ar = aspect_ratio(a);
    int w = round_even(output.h * ar);
    int h = output.h;
    if (w > output.w) {  // wider than the output: letterbox
        w = output.w - (output.w % 2);
        h = round_even(output.w / ar);
        if (h > output.h) h = output.h - (output.h % 2);
    }
    int x0 = (output.w - w) / 2;
    int y0 = (output.h - h) / 2;
    return {x0, y0, x0 + w, y0 + h};
}

OutputPlan plan_output(Size scene, Size output, Aspect a, bool point_upscale) {
    OutputPlan plan;
    plan.scene = scene;
    plan.content = content_rect(output, a);
    const int cw = plan.content.w(), ch = plan.content.h();
    if (scene.w == cw && scene.h == ch) {
        plan.kind = OutputPlan::Kind::Identity;
        return plan;
    }
    if (scene.w <= cw && scene.h <= ch) {
        plan.kind = OutputPlan::Kind::Upscale;
        bool integer = (cw % scene.w == 0) && (ch % scene.h == 0);
        if (point_upscale)
            plan.upscale = integer ? UpscaleFilter::Nearest : UpscaleFilter::SharpBilinear;
        else
            plan.upscale = UpscaleFilter::Bilinear;
        return plan;
    }
    plan.kind = OutputPlan::Kind::Downscale;
    double rw = static_cast<double>(scene.w) / cw, rh = static_cast<double>(scene.h) / ch;
    double r = std::max(rw, rh);
    while (r >= 2.0 - 1e-9) {
        ++plan.box_steps;
        r /= 2.0;
    }
    plan.final_area = r > 1.0 + 1e-9;
    return plan;
}

OutputPlan plan_output(const Preset& p, Aspect a) {
    return plan_output(scene_size_for_lines(p.scene_lines, a), p.output, a, p.point_upscale);
}

int scale_edge(int guest_edge, double s) {
    // Saturate before the cast: guest scissor values are untrusted ints, and edge * scale can leave int range
    // (undefined behaviour). scale_rect clamps to the target afterwards, so saturation loses nothing.
    const double v = std::floor(guest_edge * s + 0.5);
    if (!(v > static_cast<double>(INT_MIN))) return INT_MIN;  // also NaN
    if (v >= static_cast<double>(INT_MAX)) return INT_MAX;
    return static_cast<int>(v);
}

IRect scale_rect(const IRect& g, double sx, double sy, Size target) {
    auto cx = [&](int v) { return std::min(std::max(v, 0), target.w); };
    auto cy = [&](int v) { return std::min(std::max(v, 0), target.h); };
    IRect r{cx(scale_edge(g.x0, sx)), cy(scale_edge(g.y0, sy)), cx(scale_edge(g.x1, sx)), cy(scale_edge(g.y1, sy))};
    if (r.x1 < r.x0) r.x1 = r.x0;
    if (r.y1 < r.y0) r.y1 = r.y0;
    return r;
}

Viewport scale_viewport(const Viewport& g, double sx, double sy) {
    return {g.x * sx, g.y * sy, g.w * sx, g.h * sy, g.min_z, g.max_z};
}

double half_pixel_offset(double s) { return 0.5 * s; }

const char* to_string(TargetClass c) {
    switch (c) {
        case TargetClass::MainScene: return "main";
        case TargetClass::Effect: return "effect";
        case TargetClass::Shadow: return "shadow";
        case TargetClass::SmallSim: return "small";
        case TargetClass::Glow: return "glow";
    }
    return "?";
}

TargetClass classify(const TargetDesc& d) {
    if (d.is_back_buffer || (d.guest.w >= 640 && d.guest.h >= 448)) return TargetClass::MainScene;
    if (d.depth_only && d.guest.w == d.guest.h && d.guest.w <= 512 && d.compare_sampled) return TargetClass::Shadow;
    if (d.guest.w == 128 && d.guest.h == 128 && d.sampled_later && !d.depth_only) return TargetClass::Glow;
    if (d.guest.w >= 256 && d.guest.h >= 128 && d.sampled_later) return TargetClass::Effect;
    return TargetClass::SmallSim;
}

Size scaled_target_size(const TargetDesc& d, const ScaleSettings& s) {
    auto cap = [](int v) { return std::min(std::max(v, 1), kMaxTargetDim); };
    switch (classify(d)) {
        case TargetClass::MainScene:
        case TargetClass::Effect:
            return {cap(scale_edge(d.guest.w, s.sx)), cap(scale_edge(d.guest.h, s.sy))};
        case TargetClass::Shadow:
            return {cap(d.guest.w * s.shadow_scale), cap(d.guest.h * s.shadow_scale)};
        case TargetClass::Glow:
            if (s.bloom == BloomMode::High) return {cap(scale_edge(d.guest.w, s.sx)), cap(scale_edge(d.guest.h, s.sy))};
            return d.guest;
        case TargetClass::SmallSim:
            return d.guest;
    }
    return d.guest;
}

BlitFilter blit_filter(Size src, Size dst) {
    if (src == dst) return BlitFilter::Copy;
    double r = std::max(static_cast<double>(src.w) / dst.w, static_cast<double>(src.h) / dst.h);
    if (r <= 1.0) return BlitFilter::Bilinear;  // upscale
    if (r < 1.25) return BlitFilter::Nearest;
    if (r <= 2.0) return BlitFilter::Bilinear;
    return BlitFilter::Area;
}

Size corrected_bloom_size() { return {256, 256}; }

bool needs_resample(double a, double b) { return std::fabs(a - b) > 1e-6; }

DepthBias scale_depth_bias(const DepthBias& g, double s) { return {g.constant, g.slope * s}; }

PointSize scale_point_size(double guest_size, double s, double device_max) {
    double v = guest_size * s;
    if (v < 1.0) v = 1.0;
    if (v > device_max) return {device_max, true};
    return {v, false};
}

PointSize scale_line_width(double guest_width, double s, double device_max, bool wide_lines_supported) {
    double v = std::max(1.0, guest_width * s);
    if (!wide_lines_supported) return {1.0, v > 1.0};
    if (v > device_max) return {device_max, true};
    return {v, false};
}

double lod_bias_for_scale(double s, double max_bias) {
    if (s <= 0) return 0;
    double b = -std::log2(s);
    return std::min(std::max(b, -max_bias), max_bias);
}

std::uint64_t target_pair_bytes(Size s, int samples) {
    return 8ull * static_cast<std::uint64_t>(s.w) * static_cast<std::uint64_t>(s.h) * static_cast<std::uint64_t>(samples);
}

}  // namespace ngb::gfx
