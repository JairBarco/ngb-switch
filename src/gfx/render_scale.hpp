// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: render-scale maths. Resolution presets (docked/handheld), aspect and widescreen sizing,
// viewport/scissor rounding, render-target classification and the screen-space-effect sizing rules of
// docs/architecture/RENDERER.md §9, §10, §13, §14 and docs/architecture/SETTINGS_GFX_MATRIX.md §2.1.
// Pure functions, no Vulkan, no libnx. Every number that is a design default (not a measurement) is labelled.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::gfx {

enum class OperationMode { Handheld, Docked };
enum class Aspect { Original4x3, Wide16x9, Wide16x10 };
enum class PresetId { Handheld, HandheldBattery, Docked, DockedQuality, Original };
enum class AaMode { Off, Fxaa, Msaa2, Msaa4 };
enum class BloomMode { Original, Corrected, High, Off };
enum class UpscaleFilter { Nearest, Bilinear, SharpBilinear };

struct Size {
    int w = 0, h = 0;
    bool operator==(const Size& o) const { return w == o.w && h == o.h; }
    bool operator!=(const Size& o) const { return !(*this == o); }
};
// Integer rectangle, half-open: [x0, x1) x [y0, y1).
struct IRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int w() const { return x1 - x0; }
    int h() const { return y1 - y0; }
    bool operator==(const IRect& o) const { return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1; }
};
struct Viewport {
    double x = 0, y = 0, w = 0, h = 0, min_z = 0, max_z = 1;
};

// The guest's own framebuffer size. NG Black renders 640x480 (RENDERER.md §9 classifies >= 640x448 as main scene).
constexpr Size kGuestBackBuffer{640, 480};
constexpr double kMinCustomScale = 0.5;
constexpr double kMaxCustomScale = 3.0;
constexpr int kMaxTargetDim = 4096;  // cap for scaled effect targets (RENDERER.md §9)

double aspect_ratio(Aspect a);
// Width for a given number of lines at an aspect, rounded to the nearest even number (chroma/blit friendly).
int width_for_lines(int lines, Aspect a);
Size scene_size_for_lines(int lines, Aspect a);
// Custom render scale (SETTINGS_GFX_MATRIX "custom 0.5-3.0"): lines = 480 * scale, clamped, rounded to even.
Size scene_size_for_scale(double scale, Aspect a);

struct Preset {
    PresetId id;
    const char* name;
    OperationMode mode;
    Size output;              // swapchain / NWindow size
    int scene_lines;          // scene height; width follows the aspect
    bool point_upscale;       // "Original": 640x480 nearest-upscaled
    int anisotropy;           // 0 = original (game sampler)
    AaMode aa;
    int shadow_scale;
    BloomMode bloom;
    double gpu_mhz_request;   // design default, not a measurement
};
// Presets from RENDERER.md §13 (design defaults; costs in SETTINGS_GFX_MATRIX.md are estimates).
const std::vector<Preset>& presets();
const Preset& preset(PresetId id);
PresetId default_preset(OperationMode mode);

// Where the scene lands on the output surface: the largest rect of the scene's aspect that fits, centred,
// with an even width/height. Pillarbox for narrower aspects, letterbox for wider ones.
IRect content_rect(Size output, Aspect a);

struct OutputPlan {
    Size scene;
    IRect content;
    enum class Kind { Identity, Upscale, Downscale } kind = Kind::Identity;
    UpscaleFilter upscale = UpscaleFilter::Bilinear;
    int box_steps = 0;        // 2:1 box downscale steps before the final area/bilinear pass (RENDERER.md §15)
    bool final_area = false;  // remaining ratio > 1 after the box steps needs an area filter
};
OutputPlan plan_output(const Preset& p, Aspect a);
OutputPlan plan_output(Size scene, Size output, Aspect a, bool point_upscale);

// ---- Viewport / scissor rounding ---------------------------------------------------------------------
// Edge-based rounding: each guest edge maps to round(edge * s). Adjacent guest rects therefore stay adjacent
// after scaling (no gaps, no overlaps), and a full-target guest rect maps to the full scaled target.
int scale_edge(int guest_edge, double s);
IRect scale_rect(const IRect& guest, double sx, double sy, Size target);
// Viewports are float in Vulkan, so they scale exactly (no rounding).
Viewport scale_viewport(const Viewport& guest, double sx, double sy);
// The game's +0.5 console-pixel offset stays half a *console* pixel: 0.5 * scale target pixels (RENDERER.md §9).
double half_pixel_offset(double s);

// ---- Render-target classification (RENDERER.md §9) ------------------------------------------------------
enum class TargetClass { MainScene, Effect, Shadow, SmallSim, Glow };
const char* to_string(TargetClass c);
struct TargetDesc {
    Size guest;
    bool is_back_buffer = false;
    bool depth_only = false;
    bool sampled_later = false;    // used as a texture after being rendered
    bool compare_sampled = false;  // sampled with a depth-compare sampler (confirms a shadow map)
};
struct ScaleSettings {
    double sx = 1.0, sy = 1.0;  // scene scale (scene size / guest back buffer)
    int shadow_scale = 1;
    BloomMode bloom = BloomMode::Corrected;
};
TargetClass classify(const TargetDesc& d);
Size scaled_target_size(const TargetDesc& d, const ScaleSettings& s);

// ---- Screen-space effect sizing rules (RENDERER.md §9-§10) ----------------------------------------------
enum class BlitFilter { Copy, Nearest, Bilinear, Area };
// Resolve/copy filter for src -> dst sizes. Downscale ratio < 1.25: nearest; 1.25..2: bilinear; > 2: area.
BlitFilter blit_filter(Size src, Size dst);
// Corrected bloom: bright pass downsampled to a fixed 256x256 regardless of scale.
Size corrected_bloom_size();
// Two inputs of one draw must share a scale, or one of them is resampled first.
bool needs_resample(double scale_a, double scale_b);

struct DepthBias {
    double constant = 0, slope = 0;
};
// Only the slope part is per pixel and scales; the constant part is in depth-format units and stays.
DepthBias scale_depth_bias(const DepthBias& guest, double s);
struct PointSize {
    double size = 1;
    bool as_quad = false;  // larger than the device range: draw as a quad instead
};
PointSize scale_point_size(double guest_size, double s, double device_max);
PointSize scale_line_width(double guest_width, double s, double device_max, bool wide_lines_supported);
// Optional LOD bias -log2(scale), off by default (SETTINGS_GFX_MATRIX §2.2), clamped to +-max_bias.
double lod_bias_for_scale(double s, double max_bias);
// Colour + depth bytes for one full-screen pair: (4 + 4) * pixels * samples (RENDERER.md §11).
std::uint64_t target_pair_bytes(Size s, int samples);

}  // namespace ngb::gfx
