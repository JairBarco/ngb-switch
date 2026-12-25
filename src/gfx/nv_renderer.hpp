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

// Texture stage mode (PS_TEXTUREMODES subset; xemu psh_regs.h, read for facts). Shadow: PROJECT3D over a depth texture
// whose texels are a zeta buffer the title drew earlier (NGB_PGRAPH_SHADOWS=map, RENDERER.md "Shadow maps").
// BumpEnv / BumpEnvLum: texture shader modes 6 and 7 (BUMPENVMAP, BUMPENVMAP_LUMINANCE): the stage's own texture is
// sampled at its coordinates plus the 2x2 bump matrix times (b, g) of an earlier stage's result (NvBump::input), the
// luminance variant then has its rgb scaled by clamp(r * scale + offset, 0, 1) of that result ((U): alpha kept, as the
// NV_texture_shader OFFSET_TEXTURE_2D_SCALE operation). Only with NGB_PGRAPH_BUMPMAP=1.
enum class NvTexMode : std::uint8_t { None = 0, Project2D = 1, Shadow = 2, PassThru = 4, BumpEnv = 6, BumpEnvLum = 7 };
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
    bool snorm = false;   // rgba bytes are signed (-128..127 as -1..1; nv_tex_signed formats)
    // Movie frames (rc11, NvRenderer::texture_movie()): `rgba` holds the guest's A8R8G8B8 bytes as they are (B, G, R, A
    // in memory), one level, sampled as B8G8R8A8 (the same texels as the CPU decode). `movie` names the stream (one per
    // guest buffer Kelvin saw rewritten); every frame's copy has a hash of its own and goes into that stream's ring.
    bool bgra = false;
    std::uint32_t movie = 0;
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

// A shadow-map stage's depth texture: the renderer's own image of a zeta buffer (keyed by zeta offset and the guest size
// of the surface it was drawn with), compared with the projected depth r/q (NvShadowSource::compare).
struct NvShadowSource {
    std::uint32_t zeta_offset = 0;
    int surf_w = 0, surf_h = 0;      // the surface the zeta buffer was drawn with (guest size)
    int tex_w = 0, tex_h = 0;        // the texture's size as the title set it (over the zeta's top-left corner)
    unsigned zeta_format = 0;        // 1 Z16, 2 Z24S8
    std::uint8_t func = 0;           // SET_SHADOW_DEPTH_FUNC (NvCompare order): pass when texel OP ref
    float zdiv = 16777215.0f;        // r/q / zdiv is the reference in the zeta image's [0, 1] (the shadow pass's clip max)
    bool valid() const { return surf_w > 0 && surf_h > 0 && tex_w > 0 && tex_h > 0 && zeta_format != 0; }
};

struct NvTexStage {
    NvTexMode mode = NvTexMode::None;
    NvShadowSource zs;                     // Shadow mode: the depth image (tex and rt are null/invalid then)
    std::shared_ptr<const NvTexture> tex;  // null: sampling returns (0, 0, 0, 1) unless rt is valid
    NvRtSource rt;                         // render-to-texture source (tex is null then)
    bool unnormalized = false;             // linear (rectangle) textures address in texels
    bool mag_linear = false, min_linear = false;
    std::uint8_t mip = 0;  // 0 = level 0 only, 1 = nearest level, 2 = linear between levels
    float lod_bias = 0.0f; // the title's own mip LOD bias (SET_TEXTURE_FILTER bits 0-12, signed, 1/256 units), in levels
    // The title's own max anisotropy for this stage (SET_TEXTURE_CONTROL0 bits 4-5, LOG_MAX_ANISO: 1, 2, 4 or 8). The
    // renderer filters at least this much (as the NV2A did) and at most the device limit; the preset may raise it.
    std::uint8_t max_aniso = 1;
    // Shadow stages only, G5a (gfx/shadow_pcf_size.hpp, opt-in NGB_PGRAPH_SHADOW_PCF_MIN_PX): the draw is small or far on
    // screen, so its shadow maps take one compare instead of the 2x2 PCF. Always false unless that switch is set.
    bool pcf_small = false;
    NvWrap wrap_u = NvWrap::Wrap, wrap_v = NvWrap::Wrap;
    Vec4 border;
    // BumpEnv / BumpEnvLum (SET_TEXTURE_SET_BUMP_ENV_MAT/SCALE/OFFSET, SET_SHADER_OTHER_STAGE_INPUT): the offset is
    // (mat[0] du + mat[2] dv, mat[1] du + mat[3] dv) with du, dv the b and g of stage `input`'s result.
    struct NvBump {
        float mat[4] = {0, 0, 0, 0};
        float scale = 0, offset = 0;
        int input = 0;
        bool src_signed = true;   // false: the source texels are unsigned bytes, reinterpreted as signed (nv_bump_signed)
    } bump;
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
    // Polygon offset (SET_POLY_OFFSET_FILL_ENABLE/SCALE/BIAS), only passed with NGB_PGRAPH_SHADOWS=map: depth += factor *
    // max depth slope + units * (one step of the zeta format), as glPolygonOffset / Vulkan depth bias.
    bool poly_offset = false;
    float offset_factor = 0.0f, offset_units = 0.0f;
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
    // ADR 0041: changes whenever `combiner` may have changed (Kelvin's combiner dirty bit); 0 = unknown. A renderer may
    // reuse what it derived from an equal non-zero generation (with an equal fog colour) instead of rebuilding it.
    std::uint64_t combiner_gen = 0;
    Vec4 fog_color;
    std::array<NvTexStage, 4> stages;
};

// Renderer quality from the settings (R-08 / F2, SETTINGS_GFX_MATRIX.md §2.1-2.3). Applied between frames.
struct NvQuality {
    double scale = 1.0;   // internal resolution: render targets are the guest surface size times this (0.5..3)
    int anisotropy = 1;   // 1 = the game's sampler; 2..16 on linear-mipmapped samplers where the device supports it
    int msaa = 1;         // samples per pixel: 1, 2 or 4 (the highest the device supports up to this)
    // Mip LOD bias added to every mipmapped sampler (0 = the game's own LOD; +1 samples one level smaller, fewer texels
    // fetched). Textures without mips (HUD, fonts, render targets) are never touched. Clamped to 0..2 and to the device limit.
    float lod_bias = 0.0f;
    // Shadows (Settings > Graphics > Shadows, shadow_quality != off): shadow-map stages compare with the zeta buffer the
    // title drew (Kelvin ShadowPolicy::Map) instead of reading lit. NGB_PGRAPH_SHADOWS=legacy|lit|map overrides it.
    bool shadow_maps = true;
    // rc10.1 shadow cost per level: true keeps the hardware-style 2x2 PCF where the title filters the shadow map linearly
    // (4 compares per lookup); false compares once (Shadows Low). Shadows stay on either way.
    bool shadow_pcf = true;
    // Movie upscaling (settings v14 movie_upscaling, default on): a movie frame (NvTexture::movie, at least 320x240) drawn
    // into a render target larger than the frame is first upscaled to the target's size with FSR1 EASU + RCAS (once per
    // movie frame), and the title's draw samples that image. Off: the frame as uploaded (bilinear in the title's draw).
    bool movie_fsr = true;
    // Stable 30 (settings v16, off by default): not an image knob. While set, the renderer keeps every pipeline recipe,
    // also the ones first drawn in this session, built in the background at the presets' other MSAA count as well, so
    // the mode's MSAA step finds its pipelines (VkNvRenderer::set_prewarm_also_samples names the counts).
    bool keep_other_msaa_warm = false;
    bool operator==(const NvQuality& o) const {
        return scale == o.scale && anisotropy == o.anisotropy && msaa == o.msaa && lod_bias == o.lod_bias &&
               shadow_maps == o.shadow_maps && shadow_pcf == o.shadow_pcf && movie_fsr == o.movie_fsr &&
               keep_other_msaa_warm == o.keep_other_msaa_warm;
    }
    bool operator!=(const NvQuality& o) const { return !(*this == o); }
};

// Fixed-function transform on the GPU (ADR 0028 option 2). Kelvin hands a renderer that supports it the guest's raw
// attribute bytes and the fixed-function state instead of transformed vertices; the renderer's FF vertex shader
// (src/pgraph/shaders/pgraph_ff.vert) does what Kelvin::transform does on the CPU (the reference, kept for tests and
// for renderers without the path).
//
// State block (std140, binding 7 of the shader; offsets in 32-bit words, vec4 = 4 words):
//   0 flags0: colour material, light enable mask, light control, bits (1 lighting, 2 specular, 4 normalisation,
//             8 texgen view model)
//   4 flags1: fog enable, fog mode, fog gen mode, skin mode     8 flags2: texture-matrix enable bits, texgen in use
//  12 viewport: surface w, h, clip max (z range), 0           16 composite rows 0-3 (transform constants 0-3)
//  32 viewport offset (constant 59)   36 fog params   40 fog plane   44 material emission rgb, alpha
//  48 scene ambient   52 eye position   56 specular L, M, N   60 inline attribute values [16]
// 124 model-view rows [4 x 4]   188 inverse model-view rows [4 x 4]   252 texture-matrix rows [4 x 4]
// 316 texgen modes per stage (S, T, R, Q)   332 texgen planes [stage * 4 + coordinate]
// 396 lights [8] x 9 vec4: ambient rgb + range, diffuse, specular, half vector, direction, position, attenuation,
//     spot falloff, spot direction
constexpr int kNvFfStateWords = 396 + 8 * 36;
// Per-draw block (binding 6): per attribute i, word 2i = byte offset of vertex 0 in the attribute buffer, word 2i + 1 =
// stride | type << 16 | count << 24 (count 0: the inline value is used).
constexpr int kNvFfDrawWords = 32;
// Specialisation of the FF vertex shader (constant ids 0-3): lighting, skin mode, texgen or texture matrices, fog.
struct NvFfVariant {
    std::uint8_t lit = 0, skin = 0, texgen = 0, fog = 0;
    std::uint32_t key() const { return 1u << 31 | lit | std::uint32_t(skin) << 1 | std::uint32_t(texgen) << 4 | std::uint32_t(fog) << 5; }
};
struct NvFfAttr {
    const std::uint8_t* data = nullptr;  // vertex 0 of the draw (host pointer into guest memory or the inline array)
    std::uint32_t bytes = 0;              // readable bytes from data (covers every vertex the indices name)
    std::uint32_t stride = 0;
    std::uint8_t type = 0, count = 0;     // SET_VERTEX_DATA_ARRAY_FORMAT type; count 0 = inline value
};
// Indices a renderer writes itself (NvRenderer::index_gen): the triangle list of primitive `prim` (SET_BEGIN_END
// code) over `n` positions, as vtx::tri_list builds it (src/gfx/vtx_index.hpp), position k naming vertex gidx[k] - base
// of the uploaded span (gidx null: vertex k). count = vtx::tri_list_size(prim, n). gidx stays valid for the call only.
struct NvIndexGen {
    unsigned prim = 0;
    std::size_t n = 0, count = 0;
    const std::uint32_t* gidx = nullptr;
    std::uint32_t base = 0;
};
// A byte ring the renderer owns and the GPU reads in place (NvRenderer::upload_ring): a producer on another thread
// (RenderSplit) writes a draw's attribute bytes and triangle list into it once, and the draw names them there instead
// of the renderer copying them into its own rings. Persistently mapped, host-coherent.
struct NvUploadRing {
    std::uint8_t* map = nullptr;
    std::size_t size = 0;   // 0: the renderer has none
};
// Where a raw draw's bytes are (NvFfDraw / NvVpDraw): in_ring = every attribute's data points into the upload ring;
// ring_idx = its triangle list is there too (gen.count indices, 4-aligned); null with in_ring: idx or gen as usual.
struct NvRingRef {
    bool in_ring = false;
    const std::uint32_t* ring_idx = nullptr;
};
struct NvFfDraw {
    std::array<NvFfAttr, 16> attr;
    std::uint32_t vertices = 0;                       // indices are below this
    const std::vector<std::uint32_t>* idx = nullptr;  // triangle list; null: gen describes it
    NvIndexGen gen;
    NvRingRef ring;
    std::array<std::uint32_t, kNvFfStateWords> state{};
    NvFfVariant variant;
};

// Vertex programs on the GPU (ADR 0028 amendment 4, GFX-12). Kelvin hands a renderer that supports it the guest's raw
// attribute bytes (as for NvFfDraw), the transform program and the transform constants; the renderer's VP uber vertex
// shader (src/pgraph/shaders/pgraph_vp.vert) interprets the program per vertex as gfx::vp_run does on the CPU (the
// reference) and applies Kelvin::transform's VP epilogue (fog factor, clip space, colour clamps).
//
// Program block (std140, binding 7 of the VP shader): kVpMaxInstructions x uvec4, the 4 words of each instruction.
// Written once per distinct program per submit context (keyed by program_hash).
constexpr int kNvVpProgramWords = 136 * 4;
// State block (std140, binding 8; offsets in 32-bit words): 0 header (program start, flags: 1 fog enable, 2 specular;
// fog mode, 0)   4 viewport: surface w, h, clip max (z range), 0   8 fog params   12 inline attribute values [16]
// 76 transform constants [192]. Written once per distinct block per submit context (const_gen, see below).
constexpr int kNvVpStateWords = 76 + 192 * 4;
constexpr int kNvVpHeaderWords = 76;   // the part before the constants
struct NvVpDraw {
    std::array<NvFfAttr, 16> attr;                    // as NvFfDraw::attr
    std::uint32_t vertices = 0;
    const std::vector<std::uint32_t>* idx = nullptr;  // triangle list; null: gen describes it
    NvIndexGen gen;                                   // as NvFfDraw::gen
    NvRingRef ring;                                   // as NvFfDraw::ring
    const std::uint32_t* program = nullptr;           // kNvVpProgramWords words
    std::uint64_t program_hash = 0;                   // identity of the program words (0 = unknown: compare the words)
    std::array<std::uint32_t, kNvVpStateWords> state{};
    // Changes whenever the constants may have changed (Kelvin's constant dirty bit); 0 = unknown. A renderer may reuse
    // the block it wrote for an equal non-zero generation when the header words are equal too.
    std::uint64_t const_gen = 0;
};

class NvRenderer {
public:
    virtual ~NvRenderer() = default;
    // GPU fixed-function transform (ADR 0028): when true, Kelvin calls draw_ff() for fixed-function draws from vertex
    // arrays and inline arrays; otherwise (and for the CPU reference) it transforms on the CPU and calls draw_indexed().
    virtual bool gpu_ff() const { return false; }
    virtual void draw_ff(const NvSurface& s, const NvDrawState& st, const NvFfDraw& d) { (void)s; (void)st; (void)d; }
    // GPU vertex programs (ADR 0028 amendment 4): when true, Kelvin calls draw_vp() for transform-program draws from
    // vertex arrays and inline arrays (not immediate mode, traced draws or two-sided lighting, which stay on the CPU).
    virtual bool gpu_vp() const { return false; }
    virtual void draw_vp(const NvSurface& s, const NvDrawState& st, const NvVpDraw& d) { (void)s; (void)st; (void)d; }
    // When true, Kelvin hands draw_ff()/draw_vp() the index description (NvFfDraw::gen, idx null) instead of a built
    // triangle list: the renderer writes the indices straight into its index buffer (no list in between, no copy).
    // A renderer that queues draws for later (or forwards them) keeps the default and gets idx.
    virtual bool index_gen() const { return false; }
    // Upload ring (rc9): a renderer that can draw raw attributes and indices from a ring it owns returns it here
    // (created on the first call, `bytes` long; size 0: not supported; a later call returns the same ring once the GPU
    // is done with it, for a new producer that starts at its beginning). A producer writes into a part of it only after
    // gpu_done() has reached the gpu_next() it read after the last draw that named that part, so the GPU never reads a
    // byte being rewritten. Both are called on the thread that draws.
    virtual NvUploadRing upload_ring(std::size_t bytes) { (void)bytes; return {}; }
    // The GPU submit the next recorded draw goes into, and the last submit known complete (monotonic serials).
    virtual std::uint64_t gpu_next() const { return 0; }
    virtual std::uint64_t gpu_done() const { return 0; }
    // Quality for the frames after this call (the CPU reference renderer ignores it: it renders at 1x).
    virtual void set_quality(const NvQuality& q) { (void)q; }
    // True when the renderer samples DXT textures as BC1-3 blocks (NvTexture::bc); Kelvin then skips the CPU decode.
    virtual bool texture_bc() const { return false; }
    // True when the renderer takes movie frames (NvTexture::movie, BGRA bytes uploaded as they are, without the texture
    // cache); Kelvin then neither hashes nor decodes a linear A8R8G8B8 buffer the guest keeps rewriting.
    virtual bool texture_movie() const { return false; }
    // True when shadow-map stages should compare with the zeta buffer (NvQuality::shadow_maps as applied, or the env
    // override): Kelvin's ShadowPolicy::Auto follows it per draw. Called on the decoding thread (thread-safe).
    virtual bool shadow_maps() const { return false; }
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
    static Vec4 shadow_sample(const NvTexStage& ts, const Zeta* z, const Vec4& tc);
    void raster_tri(const NvSurface& s, const NvDrawState& st, const NvVertex* v0, const NvVertex* v1, const NvVertex* v2);
    std::map<std::uint32_t, Target> targets_;
    std::map<std::uint32_t, Zeta> zetas_;
    std::array<const Zeta*, 4> shadow_z_{};   // per stage, the zeta buffer a Shadow stage compares with (draw() only)
};

// Shared helpers (CPU renderer and tests).
// lod: log2 of the texel footprint per pixel (<= 0: magnification).
Vec4 nv_sample(const NvTexStage& st, double s, double t, double q, double lod = 0.0);
// Bump-env maths (BumpEnv / BumpEnvLum stages). nv_bump_signed: an unsigned 0..1 component read as a signed byte
// (0..127 as 0..1, 128..255 as -1..-1/127). nv_bump_offset: the coordinate offset for the source result `src`
// (du = b, dv = g). nv_bump_luminance: the rgb factor of the luminance variant.
double nv_bump_signed(double c);
void nv_bump_offset(const NvTexStage::NvBump& b, const Vec4& src, double* ds, double* dt);
double nv_bump_luminance(const NvTexStage::NvBump& b, const Vec4& src);
bool nv_compare(unsigned func, double a, double b);
// NV2A shadow-map compare (SET_SHADOW_DEPTH_FUNC, NvCompare order): 1 when `texel OP ref` holds, else 0. The operands are
// in this order on the hardware (texel first), the reverse of a Vulkan compare sampler's `ref OP texel`.
double nv_shadow_compare(unsigned func, double texel, double ref);
// Shadow-map lookup at normalised (u, v) of a w x h depth image z (row-major, [0, 1]), coordinates clamped to the edge
// texels. Nearest: one compare. Linear: the four texels around (u, v) are compared first and the 0/1 results are
// blended bilinearly (percentage-closer filtering, as the NV2x hardware filters shadow maps), never the depths.
double nv_shadow_lookup(const float* z, int w, int h, double u, double v, double ref, unsigned func, bool linear);
std::uint8_t nv_stencil_op(unsigned op, std::uint8_t cur, std::uint8_t ref);
// Clips a triangle (clip space) against w >= kNvNearW, z >= 0 and z <= w; returns the polygon's vertex count
// (0 or 3..6, fan order) written to out.
constexpr float kNvNearW = 1e-5f;
int nv_clip_near(const NvVertex* in3, NvVertex* out /* 6 */);
bool nv_format_has_alpha(unsigned color_format);

}  // namespace ngb::gfx
