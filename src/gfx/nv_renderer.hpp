// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: the renderer interface the Kelvin decoder draws through (first renderer slice, ADR 0025), and the
// CPU reference implementation used for goldens. A Vulkan implementation lives in src/pgraph/vk_renderer.* (ADR 0011:
// no Vulkan in src/gfx).
//
// Everything arrives already processed: vertices in Vulkan clip space (x right, y down, z in [0, w]) with the
// combiner inputs as attributes, textures decoded to RGBA8, the pixel stage as a CombinerConfig. Primitives are
// triangle lists. Surfaces are identified by their colour offset in the colour DMA object.
#pragma once
#include "combiner.hpp"
#include "image.hpp"
#include "render_scale.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

namespace ngb::gfx {

struct NvVertex {
    float pos[4] = {0, 0, 0, 1};
    float v0[4] = {0, 0, 0, 1}, v1[4] = {0, 0, 0, 1};
    float t[4][4] = {};
    float fog = 1.0f;
};
constexpr int kNvVertexFloats = 4 + 4 + 4 + 16 + 1;
static_assert(sizeof(NvVertex) == kNvVertexFloats * sizeof(float), "NvVertex is a packed float array");

// Texture stage mode (PS_TEXTUREMODES subset; xemu psh_regs.h, read for facts).
enum class NvTexMode : std::uint8_t { None = 0, Project2D = 1, PassThru = 4 };
enum class NvWrap : std::uint8_t { Wrap, Mirror, Clamp, Border };

struct NvTexture {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;  // decoded level 0
    std::uint64_t hash = 0;          // of the decoded texels (cache key in GPU renderers)
};

struct NvTexStage {
    NvTexMode mode = NvTexMode::None;
    std::shared_ptr<const NvTexture> tex;  // null: sampling returns (0, 0, 0, 1)
    bool unnormalized = false;             // linear (rectangle) textures address in texels
    bool mag_linear = false, min_linear = false;
    NvWrap wrap_u = NvWrap::Wrap, wrap_v = NvWrap::Wrap;
    Vec4 border;
};

struct NvSurface {
    std::uint32_t color_offset = 0;
    int w = 0, h = 0;          // surface clip size
    unsigned color_format = 0; // NV097_SET_SURFACE_FORMAT_COLOR_*
    bool operator<(const NvSurface& o) const { return color_offset < o.color_offset; }
};

struct NvBlend {
    bool enable = false;
    std::uint32_t sfactor = 1, dfactor = 0, equation = 0x8006;  // GL-style codes as the methods carry them
    std::uint32_t color = 0;                                    // ARGB
};

struct NvDrawState {
    NvBlend blend;
    std::uint32_t color_mask = 0x01010101;  // NV097_SET_COLOR_MASK layout: A bit 24, R 16, G 8, B 0
    IRect scissor;                          // window clip; empty = whole surface
    CombinerConfig combiner;
    Vec4 fog_color;
    std::array<NvTexStage, 4> stages;
};

class NvRenderer {
public:
    virtual ~NvRenderer() = default;
    // Clears `rect` (clamped to the surface) to `rgba`; channel_mask bit 0 R, 1 G, 2 B, 3 A.
    virtual void clear(const NvSurface& s, const IRect& rect, const Vec4& rgba, unsigned channel_mask) = 0;
    // Draws a triangle list (3 vertices per triangle).
    virtual void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) = 0;
    // The surface's current pixels (RGBA8; alpha forced to 255 for formats without alpha). False if never touched.
    virtual bool read(const NvSurface& s, Image* out) = 0;
};

// Reference rasteriser: pixel centres, top-left rule, perspective-correct attributes, the combiner evaluator of
// combiner.cpp, nearest or bilinear sampling with wrap/mirror/clamp/border, standard blend equations, colour mask.
class NvCpuRenderer final : public NvRenderer {
public:
    void clear(const NvSurface& s, const IRect& rect, const Vec4& rgba, unsigned channel_mask) override;
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) override;
    bool read(const NvSurface& s, Image* out) override;

private:
    struct Target {
        int w = 0, h = 0;
        std::vector<float> px;  // RGBA float, so blending matches a UNORM8 target after rounding
    };
    Target& target(const NvSurface& s);
    std::map<std::uint32_t, Target> targets_;
};

// Shared helpers (CPU renderer and tests).
Vec4 nv_sample(const NvTexStage& st, double s, double t, double q);
bool nv_format_has_alpha(unsigned color_format);

}  // namespace ngb::gfx
