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

#include <algorithm>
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
    std::vector<std::vector<std::uint8_t>> mips;  // levels 1.. (each half the previous size, at least 1x1)
    std::uint64_t hash = 0;          // identity of the decoded texels, all levels (cache key in GPU renderers)
    // DXT kept compressed (ADR 0030 item j, MEM-7): for a renderer whose texture_bc() is true, Kelvin stores the BC1-3
    // blocks of every level instead of decoding them (rgba and mips stay empty). The CPU reference never gets these.
    std::uint8_t bc = 0;                                 // 0 decoded RGBA8, 1 BC1 (DXT1), 2 BC2 (DXT3), 3 BC3 (DXT5)
    std::vector<std::vector<std::uint8_t>> blocks;       // per level
    int levels() const { return bc ? static_cast<int>(blocks.size()) : 1 + static_cast<int>(mips.size()); }
    int level_w(int l) const { return std::max(1, w >> l); }
    int level_h(int l) const { return std::max(1, h >> l); }
    const std::vector<std::uint8_t>& level(int l) const { return l == 0 ? rgba : mips[static_cast<std::size_t>(l - 1)]; }
};

// A texture stage whose texels are a render target the title drew earlier (render to texture, RENDERER.md §10): the
// renderer samples its own image of that surface (at the internal resolution, without a trip through guest memory)
// instead of decoded guest bytes. Coordinates stay in the texture's terms: a w x h texture over the surface's
// top-left w x h pixels.
struct NvRtSource {
    std::uint32_t color_offset = 0;  // the render target (renderers key surfaces by colour offset)
    int surf_w = 0, surf_h = 0;      // its guest size
    int tex_w = 0, tex_h = 0;        // the texture's size as the title set it
    bool opaque = false;             // alpha reads as 1 (X8 or R5G6B5 texture formats, or a surface without alpha)
    bool valid() const { return surf_w > 0 && surf_h > 0 && tex_w > 0 && tex_h > 0; }
};

struct NvTexStage {
    NvTexMode mode = NvTexMode::None;
    std::shared_ptr<const NvTexture> tex;  // null: sampling returns (0, 0, 0, 1) unless rt is valid
    NvRtSource rt;                         // render-to-texture source (tex is null then)
    bool unnormalized = false;             // linear (rectangle) textures address in texels
    bool mag_linear = false, min_linear = false;
    std::uint8_t mip = 0;  // 0 = level 0 only, 1 = nearest level, 2 = linear between levels
    NvWrap wrap_u = NvWrap::Wrap, wrap_v = NvWrap::Wrap;
    Vec4 border;
};

struct NvSurface {
    std::uint32_t color_offset = 0;
    int w = 0, h = 0;          // surface clip size
    unsigned color_format = 0; // NV097_SET_SURFACE_FORMAT_COLOR_*
    // Depth/stencil ("zeta") buffer: NV097_SET_SURFACE_FORMAT_ZETA (0 none, 1 Z16, 2 Z24S8), keyed by its offset.
    unsigned zeta_format = 0;
    std::uint32_t zeta_offset = 0;
    bool has_zeta() const { return zeta_format == 1 || zeta_format == 2; }
    bool has_stencil() const { return zeta_format == 2; }
    bool operator<(const NvSurface& o) const { return color_offset < o.color_offset; }
};

struct NvBlend {
    bool enable = false;
    std::uint32_t sfactor = 1, dfactor = 0, equation = 0x8006;  // GL-style codes as the methods carry them
    std::uint32_t color = 0;                                    // ARGB
};

// Compare functions in the NV2A/GL low-nibble order, which is also VkCompareOp's: never, less, equal, lequal,
// greater, notequal, gequal, always.
enum NvCompare : std::uint8_t { kCmpNever, kCmpLess, kCmpEqual, kCmpLequal, kCmpGreater, kCmpNotEqual, kCmpGequal, kCmpAlways };
// Stencil operations, in VkStencilOp order (mapped from the GL codes the methods carry).
enum NvStencilOp : std::uint8_t { kStKeep, kStZero, kStReplace, kStIncrSat, kStDecrSat, kStInvert, kStIncrWrap, kStDecrWrap };

struct NvDepthStencil {
    bool depth_test = false, depth_write = true;
    std::uint8_t depth_func = kCmpLess;
    bool stencil_test = false;
    std::uint8_t stencil_func = kCmpAlways, stencil_ref = 0, stencil_read_mask = 0xFF, stencil_write_mask = 0xFF;
    std::uint8_t op_fail = kStKeep, op_zfail = kStKeep, op_zpass = kStKeep;
};

// Face culling in Vulkan terms: a triangle is front-facing when its framebuffer-space winding (y down) matches
// front_ccw (xemu draw.c maps the NV2A front face straight to VkFrontFace, (1)).
struct NvRaster {
    bool cull = false;
    bool cull_front = false, cull_back = true;
    bool front_ccw = true;
};

struct NvAlphaTest {
    bool enable = false;
    std::uint8_t func = kCmpAlways;
    std::uint8_t ref = 0;  // compared with round(alpha * 255) (xemu psh.c, (1))
};

struct NvDrawState {
    NvBlend blend;
    NvDepthStencil zs;
    NvRaster raster;
    NvAlphaTest alpha;
    std::uint32_t color_mask = 0x01010101;  // NV097_SET_COLOR_MASK layout: A bit 24, R 16, G 8, B 0
    IRect scissor;                          // window clip; empty = whole surface
    CombinerConfig combiner;
    Vec4 fog_color;
    std::array<NvTexStage, 4> stages;
};

// Renderer quality from the settings (R-08 / F2, SETTINGS_GFX_MATRIX.md §2.1-2.3). Applied between frames.
struct NvQuality {
    double scale = 1.0;   // internal resolution: render targets are the guest surface size times this (0.5..3)
    int anisotropy = 1;   // 1 = the game's sampler; 2..16 on linear-mipmapped samplers where the device supports it
    int msaa = 1;         // samples per pixel: 1, 2 or 4 (the highest the device supports up to this)
    bool operator==(const NvQuality& o) const {
        return scale == o.scale && anisotropy == o.anisotropy && msaa == o.msaa;
    }
    bool operator!=(const NvQuality& o) const { return !(*this == o); }
};

class NvRenderer {
public:
    virtual ~NvRenderer() = default;
    // Quality for the frames after this call (the CPU reference renderer ignores it: it renders at 1x).
    virtual void set_quality(const NvQuality& q) { (void)q; }
    // True when the renderer samples DXT textures as BC1-3 blocks (NvTexture::bc); Kelvin then skips the CPU decode.
    virtual bool texture_bc() const { return false; }
    // Clears `rect` (clamped to the surface) to `rgba`; channel_mask bit 0 R, 1 G, 2 B, 3 A.
    virtual void clear(const NvSurface& s, const IRect& rect, const Vec4& rgba, unsigned channel_mask) = 0;
    // Clears the surface's depth and/or stencil inside `rect` (no-op without a zeta buffer). depth in [0, 1].
    virtual void clear_zs(const NvSurface& s, const IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) = 0;
    // Draws a triangle list (3 vertices per triangle).
    virtual void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) = 0;
    // Draws indexed triangles (3 indices per triangle into `verts`): strips and fans share their vertices, so a GPU
    // renderer uploads each transformed vertex once. The default expands into a triangle list.
    virtual void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& verts,
                              const std::vector<std::uint32_t>& idx) {
        std::vector<NvVertex> tris;
        tris.reserve(idx.size());
        for (std::uint32_t i : idx) tris.push_back(verts[i]);
        draw(s, st, tris);
    }
    // The surface's current pixels (RGBA8; alpha forced to 255 for formats without alpha). False if never touched.
    virtual bool read(const NvSurface& s, Image* out) = 0;
    // True once the renderer cannot continue (a GPU renderer whose device was lost or ran out of memory, R-06): the
    // owner replaces it with the CPU reference renderer (Kelvin::set_renderer).
    virtual bool fatal() const { return false; }
};

// Reference rasteriser: homogeneous clipping against w > 0 (near plane), pixel centres, top-left rule, culling,
// perspective-correct attributes, the combiner evaluator of combiner.cpp, nearest or bilinear sampling with
// wrap/mirror/clamp/border, alpha test, depth and stencil tests (depth quantised to the zeta format), standard blend
// equations, colour mask.
class NvCpuRenderer final : public NvRenderer {
public:
    void clear(const NvSurface& s, const IRect& rect, const Vec4& rgba, unsigned channel_mask) override;
    void clear_zs(const NvSurface& s, const IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) override;
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) override;
    bool read(const NvSurface& s, Image* out) override;
    // Depth (and stencil) of a pixel of the surface's zeta buffer, for tests. False without one.
    bool read_zs(const NvSurface& s, int x, int y, float* depth, std::uint8_t* stencil) const;

private:
    struct Target {
        int w = 0, h = 0;
        std::vector<float> px;  // RGBA float, so blending matches a UNORM8 target after rounding
    };
    struct Zeta {
        int w = 0, h = 0;
        std::vector<float> z;
        std::vector<std::uint8_t> s;
    };
    Target& target(const NvSurface& s);
    Zeta* zeta(const NvSurface& s);
    std::shared_ptr<const NvTexture> rt_texture(const NvRtSource& rt) const;
    void raster_tri(const NvSurface& s, const NvDrawState& st, const NvVertex* v0, const NvVertex* v1, const NvVertex* v2);
    std::map<std::uint32_t, Target> targets_;
    std::map<std::uint32_t, Zeta> zetas_;
};

// Shared helpers (CPU renderer and tests).
// lod: log2 of the texel footprint per pixel (<= 0: magnification).
Vec4 nv_sample(const NvTexStage& st, double s, double t, double q, double lod = 0.0);
bool nv_compare(unsigned func, double a, double b);
std::uint8_t nv_stencil_op(unsigned op, std::uint8_t cur, std::uint8_t ref);
// Clips a triangle (clip space) against w >= kNvNearW, z >= 0 and z <= w; returns the polygon's vertex count
// (0 or 3..6, fan order) written to out.
constexpr float kNvNearW = 1e-5f;
int nv_clip_near(const NvVertex* in3, NvVertex* out /* 6 */);
bool nv_format_has_alpha(unsigned color_format);

}  // namespace ngb::gfx
