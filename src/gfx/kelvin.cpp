// SPDX-License-Identifier: GPL-3.0-or-later
#include "../platform/prof_hooks.hpp"
#include "kelvin.hpp"

#include "hash.hpp"
#include "nv_texture.hpp"
#include "vtx_index.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ngb::gfx {

namespace {

// Kelvin methods (nv2a_regs.h, (1)).
enum : std::uint32_t {
    M_SET_OBJECT = 0x0000, M_NOP = 0x0100, M_WAIT_FOR_IDLE = 0x0110, M_FLIP_READ = 0x0120, M_FLIP_WRITE = 0x0124,
    M_FLIP_MODULO = 0x0128, M_FLIP_INCREMENT_WRITE = 0x012C, M_FLIP_STALL = 0x0130,
    M_DMA_NOTIFIES = 0x0180, M_DMA_A = 0x0184, M_DMA_B = 0x0188, M_DMA_STATE = 0x0190, M_DMA_COLOR = 0x0194,
    M_DMA_ZETA = 0x0198, M_DMA_VERTEX_A = 0x019C, M_DMA_VERTEX_B = 0x01A0, M_DMA_SEMAPHORE = 0x01A4,
    M_DMA_REPORT = 0x01A8,
    M_SURFACE_CLIP_H = 0x0200, M_SURFACE_CLIP_V = 0x0204, M_SURFACE_FORMAT = 0x0208, M_SURFACE_PITCH = 0x020C,
    M_SURFACE_COLOR_OFFSET = 0x0210, M_SURFACE_ZETA_OFFSET = 0x0214,
    M_COMBINER_ALPHA_ICW = 0x0260, M_COMBINER_SPECULAR_FOG_CW0 = 0x0288, M_COMBINER_SPECULAR_FOG_CW1 = 0x028C,
    M_CONTROL0 = 0x0290, M_FOG_COLOR = 0x02A8, M_WINDOW_CLIP_TYPE = 0x02B4, M_WINDOW_CLIP_H = 0x02C0,
    M_WINDOW_CLIP_V = 0x02E0, M_ALPHA_TEST_ENABLE = 0x0300, M_BLEND_ENABLE = 0x0304,
    M_CULL_FACE_ENABLE = 0x0308, M_DEPTH_TEST_ENABLE = 0x030C, M_LIGHTING_ENABLE = 0x0314,
    M_STENCIL_TEST_ENABLE = 0x032C, M_ALPHA_FUNC = 0x033C, M_ALPHA_REF = 0x0340, M_DEPTH_FUNC = 0x0354,
    M_DEPTH_MASK = 0x035C, M_STENCIL_MASK = 0x0360, M_STENCIL_FUNC = 0x0364, M_STENCIL_FUNC_REF = 0x0368,
    M_STENCIL_FUNC_MASK = 0x036C, M_STENCIL_OP_FAIL = 0x0370, M_STENCIL_OP_ZFAIL = 0x0374, M_STENCIL_OP_ZPASS = 0x0378,
    M_CULL_FACE = 0x039C, M_FRONT_FACE = 0x03A0,
    M_BLEND_SFACTOR = 0x0344, M_BLEND_DFACTOR = 0x0348, M_BLEND_COLOR = 0x034C, M_BLEND_EQUATION = 0x0350,
    M_COLOR_MASK = 0x0358, M_CLIP_MIN = 0x0394, M_CLIP_MAX = 0x0398, M_SPECULAR_ENABLE = 0x03B8,
    M_TEXGEN_S = 0x03C0,  // 4 stages x 16 bytes (S, T, R, Q)
    M_FOG_MODE = 0x029C, M_FOG_GEN_MODE = 0x02A0, M_FOG_ENABLE = 0x02A4, M_LIGHT_CONTROL = 0x0294,
    M_DITHER_ENABLE = 0x0310, M_POINT_PARAMS_ENABLE = 0x0318, M_POINT_SMOOTH_ENABLE = 0x031C,
    M_LINE_SMOOTH_ENABLE = 0x0320, M_POLY_SMOOTH_ENABLE = 0x0324, M_SKIN_MODE = 0x0328,
    M_POLY_OFFSET_POINT_ENABLE = 0x0330, M_POLY_OFFSET_LINE_ENABLE = 0x0334, M_POLY_OFFSET_FILL_ENABLE = 0x0338,
    M_SHADE_MODE = 0x037C, M_LINE_WIDTH = 0x0380, M_POLY_OFFSET_SCALE = 0x0384, M_POLY_OFFSET_BIAS = 0x0388,
    M_FRONT_POLYGON_MODE = 0x038C, M_BACK_POLYGON_MODE = 0x0390, M_NORMALIZATION_ENABLE = 0x03A4,
    M_LIGHT_ENABLE_MASK = 0x03BC, M_TEXTURE_MATRIX_ENABLE = 0x0420, M_POINT_SIZE = 0x043C,
    M_MODEL_VIEW_MATRIX = 0x0480, M_INVERSE_MODEL_VIEW_MATRIX = 0x0580, M_TEXTURE_MATRIX = 0x06C0,
    M_TEXGEN_PLANE = 0x0840, M_FOG_PARAMS = 0x09C0, M_FOG_PLANE = 0x09D0, M_PROVOKING_VERTEX = 0x09FC,
    M_LOGIC_OP_ENABLE = 0x17BC, M_ZMIN_MAX_CONTROL = 0x1D78, M_ANTI_ALIASING_CONTROL = 0x1D7C,
    M_COMPOSITE_MATRIX = 0x0680, M_VIEWPORT_OFFSET = 0x0A20, M_COMBINER_FACTOR0 = 0x0A60,
    M_COMBINER_FACTOR1 = 0x0A80, M_COMBINER_ALPHA_OCW = 0x0AA0, M_COMBINER_COLOR_ICW = 0x0AC0,
    M_VIEWPORT_SCALE = 0x0AF0, M_TRANSFORM_PROGRAM = 0x0B00, M_TRANSFORM_CONSTANT = 0x0B80,
    M_VERTEX3F = 0x1500, M_VERTEX4F = 0x1518, M_NORMAL3F = 0x1530, M_DIFFUSE4F = 0x1550, M_DIFFUSE3F = 0x1560,
    M_DIFFUSE4UB = 0x156C, M_SPECULAR4F = 0x1570, M_SPECULAR3F = 0x1580, M_SPECULAR4UB = 0x158C,
    M_TEXCOORD0_2F = 0x1590, M_TEXCOORD0_4F = 0x15A0, M_TEXCOORD1_2F = 0x15B8, M_TEXCOORD1_4F = 0x15C8,
    M_TEXCOORD2_2F = 0x15E0, M_TEXCOORD2_4F = 0x15F0, M_TEXCOORD3_2F = 0x1608, M_TEXCOORD3_4F = 0x1620,
    M_FOG_COORD = 0x1698,
    M_VERTEX_ARRAY_OFFSET = 0x1720, M_VERTEX_ARRAY_FORMAT = 0x1760, M_BEGIN_END = 0x17FC,
    M_ARRAY_ELEMENT16 = 0x1800, M_ARRAY_ELEMENT32 = 0x1808, M_DRAW_ARRAYS = 0x1810, M_INLINE_ARRAY = 0x1818,
    M_VERTEX_DATA2F = 0x1880, M_VERTEX_DATA2S = 0x1900, M_VERTEX_DATA4UB = 0x1940, M_VERTEX_DATA4S = 0x1980,
    M_VERTEX_DATA4F = 0x1A00,
    M_TEXTURE = 0x1B00,  // 4 stages x 64 bytes
    M_SEMAPHORE_OFFSET = 0x1D6C, M_SEMAPHORE_RELEASE = 0x1D70, M_ZSTENCIL_CLEAR_VALUE = 0x1D8C,
    M_COLOR_CLEAR_VALUE = 0x1D90, M_CLEAR_SURFACE = 0x1D94, M_CLEAR_RECT_H = 0x1D98, M_CLEAR_RECT_V = 0x1D9C,
    M_SPECULAR_FOG_FACTOR = 0x1E20, M_COMBINER_COLOR_OCW = 0x1E40, M_COMBINER_CONTROL = 0x1E60,
    M_SHADOW_ZSLOPE_THRESHOLD = 0x1E68, M_SHADOW_DEPTH_FUNC = 0x1E6C,
    M_SHADER_STAGE_PROGRAM = 0x1E70, M_TRANSFORM_EXECUTION_MODE = 0x1E94, M_TRANSFORM_PROGRAM_CXT_WRITE_EN = 0x1E98,
    M_TRANSFORM_PROGRAM_LOAD = 0x1E9C, M_TRANSFORM_PROGRAM_START = 0x1EA0, M_TRANSFORM_CONSTANT_LOAD = 0x1EA4,
};

// Primitive codes (SET_BEGIN_END).
enum : unsigned { kPoints = 1, kLines, kLineLoop, kLineStrip, kTriangles, kTriStrip, kTriFan, kQuads, kQuadStrip, kPolygon };

// GL stencil op codes (NV097_SET_STENCIL_OP_V_*, (1)) to NvStencilOp.
std::uint8_t stencil_op(std::uint32_t p) {
    switch (p) {
    case 0x0000: return kStZero;
    case 0x1E01: return kStReplace;
    case 0x1E02: return kStIncrSat;
    case 0x1E03: return kStDecrSat;
    case 0x150A: return kStInvert;
    case 0x8507: return kStIncrWrap;
    case 0x8508: return kStDecrWrap;
    default: return kStKeep;
    }
}

inline float as_f(std::uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
inline void set_comp(Vec4f& v, unsigned i, float f) { (i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w) = f; }
inline float comp(const Vec4f& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w; }

Vec4f ub4(std::uint32_t p) {
    return Vec4f{(p & 0xFF) / 255.0f, ((p >> 8) & 0xFF) / 255.0f, ((p >> 16) & 0xFF) / 255.0f, ((p >> 24) & 0xFF) / 255.0f};
}

Reg reg_of(unsigned code, bool output) {
    switch (code & 15) {
    case 0: return output ? Reg::Discard : Reg::Zero;
    case 1: return Reg::C0;
    case 2: return Reg::C1;
    case 3: return Reg::Fog;
    case 4: return Reg::V0;
    case 5: return Reg::V1;
    case 8: return Reg::T0;
    case 9: return Reg::T1;
    case 10: return Reg::T2;
    case 11: return Reg::T3;
    case 12: return Reg::R0;
    case 13: return Reg::R1;
    case 14: return Reg::V1R0;
    case 15: return Reg::EF;
    default: return output ? Reg::Discard : Reg::Zero;
    }
}

Input input_of(unsigned byte, bool alpha_portion) {
    Input in;
    in.reg = reg_of(byte & 15, false);
    in.map = static_cast<Map>((byte >> 5) & 7);
    const bool alpha = (byte & 0x10) != 0;
    in.chan = alpha ? Chan::Alpha : (alpha_portion ? Chan::Blue : Chan::Rgb);
    return in;
}

OutMap outmap_of(unsigned m, bool* ok) {
    switch (m) {
    case 0: return OutMap::Identity;
    case 1: return OutMap::Bias;
    case 2: return OutMap::Shl1;
    case 3: return OutMap::Shl1Bias;
    case 4: return OutMap::Shl2;
    case 6: return OutMap::Shr1;
    default: *ok = false; return OutMap::Identity;
    }
}

}  // namespace

Vec4 nv_argb(std::uint32_t c) {
    return Vec4{((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, ((c >> 24) & 255) / 255.0};
}

void Kelvin::reset() {
    st_ = KelvinStats{};
    raw_.fill(0);
    raw_set_.fill(0);
    vps_ = VpStats{};
    unimpl_.clear();
    features_.clear();
    unknown_tex_fmt_.fill(0);
    dma_a_ = dma_b_ = dma_color_ = dma_zeta_ = dma_vtx_a_ = dma_vtx_b_ = 0;
    clip_h_ = clip_v_ = surf_format_ = surf_pitch_ = color_offset_ = zeta_offset_ = 0;
    clear_color_ = clear_zs_ = clear_rect_h_ = clear_rect_v_ = 0;
    blend_ = NvBlend{};
    color_mask_ = 0x01010101;
    fog_color_ = 0;
    color_icw_ = color_ocw_ = alpha_icw_ = alpha_ocw_ = factor0_ = factor1_ = {};
    final_cw0_ = final_cw1_ = 0;
    spec_fog_factor_[0] = spec_fog_factor_[1] = 0;
    combiner_ctl_ = 1;
    comb_dirty_ = true;
    stage_program_ = 0;
    other_stage_input_ = 0;
    tex_ = {};
    lighting_ = false;
    specular_ = false;
    mv_ = inv_mv_ = tex_mat_ = {};
    tex_mat_enable_ = {};
    texgen_mode_ = {};
    tex_plane_ = {};
    fog_enable_ = normalization_ = flat_shade_ = false;
    fog_mode_ = 0x2601;
    fog_gen_ = light_control_ = skin_mode_ = 0;
    fog_params_ = {};
    lights_ = {};
    light_mask_ = color_material_ = texgen_view_ = 0;
    two_side_ = false;
    material_emission_ = scene_ambient_ = {};
    material_alpha_ = 0;
    eye_position_ = {};
    specular_params_ = {0.0f, -0.494592f, 1.494592f, 0, 0, 0, 0};
    back_material_emission_ = back_scene_ambient_ = {};
    back_material_alpha_ = 0;
    specular_params_back_ = {0.0f, -0.494592f, 1.494592f};
    fog_plane_ = Vec4f{};
    zs_ = NvDepthStencil{};
    raster_ = NvRaster{};
    alpha_ = NvAlphaTest{};
    zts_.clear();
    shadow_func_ = 0;
    poly_fill_ = false;
    poly_scale_ = poly_bias_ = 0.0f;
    {
        const char* e = std::getenv("NGB_PGRAPH_SHADOW_LOG");
        shadow_log_ = e && e[0] == '1' ? 24 : 0;
    }
    control0_ = 0;
    window_clip_type_ = 0;
    window_clip_h_ = window_clip_v_ = {};
    clear_tex_cache();
    rts_.clear();
    attr_ = {};
    program_ = {};
    consts_ = {};
    vp_prog_dirty_ = vp_const_dirty_ = true;
    ff_dirty_ = kFfAll;
    prog_load_ = const_load_ = prog_start_ = exec_mode_ = 0;
    clip_min_ = 0;
    clip_max_ = 16777215.0f;
    prim_ = 0;
    inline_array_.clear();
    elements_.clear();
    ranges_.clear();
    range_vertices_ = 0;
    immediate_.clear();
}

void Kelvin::unhandled(std::uint32_t key) {
    ++st_.unimplemented;
    if (++unimpl_[key] == 1 && log_) {
        char b[96];
        std::snprintf(b, sizeof b, "[pgraph] unimplemented method class=%02x method=%04x (first use)", key >> 16, key & 0xFFFF);
        log_(b);
    }
}

void Kelvin::feature(const char* what) {
    ++st_.unsupported_features;
    if (++features_[what] == 1 && log_) log_(std::string("[pgraph] unsupported feature: ") + what + " (first use)");  // `what` is a literal
}

NvSurface Kelvin::surface() const {
    NvSurface s;
    s.color_offset = color_offset_;
    s.w = static_cast<int>(clip_h_ >> 16);
    s.h = static_cast<int>(clip_v_ >> 16);
    if (s.w <= 0) s.w = 640;
    if (s.h <= 0) s.h = 480;
    s.color_format = surf_format_ & 0xF;
    s.zeta_format = (surf_format_ >> 4) & 0xF;
    s.zeta_offset = zeta_offset_;
    return s;
}

namespace {

// ADR 0041: table-driven Kelvin dispatch. classify_kelvin() is the order of the range checks Kelvin::method() used to
// run per method (the first range that contains the method wins); the table holds its result for every method.
enum class KOp : std::uint8_t {
    AlphaIcw, Factor0, Factor1, AlphaOcw, ColorIcw, ColorOcw, SpecFog, WinClipH, WinClipV, TexgenS, TexgenPlane,
    ModelView, InvModelView, TexMatrix, TexMatrixEnable, Light, FogParams, FogPlane, Composite, ViewportOffset,
    ViewportScale, Program, Constant, ArrayOffset, ArrayFormat, Texture, Data4F, Data2F, Data4UB, Data2S, Data4S, Named,
    Switch,
};

// Immediate named attributes, in the order the chain tried them.
struct NamedAttr { std::uint32_t base; unsigned n; unsigned slot; bool finishes; };
constexpr NamedAttr kNamedAttrs[] = {
    {M_VERTEX3F, 3, kAttrPosition, true},  {M_VERTEX4F, 4, kAttrPosition, true},  {M_NORMAL3F, 3, kAttrNormal, false},
    {M_DIFFUSE4F, 4, kAttrDiffuse, false}, {M_DIFFUSE3F, 3, kAttrDiffuse, false}, {M_SPECULAR4F, 4, kAttrSpecular, false},
    {M_SPECULAR3F, 3, kAttrSpecular, false}, {M_TEXCOORD0_2F, 2, kAttrTex0, false}, {M_TEXCOORD0_4F, 4, kAttrTex0, false},
    {M_TEXCOORD1_2F, 2, kAttrTex1, false}, {M_TEXCOORD1_4F, 4, kAttrTex1, false}, {M_TEXCOORD2_2F, 2, kAttrTex2, false},
    {M_TEXCOORD2_4F, 4, kAttrTex2, false}, {M_TEXCOORD3_2F, 2, kAttrTex3, false}, {M_TEXCOORD3_4F, 4, kAttrTex3, false},
    {M_FOG_COORD, 1, kAttrFog, false},
};
constexpr int kNamedCount = static_cast<int>(sizeof kNamedAttrs / sizeof kNamedAttrs[0]);

int named_index(std::uint32_t m) {
    for (int i = 0; i < kNamedCount; ++i)
        if (m >= kNamedAttrs[i].base && m < kNamedAttrs[i].base + 4 * kNamedAttrs[i].n) return i;
    return -1;
}

// A superset of what Kelvin::light_method() accepts; a method it declines continues with classify_kelvin(m, true).
bool light_range(std::uint32_t m) {
    auto in = [&](std::uint32_t base, std::uint32_t n) { return m >= base && m < base + 4 * n; };
    return m == 0x0298 || in(0x03A8, 3) || m == 0x03B4 || m == 0x09CC || in(0x09E0, 7) || in(0x0A10, 3) ||
           in(0x0A50, 4) || m == 0x17C4 || in(0x17A0, 3) || m == 0x17AC || in(0x17B0, 3) || in(0x1E28, 3) ||
           (m >= 0x0C00 && m < 0x0E00) || (m >= 0x1000 && m < 0x1400);
}

KOp classify_kelvin(std::uint32_t m, bool after_light) {
    auto in = [&](std::uint32_t base, std::uint32_t bytes) { return m >= base && m < base + bytes; };
    if (!after_light) {
        if (in(M_COMBINER_ALPHA_ICW, 32)) return KOp::AlphaIcw;
        if (in(M_COMBINER_FACTOR0, 32)) return KOp::Factor0;
        if (in(M_COMBINER_FACTOR1, 32)) return KOp::Factor1;
        if (in(M_COMBINER_ALPHA_OCW, 32)) return KOp::AlphaOcw;
        if (in(M_COMBINER_COLOR_ICW, 32)) return KOp::ColorIcw;
        if (in(M_COMBINER_COLOR_OCW, 32)) return KOp::ColorOcw;
        if (in(M_SPECULAR_FOG_FACTOR, 8)) return KOp::SpecFog;
        if (in(M_WINDOW_CLIP_H, 32)) return KOp::WinClipH;
        if (in(M_WINDOW_CLIP_V, 32)) return KOp::WinClipV;
        if (in(M_TEXGEN_S, 64)) return KOp::TexgenS;
        if (in(M_TEXGEN_PLANE, 256)) return KOp::TexgenPlane;
        if (in(M_MODEL_VIEW_MATRIX, 256)) return KOp::ModelView;
        if (in(M_INVERSE_MODEL_VIEW_MATRIX, 256)) return KOp::InvModelView;
        if (in(M_TEXTURE_MATRIX, 256)) return KOp::TexMatrix;
        if (in(M_TEXTURE_MATRIX_ENABLE, 16)) return KOp::TexMatrixEnable;
        if (light_range(m)) return KOp::Light;
    }
    if (in(M_FOG_PARAMS, 12)) return KOp::FogParams;
    if (in(M_FOG_PLANE, 16)) return KOp::FogPlane;
    if (in(M_COMPOSITE_MATRIX, 64)) return KOp::Composite;
    if (in(M_VIEWPORT_OFFSET, 16)) return KOp::ViewportOffset;
    if (in(M_VIEWPORT_SCALE, 16)) return KOp::ViewportScale;
    if (in(M_TRANSFORM_PROGRAM, 128)) return KOp::Program;
    if (in(M_TRANSFORM_CONSTANT, 128)) return KOp::Constant;
    if (in(M_VERTEX_ARRAY_OFFSET, 64)) return KOp::ArrayOffset;
    if (in(M_VERTEX_ARRAY_FORMAT, 64)) return KOp::ArrayFormat;
    if (in(M_TEXTURE, 256)) return KOp::Texture;
    if (in(M_VERTEX_DATA4F, 256)) return KOp::Data4F;
    if (in(M_VERTEX_DATA2F, 128)) return KOp::Data2F;
    if (in(M_VERTEX_DATA4UB, 64)) return KOp::Data4UB;
    if (in(M_VERTEX_DATA2S, 64)) return KOp::Data2S;
    if (in(M_VERTEX_DATA4S, 128)) return KOp::Data4S;
    if (named_index(m) >= 0) return KOp::Named;
    return KOp::Switch;
}

const std::array<KOp, 2048>& kelvin_op_table() {
    static const std::array<KOp, 2048> t = [] {
        std::array<KOp, 2048> a{};
        for (std::uint32_t i = 0; i < 2048; ++i) a[i] = classify_kelvin(i * 4, false);
        return a;
    }();
    return t;
}

// NGB_PGRAPH_KELVIN_TABLE=0: classify every method with the range checks (the order before ADR 0041), for A/Bs.
bool table_dispatch() {
    static const bool on = [] { const char* e = std::getenv("NGB_PGRAPH_KELVIN_TABLE"); return !(e && e[0] == '0'); }();
    return on;
}

}  // namespace

void Kelvin::method(std::uint32_t grclass, std::uint32_t m, std::uint32_t p) {
    ++st_.methods;
    if (grclass != 0x97) {
        if (m != M_SET_OBJECT) unhandled((grclass & 0xFF) << 16 | m);
        return;
    }
    ++st_.kelvin_methods;
    if (m < 0x2000) {   // frame capture (capture_state): the last value of each method
        raw_[m >> 2] = p;
        raw_set_[m >> 2] = 1;
    }
    // Table-driven dispatch (ADR 0041): one lookup replaces the chain of range checks below, which is kept as
    // classify_kelvin() (the same order, so the same branch wins) and used when NGB_PGRAPH_KELVIN_TABLE=0.
    KOp op = (table_dispatch() && m < 0x2000 && (m & 3) == 0) ? kelvin_op_table()[m >> 2] : classify_kelvin(m, false);
    for (;;) {
        switch (op) {
        case KOp::AlphaIcw: alpha_icw_[(m - M_COMBINER_ALPHA_ICW) / 4] = p; comb_dirty_ = true; return;
        case KOp::Factor0: factor0_[(m - M_COMBINER_FACTOR0) / 4] = p; comb_dirty_ = true; return;
        case KOp::Factor1: factor1_[(m - M_COMBINER_FACTOR1) / 4] = p; comb_dirty_ = true; return;
        case KOp::AlphaOcw: alpha_ocw_[(m - M_COMBINER_ALPHA_OCW) / 4] = p; comb_dirty_ = true; return;
        case KOp::ColorIcw: color_icw_[(m - M_COMBINER_COLOR_ICW) / 4] = p; comb_dirty_ = true; return;
        case KOp::ColorOcw: color_ocw_[(m - M_COMBINER_COLOR_OCW) / 4] = p; comb_dirty_ = true; return;
        case KOp::SpecFog: spec_fog_factor_[(m - M_SPECULAR_FOG_FACTOR) / 4] = p; comb_dirty_ = true; return;
        // Window clip rectangles: a write to slot i fills slots i..7 (pgraph.c, (1)).
        case KOp::WinClipH:
            for (unsigned i = (m - M_WINDOW_CLIP_H) / 4; i < 8; ++i) window_clip_h_[i] = p;
            return;
        case KOp::WinClipV:
            for (unsigned i = (m - M_WINDOW_CLIP_V) / 4; i < 8; ++i) window_clip_v_[i] = p;
            return;
        case KOp::TexgenS: {
            const unsigned i = (m - M_TEXGEN_S) / 4;
            texgen_mode_[i / 4][i % 4] = p;
            ff_dirty_ |= kFfTexgen | kFfMisc;
            return;
        }
        case KOp::TexgenPlane: {
            const unsigned i = (m - M_TEXGEN_PLANE) / 4;  // stage * 16 + component * 4 + element
            set_comp(tex_plane_[i / 16][(i / 4) % 4], i % 4, as_f(p));
            ff_dirty_ |= kFfTexgen;
            return;
        }
        case KOp::ModelView: {
            const unsigned i = (m - M_MODEL_VIEW_MATRIX) / 4;
            mv_[i / 16][i % 16] = as_f(p);
            ff_dirty_ |= kFfMv;
            return;
        }
        case KOp::InvModelView: {
            const unsigned i = (m - M_INVERSE_MODEL_VIEW_MATRIX) / 4;
            inv_mv_[i / 16][i % 16] = as_f(p);
            ff_dirty_ |= kFfInvMv;
            return;
        }
        case KOp::TexMatrix: {
            const unsigned i = (m - M_TEXTURE_MATRIX) / 4;
            tex_mat_[i / 16][i % 16] = as_f(p);
            ff_dirty_ |= kFfTexMat;
            return;
        }
        case KOp::TexMatrixEnable: tex_mat_enable_[(m - M_TEXTURE_MATRIX_ENABLE) / 4] = p != 0; ff_dirty_ |= kFfMisc; return;
        case KOp::Light:
            // light_method() may decline a method inside its ranges: the chain then continues after it.
            if (light_method(m, p)) { ff_dirty_ |= kFfLights | kFfMisc; return; }
            op = classify_kelvin(m, true);
            continue;
        case KOp::FogParams: fog_params_[(m - M_FOG_PARAMS) / 4] = as_f(p); ff_dirty_ |= kFfMisc; return;
        case KOp::FogPlane: set_comp(fog_plane_, (m - M_FOG_PLANE) / 4, as_f(p)); ff_dirty_ |= kFfMisc; return;
        case KOp::Composite: {
            const unsigned s = (m - M_COMPOSITE_MATRIX) / 4;
            set_comp(consts_[s / 4], s % 4, as_f(p));
            vp_const_dirty_ = true;
            ff_const_written(s / 4);
            return;
        }
        case KOp::ViewportOffset:
            set_comp(consts_[59], (m - M_VIEWPORT_OFFSET) / 4, as_f(p));
            vp_const_dirty_ = true;
            ff_dirty_ |= kFfMisc;
            return;
        case KOp::ViewportScale: set_comp(consts_[58], (m - M_VIEWPORT_SCALE) / 4, as_f(p)); vp_const_dirty_ = true; return;
        case KOp::Program: {
            const unsigned s = (m - M_TRANSFORM_PROGRAM) / 4;
            if (prog_load_ < kVpMaxInstructions) {
                program_[prog_load_][s % 4] = p;
                vp_prog_dirty_ = true;
            }
            if (s % 4 == 3) ++prog_load_;
            return;
        }
        case KOp::Constant: {
            const unsigned s = (m - M_TRANSFORM_CONSTANT) / 4;
            if (const_load_ < kVpConstants) {
                set_comp(consts_[const_load_], s % 4, as_f(p));
                vp_const_dirty_ = true;
                ff_const_written(const_load_);
            }
            if (s % 4 == 3) ++const_load_;
            return;
        }
        case KOp::ArrayOffset: {
            Attr& a = attr_[(m - M_VERTEX_ARRAY_OFFSET) / 4];
            a.dma_b = (p & 0x80000000u) != 0;
            a.offset = p & 0x7FFFFFFFu;
            return;
        }
        case KOp::ArrayFormat: {
            Attr& a = attr_[(m - M_VERTEX_ARRAY_FORMAT) / 4];
            a.type = p & 0xF;
            a.count = (p >> 4) & 0xF;
            a.stride = p >> 8;
            return;
        }
        case KOp::Texture: {
            Tex& t = tex_[(m - M_TEXTURE) / 64];
            switch ((m - M_TEXTURE) % 64) {
            case 0x00: t.offset = p; return;
            case 0x04: t.format = p; return;
            case 0x08: t.address = p; return;
            case 0x0C: t.control0 = p; return;
            case 0x10: t.control1 = p; return;
            case 0x14: t.filter = p; return;
            case 0x1C: t.rect = p; return;
            case 0x20: t.palette = p; return;
            case 0x24: t.border = p; return;
            case 0x28: case 0x2C: case 0x30: case 0x34: {
                // Method order m00, m01, m11, m10 ((U): the title writes (0.2, 0, 0.2, 0), a diagonal scale); kept as
                // m00 m01 m10 m11.
                static const int slot[4] = {0, 1, 3, 2};
                t.bump_mat[slot[((m - M_TEXTURE) % 64 - 0x28) / 4]] = as_f(p);
                return;
            }
            case 0x38: t.bump_scale = as_f(p); return;
            case 0x3C: t.bump_offset = as_f(p); return;
            default: unhandled(0x970000u | m); return;
            }
        }
        // Immediate vertex data: slot 0 (position) completes a vertex (pgraph.c, (1)).
        case KOp::Data4F: {
            ff_dirty_ |= kFfAttr;
            const unsigned s = (m - M_VERTEX_DATA4F) / 4, slot = s / 4;
            set_comp(attr_[slot & 15].inline_value, s % 4, as_f(p));
            if (slot == 0 && s % 4 == 3) finish_immediate_vertex();
            return;
        }
        case KOp::Data2F: {
            ff_dirty_ |= kFfAttr;
            const unsigned s = (m - M_VERTEX_DATA2F) / 4, slot = s / 2;
            Vec4f& v = attr_[slot & 15].inline_value;
            set_comp(v, s % 2, as_f(p));
            v.z = 0;
            v.w = 1;
            if (slot == 0 && s % 2 == 1) finish_immediate_vertex();
            return;
        }
        case KOp::Data4UB: {
            ff_dirty_ |= kFfAttr;
            const unsigned slot = (m - M_VERTEX_DATA4UB) / 4;
            attr_[slot & 15].inline_value = ub4(p);
            if (slot == 0) finish_immediate_vertex();
            return;
        }
        case KOp::Data2S: {
            ff_dirty_ |= kFfAttr;
            const unsigned slot = (m - M_VERTEX_DATA2S) / 4;
            attr_[slot & 15].inline_value = Vec4f{float(std::int16_t(p & 0xFFFF)), float(std::int16_t(p >> 16)), 0, 1};
            if (slot == 0) finish_immediate_vertex();
            return;
        }
        case KOp::Data4S: {
            ff_dirty_ |= kFfAttr;
            const unsigned s = (m - M_VERTEX_DATA4S) / 4, slot = s / 2;
            Vec4f& v = attr_[slot & 15].inline_value;
            set_comp(v, (s % 2) * 2, float(std::int16_t(p & 0xFFFF)));
            set_comp(v, (s % 2) * 2 + 1, float(std::int16_t(p >> 16)));
            if (slot == 0 && s % 2 == 1) finish_immediate_vertex();
            return;
        }
        case KOp::Named: {
            ff_dirty_ |= kFfAttr;
            const NamedAttr& na = kNamedAttrs[named_index(m)];
            const unsigned c = (m - na.base) / 4;
            Vec4f& v = attr_[na.slot].inline_value;
            if (c == 0 && na.n < 4) v = Vec4f{0, 0, 0, 1};
            set_comp(v, c, as_f(p));
            if (na.finishes && c == na.n - 1) finish_immediate_vertex();
            return;
        }
        case KOp::Switch: break;
        }
        break;
    }

    switch (m) {
    // Synchronisation and objects: acted on by the NV2A model itself.
    case M_SET_OBJECT: case M_NOP: case M_WAIT_FOR_IDLE: case M_FLIP_READ: case M_FLIP_WRITE: case M_FLIP_MODULO:
    case M_FLIP_STALL: case M_DMA_NOTIFIES: case M_DMA_STATE: case M_DMA_SEMAPHORE: case M_DMA_REPORT:
    case M_SEMAPHORE_OFFSET: case M_SEMAPHORE_RELEASE: case M_TRANSFORM_PROGRAM_CXT_WRITE_EN:
        return;
    case M_FLIP_INCREMENT_WRITE:
        ++st_.flips;
        if (present_ && !state_only_) present_(surface());
        return;
    case M_DMA_A: dma_a_ = p; return;
    case M_DMA_B: dma_b_ = p; return;
    case M_DMA_COLOR: dma_color_ = p; return;
    case M_DMA_ZETA: dma_zeta_ = p; return;
    case M_DMA_VERTEX_A: dma_vtx_a_ = p; return;
    case M_DMA_VERTEX_B: dma_vtx_b_ = p; return;
    case M_SURFACE_CLIP_H: clip_h_ = p; ff_dirty_ |= kFfMisc; return;
    case M_SURFACE_CLIP_V: clip_v_ = p; ff_dirty_ |= kFfMisc; return;
    case M_SURFACE_FORMAT: surf_format_ = p; return;
    case M_SURFACE_PITCH: surf_pitch_ = p; return;
    case M_SURFACE_COLOR_OFFSET: color_offset_ = p; return;
    case M_SURFACE_ZETA_OFFSET: zeta_offset_ = p; return;
    case M_COMBINER_SPECULAR_FOG_CW0: final_cw0_ = p; comb_dirty_ = true; return;
    case M_COMBINER_SPECULAR_FOG_CW1: final_cw1_ = p; comb_dirty_ = true; return;
    case M_COMBINER_CONTROL: combiner_ctl_ = p; comb_dirty_ = true; return;
    case M_SHADER_STAGE_PROGRAM: stage_program_ = p; return;
    case 0x1E78: other_stage_input_ = p; return;   // SET_SHADER_OTHER_STAGE_INPUT
    case M_FOG_COLOR: fog_color_ = p; return;
    case M_BLEND_ENABLE: blend_.enable = p != 0; return;
    case M_BLEND_SFACTOR: blend_.sfactor = p; return;
    case M_BLEND_DFACTOR: blend_.dfactor = p; return;
    case M_BLEND_COLOR: blend_.color = p; return;
    case M_BLEND_EQUATION: blend_.equation = p; return;
    case M_COLOR_MASK: color_mask_ = p; return;
    case M_LIGHTING_ENABLE: lighting_ = p != 0; ff_dirty_ |= kFfMisc; return;
    case M_CONTROL0: control0_ = p; return;
    case M_FOG_ENABLE: fog_enable_ = p != 0; ff_dirty_ |= kFfMisc; return;
    case M_FOG_MODE: fog_mode_ = p; ff_dirty_ |= kFfMisc; return;
    case M_FOG_GEN_MODE: fog_gen_ = p; ff_dirty_ |= kFfMisc; return;
    case M_NORMALIZATION_ENABLE: normalization_ = p != 0; ff_dirty_ |= kFfMisc; return;
    case M_LIGHT_CONTROL: light_control_ = p; ff_dirty_ |= kFfMisc; return;
    case M_SKIN_MODE: skin_mode_ = p; ff_dirty_ |= kFfMisc; return;
    case M_SHADE_MODE: flat_shade_ = p == 0x1D00; return;
    // Accepted without a visible effect in this renderer (1x, no points or lines drawn, no dithering of an 8-bit
    // target); smoothing hints are anti-aliasing requests the NV2A honours only with AA surfaces (U).
    case M_DITHER_ENABLE: case M_POINT_PARAMS_ENABLE: case M_POINT_SMOOTH_ENABLE: case M_LINE_SMOOTH_ENABLE:
    case M_POLY_SMOOTH_ENABLE: case M_LINE_WIDTH: case M_POINT_SIZE: case M_POLY_OFFSET_POINT_ENABLE:
    case M_POLY_OFFSET_LINE_ENABLE: case M_PROVOKING_VERTEX: case M_ZMIN_MAX_CONTROL:
        return;
    case M_POLY_OFFSET_SCALE: poly_scale_ = as_f(p); return;
    case M_POLY_OFFSET_BIAS: poly_bias_ = as_f(p); return;
    // SET_SHADOW_DEPTH_FUNC: NEVER..ALWAYS in the low 3 bits (GL-style 0x200 codes or 0-7). The z-slope threshold
    // (0x1E68) tunes the hardware's own shadow bias; it is accepted without an effect here (U).
    case M_SHADOW_DEPTH_FUNC: shadow_func_ = static_cast<std::uint8_t>(p & 7); return;
    case M_SHADOW_ZSLOPE_THRESHOLD: return;
    case M_LIGHT_ENABLE_MASK: light_mask_ = p; ff_dirty_ |= kFfMisc; return;
    case M_POLY_OFFSET_FILL_ENABLE:
        poly_fill_ = p != 0;
        if (p && effective_shadow_policy() != ShadowPolicy::Map) feature("polygon offset (depth bias)");
        return;
    case M_FRONT_POLYGON_MODE: case M_BACK_POLYGON_MODE: if (p != 0x1B02) feature("point or line polygon mode"); return;
    case M_LOGIC_OP_ENABLE: if (p) feature("logic op"); return;
    case M_ANTI_ALIASING_CONTROL: if (p & 1) feature("multisample anti-aliasing"); return;
    case M_WINDOW_CLIP_TYPE: window_clip_type_ = p & 1; return;
    case M_ALPHA_TEST_ENABLE: alpha_.enable = p != 0; return;
    case M_ALPHA_FUNC: alpha_.func = static_cast<std::uint8_t>(p & 7); return;
    case M_ALPHA_REF: alpha_.ref = static_cast<std::uint8_t>(p & 0xFF); return;
    case M_CULL_FACE_ENABLE: raster_.cull = p != 0; return;
    case M_CULL_FACE:
        raster_.cull_front = p == 0x404 || p == 0x408;
        raster_.cull_back = p == 0x405 || p == 0x408;
        return;
    case M_FRONT_FACE: if (p == 0x900 || p == 0x901) raster_.front_ccw = p == 0x901; return;
    case M_DEPTH_TEST_ENABLE: zs_.depth_test = p != 0; return;
    case M_DEPTH_FUNC: zs_.depth_func = static_cast<std::uint8_t>(p & 7); return;
    case M_DEPTH_MASK: zs_.depth_write = p != 0; return;
    case M_STENCIL_TEST_ENABLE: zs_.stencil_test = p != 0; return;
    case M_STENCIL_MASK: zs_.stencil_write_mask = static_cast<std::uint8_t>(p); return;
    case M_STENCIL_FUNC: zs_.stencil_func = static_cast<std::uint8_t>(p & 7); return;
    case M_STENCIL_FUNC_REF: zs_.stencil_ref = static_cast<std::uint8_t>(p); return;
    case M_STENCIL_FUNC_MASK: zs_.stencil_read_mask = static_cast<std::uint8_t>(p); return;
    case M_STENCIL_OP_FAIL: zs_.op_fail = stencil_op(p); return;
    case M_STENCIL_OP_ZFAIL: zs_.op_zfail = stencil_op(p); return;
    case M_STENCIL_OP_ZPASS: zs_.op_zpass = stencil_op(p); return;
    case M_SPECULAR_ENABLE: specular_ = p != 0; ff_dirty_ |= kFfMisc; return;
    case M_CLIP_MIN: clip_min_ = as_f(p); return;
    case M_CLIP_MAX: clip_max_ = as_f(p); ff_dirty_ |= kFfMisc; return;
    case M_TRANSFORM_EXECUTION_MODE: exec_mode_ = p & 3; return;
    case M_TRANSFORM_PROGRAM_LOAD: prog_load_ = p; return;
    case M_TRANSFORM_PROGRAM_START: prog_start_ = p; return;
    case M_TRANSFORM_CONSTANT_LOAD: const_load_ = p; return;
    case M_DIFFUSE4UB: attr_[kAttrDiffuse].inline_value = ub4(p); ff_dirty_ |= kFfAttr; return;
    case M_SPECULAR4UB: attr_[kAttrSpecular].inline_value = ub4(p); ff_dirty_ |= kFfAttr; return;
    case M_ZSTENCIL_CLEAR_VALUE: clear_zs_ = p; return;
    case M_COLOR_CLEAR_VALUE: clear_color_ = p; return;
    case M_CLEAR_RECT_H: clear_rect_h_ = p; return;
    case M_CLEAR_RECT_V: clear_rect_v_ = p; return;
    case M_CLEAR_SURFACE: if (!state_only_) clear_surface(p); return;
    case M_BEGIN_END:
        if (p == 0) {
            if (prim_ != 0 && !state_only_) draw_end();
            prim_ = 0;
        } else {
            prim_ = p;
        }
        inline_array_.clear();
        elements_.clear();
        ranges_.clear();
        range_vertices_ = 0;
        immediate_.clear();
        return;
    // Batches are guest-controlled: each list is capped at kMaxBatch entries (vertices or words) per BEGIN/END.
    case M_ARRAY_ELEMENT16:
        if (batch_room(elements_.size() + 2)) {
            elements_.push_back(p & 0xFFFF);
            elements_.push_back(p >> 16);
        }
        return;
    case M_ARRAY_ELEMENT32: if (batch_room(elements_.size() + 1)) elements_.push_back(p); return;
    case M_DRAW_ARRAYS:
        if (batch_room(range_vertices_ + (p >> 24) + 1)) {
            ranges_.emplace_back(p & 0x00FFFFFF, (p >> 24) + 1);
            range_vertices_ += (p >> 24) + 1;
        }
        return;
    case M_INLINE_ARRAY: if (batch_room(inline_array_.size() + 1)) inline_array_.push_back(p); return;
    default: unhandled(0x970000u | m); return;
    }
}

std::size_t Kelvin::method_span(const std::uint32_t* it, std::size_t n) {
    constexpr std::size_t kW = 3;   // words per item: method, param, class
    if (n < 2 || it[2] != 0x97) return 0;
    const std::uint32_t m0 = it[0];
    if (m0 == M_ARRAY_ELEMENT16 || m0 == M_ARRAY_ELEMENT32 || m0 == M_INLINE_ARRAY) {
        std::size_t k = 1;
        while (k < n && it[k * kW] == m0 && it[k * kW + 2] == 0x97) ++k;
        if (k < 2) return 0;
        std::vector<std::uint32_t>& v = m0 == M_INLINE_ARRAY ? inline_array_ : elements_;
        const std::size_t per = m0 == M_ARRAY_ELEMENT16 ? 2 : 1;
        if (v.size() + per * k > kMaxBatch) return 0;
        const std::size_t at = v.size();
        v.resize(at + per * k);
        std::uint32_t* o = v.data() + at;
        if (per == 2) {
            for (std::size_t i = 0; i < k; ++i) {
                const std::uint32_t w = it[i * kW + 1];
                o[2 * i] = w & 0xFFFF;
                o[2 * i + 1] = w >> 16;
            }
        } else {
            for (std::size_t i = 0; i < k; ++i) o[i] = it[i * kW + 1];
        }
        st_.methods += k;
        st_.kelvin_methods += k;
        return k;
    }
    // Transform program (0x0B00-0x0B7F) and constants (0x0B80-0x0BFF): the same stores as KOp::Program / KOp::Constant.
    auto in_window = [](std::uint32_t m, std::uint32_t base) { return m >= base && m < base + 128 && (m & 3) == 0; };
    const std::uint32_t base = in_window(m0, M_TRANSFORM_PROGRAM)    ? static_cast<std::uint32_t>(M_TRANSFORM_PROGRAM)
                             : in_window(m0, M_TRANSFORM_CONSTANT) ? static_cast<std::uint32_t>(M_TRANSFORM_CONSTANT)
                                                                   : 0u;
    if (!base || !table_dispatch()) return 0;
    std::size_t k = 0;
    for (; k < n && it[k * kW + 2] == 0x97 && in_window(it[k * kW], base); ++k) {
        const unsigned s = (it[k * kW] - base) / 4;
        const std::uint32_t p = it[k * kW + 1];
        if (base == M_TRANSFORM_PROGRAM) {
            if (prog_load_ < kVpMaxInstructions) {
                program_[prog_load_][s % 4] = p;
                vp_prog_dirty_ = true;
            }
            if (s % 4 == 3) ++prog_load_;
        } else {
            if (const_load_ < kVpConstants) {
                set_comp(consts_[const_load_], s % 4, as_f(p));
                vp_const_dirty_ = true;
                ff_const_written(const_load_);
            }
            if (s % 4 == 3) ++const_load_;
        }
    }
    st_.methods += k;
    st_.kelvin_methods += k;
    return k;
}

bool Kelvin::batch_room(std::size_t after) {
    if (after <= kMaxBatch) return true;
    feature("draw batch over 1 Mi entries (truncated)");
    return false;
}

void Kelvin::clear_surface(std::uint32_t p) {
    ++st_.clears;
    const NvSurface s = surface();
    if (p & 0xF0) note_render_target();
    if (p & 0x03) note_zeta(false);
    // Clear rect: x/y min in bits 0-15, inclusive max in bits 16-31 (pgraph.c, (1)).
    IRect r{static_cast<int>(clear_rect_h_ & 0xFFFF), static_cast<int>(clear_rect_v_ & 0xFFFF),
            static_cast<int>(clear_rect_h_ >> 16) + 1, static_cast<int>(clear_rect_v_ >> 16) + 1};
    if (clear_rect_h_ == 0 && clear_rect_v_ == 0) r = IRect{0, 0, s.w, s.h};
    if ((p & 0x03) && s.has_zeta()) {
        // Zeta clear value: Z16 in bits 0-15; Z24S8 depth in bits 8-31, stencil in 0-7 (pgraph.c, (1)).
        const bool zfloat = (control0_ & (1u << 12)) != 0;
        float d;
        std::uint8_t sv = 0;
        if (s.zeta_format == 1) {
            const std::uint32_t z = clear_zs_ & 0xFFFF;
            d = z / 65535.0f;
            if (zfloat && z != 0xFFFF) feature("float depth clear value other than max");
            if (zfloat) d = z == 0xFFFF ? 1.0f : d;
        } else {
            const std::uint32_t z = clear_zs_ >> 8;
            d = z / 16777215.0f;
            sv = static_cast<std::uint8_t>(clear_zs_ & 0xFF);
            if (zfloat && z != 0xFFFFFF) feature("float depth clear value other than max");
        }
        r_->clear_zs(s, r, (p & 1) != 0, d, (p & 2) != 0, sv);
    }
    const unsigned mask = (p >> 4) & 0xF;
    if (!mask) return;
    Vec4 c;
    const std::uint32_t v = clear_color_;
    switch (s.color_format) {
    case 0x01: case 0x02: c = Vec4{((v >> 10) & 31) / 31.0, ((v >> 5) & 31) / 31.0, (v & 31) / 31.0, 1}; break;
    case 0x03: c = Vec4{((v >> 11) & 31) / 31.0, ((v >> 5) & 63) / 63.0, (v & 31) / 31.0, 1}; break;
    default: c = nv_argb(v); break;
    }
    r_->clear(s, r, c, mask);
}

const CombinerConfig& Kelvin::combiner_config() {
    // NGB_PGRAPH_KELVIN_DIRTY=0 rebuilds at every draw (the behaviour before ADR 0041), generation 0.
    static const bool dirty_bits = [] { const char* e = std::getenv("NGB_PGRAPH_KELVIN_DIRTY"); return !(e && e[0] == '0'); }();
    if (!dirty_bits || comb_dirty_) {
        comb_cache_ = build_combiner(&comb_ok_);
        comb_dirty_ = false;
        // Unique across Kelvin instances: one renderer may serve several (tests, an R-06 fallback).
        static std::atomic<std::uint64_t> next_gen{0};
        comb_gen_ = dirty_bits ? next_gen.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    }
    if (!comb_ok_) feature("combiner output mapping or stage count out of range");
    return comb_cache_;
}

CombinerConfig Kelvin::build_combiner(bool* ok_out) {
    CombinerConfig cfg;
    bool ok = true;
    int n = static_cast<int>(combiner_ctl_ & 0xFF);
    if (n < 1) n = 1;
    if (n > kMaxCombinerStages) { n = kMaxCombinerStages; ok = false; }
    cfg.num_stages = n;
    cfg.mux_msb = (combiner_ctl_ & 0x100) != 0;
    const bool unique_c0 = (combiner_ctl_ & 0x1000) != 0, unique_c1 = (combiner_ctl_ & 0x10000) != 0;
    for (int i = 0; i < n; ++i) {
        Stage& st = cfg.stages[static_cast<std::size_t>(i)];
        auto inputs = [](std::uint32_t w, Portion* pt, bool alpha) {
            pt->a = input_of((w >> 24) & 0xFF, alpha);
            pt->b = input_of((w >> 16) & 0xFF, alpha);
            pt->c = input_of((w >> 8) & 0xFF, alpha);
            pt->d = input_of(w & 0xFF, alpha);
        };
        auto output = [&ok](std::uint32_t w, Portion* pt, bool alpha) {
            pt->out.cd = reg_of(w & 15, true);
            pt->out.ab = reg_of((w >> 4) & 15, true);
            pt->out.sum = reg_of((w >> 8) & 15, true);
            const std::uint32_t f = w >> 12;
            pt->out.cd_dot = !alpha && (f & 1);
            pt->out.ab_dot = !alpha && (f & 2);
            pt->out.mux = (f & 4) != 0;
            pt->out.map = outmap_of((f >> 3) & 7, &ok);
            pt->out.cd_blue_to_alpha = !alpha && (f & 0x40);
            pt->out.ab_blue_to_alpha = !alpha && (f & 0x80);
        };
        inputs(color_icw_[static_cast<std::size_t>(i)], &st.rgb, false);
        inputs(alpha_icw_[static_cast<std::size_t>(i)], &st.alpha, true);
        output(color_ocw_[static_cast<std::size_t>(i)], &st.rgb, false);
        output(alpha_ocw_[static_cast<std::size_t>(i)], &st.alpha, true);
        st.c0 = nv_argb(factor0_[unique_c0 ? static_cast<std::size_t>(i) : 0]);
        st.c1 = nv_argb(factor1_[unique_c1 ? static_cast<std::size_t>(i) : 0]);
    }
    FinalStage& f = cfg.fin;
    if (final_cw0_ == 0 && final_cw1_ == 0) {
        // Final combiner disabled: the output is r0 (psh.c, (1)).
        f.a = Input{};
        f.b = Input{};
        f.c = Input{};
        f.d = Input{Reg::R0, Map::UnsignedIdentity, Chan::Rgb};
        f.e = Input{};
        f.f = Input{};
        f.g = Input{Reg::R0, Map::UnsignedIdentity, Chan::Alpha};
        f.clamp_sum = true;
    } else {
        f.a = input_of((final_cw0_ >> 24) & 0xFF, false);
        f.b = input_of((final_cw0_ >> 16) & 0xFF, false);
        f.c = input_of((final_cw0_ >> 8) & 0xFF, false);
        f.d = input_of(final_cw0_ & 0xFF, false);
        f.e = input_of((final_cw1_ >> 24) & 0xFF, false);
        f.f = input_of((final_cw1_ >> 16) & 0xFF, false);
        f.g = input_of((final_cw1_ >> 8) & 0xFF, true);
        f.clamp_sum = (final_cw1_ & 0x80) != 0;
        f.inv_v1 = (final_cw1_ & 0x40) != 0;
        f.inv_r0 = (final_cw1_ & 0x20) != 0;
    }
    f.c0 = nv_argb(spec_fog_factor_[0]);
    f.c1 = nv_argb(spec_fog_factor_[1]);
    *ok_out = ok;
    return cfg;
}

namespace {
// Sparse hash of a render target's guest bytes: 32 bytes of every KiB. A CPU upload into that memory (a new texture,
// a video frame) changes far more than that, so it shows (heuristic, (U)). The value is only ever compared with
// another sparse_hash of the same range in this process. rc8: independent lanes (hash64_sparse) instead of one
// hash64_fast per KiB chained through its seed: 1,200 dependent finalisers per 640x480 surface were the cost
// (M1: 10 -> 0.8 us cached, 12 -> 6 us cold), the samples and so the decisions are the same.
std::uint64_t sparse_hash(const std::uint8_t* p, std::size_t len) { return hash64_sparse(p, len); }
// Colour layout of a surface (SET_SURFACE_FORMAT bits 0-3) and of a texture format that reads it: render to texture
// only serves a texture whose texels have the surface's layout (same size is not enough: R5G6B5 is not X1R5G5B5,
// G8B8 is not 16-bit colour). 0 = no colour layout we model.
enum RtLayout : int { kRtNone = 0, kRt1555 = 1, kRt565 = 2, kRt8888 = 3, kRtB8 = 4, kRtG8B8 = 5 };
int surface_layout(unsigned color_format) {
    switch (color_format) {
    case 0x01: case 0x02: return kRt1555;
    case 0x03: return kRt565;
    case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: return kRt8888;
    case 0x09: return kRtB8;
    case 0x0A: return kRtG8B8;
    default: return kRtNone;
    }
}
// Texture formats that read a render target's pixels: their layout, whether alpha reads as 1, and whether the channel
// order differs from the surface's A8R8G8B8 (A8B8G8R8, B8G8R8A8, R8G8B8A8: served unswapped for now, counted).
// kRtNone for every other format (luminance, palettised, compressed, YUV: a reinterpretation we do not model).
int rt_texture_layout(unsigned fmt, bool* opaque, bool* reordered) {
    *opaque = *reordered = false;
    switch (fmt) {
    case 0x06: case 0x12: return kRt8888;
    case 0x3A: case 0x3B: case 0x3C: case 0x3F: case 0x40: case 0x41: *reordered = true; return kRt8888;
    case 0x07: case 0x1E: *opaque = true; return kRt8888;
    case 0x05: case 0x11: *opaque = true; return kRt565;
    case 0x03: case 0x1C: *opaque = true; return kRt1555;
    case 0x02: case 0x10: return kRt1555;
    default: return kRtNone;
    }
}
}  // namespace

void Kelvin::note_render_target() {
    const std::uint32_t pitch = surf_pitch_ & 0xFFFF;
    if (!mem_ || !pitch) return;
    const NvSurface s = surface();
    const std::uint32_t len = pitch * static_cast<std::uint32_t>(s.h);
    const std::uint8_t* p = mem_->map(dma_color_, color_offset_, len);
    if (!p) return;
    const std::uint64_t now = st_.flips + 1;
    auto it = rts_.find(p);
    if (it != rts_.end() && it->second.drawn == now && it->second.len == len && it->second.pitch == pitch &&
        it->second.s.color_offset == s.color_offset && it->second.s.color_format == s.color_format)
        return;   // already noted this frame (a format or pitch change re-notes it)
    if (it == rts_.end()) {
        if (rts_.size() >= kRtMax) {   // drop the least recently drawn
            auto old = rts_.begin();
            for (auto j = rts_.begin(); j != rts_.end(); ++j)
                if (j->second.drawn < old->second.drawn) old = j;
            rts_.erase(old);
        }
        it = rts_.emplace(p, RtEntry{}).first;
    }
    RtEntry& e = it->second;
    e.s = s;
    e.len = len;
    e.pitch = pitch;
    e.layout = surface_layout(s.color_format);
    e.swizzled = ((surf_format_ >> 8) & 0xF) == 2;
    e.guest_hash = sparse_hash(p, len);
    e.drawn = e.checked = now;
    e.guest_dirty = true;
}

// A texture whose first byte is a render target's first byte samples that target if it reads the same colour layout
// and, for a linear texture over a linear surface, the same pitch (otherwise the hardware would read the rows
// differently: refused and counted). The surface being drawn is never sampled (a feedback loop the
// hardware leaves undefined): such a stage falls back to guest memory.
bool Kelvin::rt_stage(std::uint32_t dma, std::uint32_t offset, unsigned fmt, bool linear, int pitch, int w, int h,
                      NvTexStage* st) {
    if (rts_.empty() || !mem_) return false;
    const std::uint8_t* p = mem_->map(dma, offset, 1);
    auto it = rts_.find(p);
    if (!p || it == rts_.end()) return false;
    RtEntry& e = it->second;
    const std::uint64_t now = st_.flips + 1;
    if (e.checked != now) {
        const std::uint8_t* full = mem_->map(dma, offset, e.len);
        if (!full || sparse_hash(full, e.len) != e.guest_hash) {
            ++st_.rtt_cpu_writes;
            rts_.erase(it);
            return false;
        }
        e.checked = now;
    }
    bool opaque = false, reordered = false;
    const int layout = rt_texture_layout(fmt, &opaque, &reordered);
    const char* refuse = nullptr;
    if (layout == kRtNone || layout != e.layout) refuse = "texture reads a render target in another format";
    else if (linear && !e.swizzled && static_cast<std::uint32_t>(pitch) != e.pitch)
        refuse = "texture reads a render target with another pitch";
    else if (e.s.color_offset == color_offset_) refuse = "texture samples the render target being drawn";
    if (refuse) {
        ++st_.rtt_rejects;
        feature(refuse);
        return false;
    }
    if (reordered) feature("texture reads a render target with reordered channels (not swapped)");
    st->rt.color_offset = e.s.color_offset;
    st->rt.surf_w = e.s.w;
    st->rt.surf_h = e.s.h;
    st->rt.tex_w = w;
    st->rt.tex_h = h;
    st->rt.opaque = opaque || !nv_format_has_alpha(e.s.color_format);
    ++st_.rtt_hits;
    return true;
}

// Map shadows: remembers the zeta buffer of the surface being drawn or cleared (see ZetaEntry). A clear keeps the clip
// max a draw recorded.
void Kelvin::note_zeta(bool draw) {
    if (!mem_ || effective_shadow_policy() != ShadowPolicy::Map) return;
    const NvSurface s = surface();
    if (!s.has_zeta()) return;
    const std::uint8_t* p = mem_->map(dma_zeta_, zeta_offset_, 1);
    if (!p) return;
    auto it = zts_.find(p);
    if (it == zts_.end()) {
        if (zts_.size() >= kRtMax) {   // drop the least recently drawn
            auto old = zts_.begin();
            for (auto j = zts_.begin(); j != zts_.end(); ++j)
                if (j->second.drawn < old->second.drawn) old = j;
            zts_.erase(old);
        }
        it = zts_.emplace(p, ZetaEntry{}).first;
        draw = true;
    }
    ZetaEntry& e = it->second;
    if (draw) e.zdiv = clip_max_ > 0 ? clip_max_ : 1.0f;
    if (shadow_log_ > 0 && (e.s.zeta_offset != s.zeta_offset || e.s.w != s.w || e.s.h != s.h || e.drawn == 0) && log_) {
        --shadow_log_;
        char b[200];
        std::snprintf(b, sizeof b,
                      "[pgraph] shadow: zeta %08x %dx%d zf=%u colour %08x cf=%u mask=%08x clip_max=%g poly=%d %g/%g",
                      s.zeta_offset, s.w, s.h, s.zeta_format, s.color_offset, s.color_format, color_mask_,
                      static_cast<double>(clip_max_), poly_fill_ ? 1 : 0, static_cast<double>(poly_scale_),
                      static_cast<double>(poly_bias_));
        log_(b);
    }
    e.s = s;
    e.drawn = st_.flips + 1;
}

// Map shadows: a depth texture whose first byte is a remembered zeta buffer's first byte compares with the renderer's
// image of that buffer. Refused (the stage reads lit): float depth formats (the compare in float units is not
// modelled), a 16-bit texture over a 24-bit buffer or the reverse, and the zeta buffer being drawn (a feedback loop).
bool Kelvin::shadow_stage(const Tex& t, unsigned fmt, bool linear, NvTexStage* st) {
    if (zts_.empty() || !mem_) return false;
    const std::uint32_t dma = ((t.format & 3) == 2) ? dma_b_ : dma_a_;
    const std::uint8_t* p = mem_->map(dma, t.offset, 1);
    auto it = p ? zts_.find(p) : zts_.end();
    const char* refuse = nullptr;
    const bool y16 = fmt == 0x2C || fmt == 0x2D || fmt == 0x30 || fmt == 0x31;
    if (it == zts_.end()) refuse = "no zeta buffer at the texture's address";
    else if (fmt & 1) refuse = "float depth texture";
    else if ((y16 ? 1u : 2u) != it->second.s.zeta_format) refuse = "depth width differs from the zeta buffer";
    else if (it->second.s.has_zeta() && surface().has_zeta() && mem_->map(dma_zeta_, zeta_offset_, 1) == p)
        refuse = "zeta buffer being drawn";
    int w = 1 << ((t.format >> 20) & 0xF), h = 1 << ((t.format >> 24) & 0xF);
    if (linear) {
        w = static_cast<int>(t.rect >> 16);
        h = static_cast<int>(t.rect & 0xFFFF);
    }
    if (shadow_log_ > 0 && log_) {
        --shadow_log_;
        char b[200];
        std::snprintf(b, sizeof b, "[pgraph] shadow: stage tex %08x fmt=%02x %dx%d filter=%08x addr=%08x func=%u -> %s",
                      t.offset, fmt, w, h, t.filter, t.address, shadow_func_, refuse ? refuse : "zeta");
        log_(b);
    }
    if (refuse) return false;
    const ZetaEntry& e = it->second;
    st->mode = NvTexMode::Shadow;
    st->zs.zeta_offset = e.s.zeta_offset;
    st->zs.surf_w = e.s.w;
    st->zs.surf_h = e.s.h;
    st->zs.tex_w = w;
    st->zs.tex_h = h;
    st->zs.zeta_format = e.s.zeta_format;
    st->zs.func = shadow_func_;
    st->zs.zdiv = e.zdiv;
    sampler_params(t, st);
    st->unnormalized = linear;
    st->mip = 0;
    st->wrap_u = st->wrap_v = NvWrap::Clamp;
    return st->zs.valid();
}

Kelvin::ShadowPolicy Kelvin::shadow_policy_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_SHADOWS");
    // Unset: Auto, i.e. the Shadows setting (NvQuality::shadow_maps through the renderer). The env is the A/B override:
    // legacy (rc6 image), lit (rc7-rc9 default, no shadows), map (shadow maps).
    if (e && std::strcmp(e, "legacy") == 0) return ShadowPolicy::Legacy;
    if (e && std::strcmp(e, "lit") == 0) return ShadowPolicy::Lit;
    if (e && std::strcmp(e, "map") == 0) return ShadowPolicy::Map;
    return ShadowPolicy::Auto;
}

namespace {
// NV2A depth texture formats (SZ_ and LU_IMAGE_ DEPTH_X8_Y24_FIXED/FLOAT, DEPTH_Y16_FIXED/FLOAT): 0x2A-0x31.
bool depth_tex_format(unsigned fmt) { return fmt >= 0x2A && fmt <= 0x31; }
// What a "simple shadows" stage samples: one opaque white texel, shared (one GPU upload for every such stage).
std::shared_ptr<const NvTexture> shadow_lit_texture() {
    static const std::shared_ptr<const NvTexture> t = [] {
        auto n = std::make_shared<NvTexture>();
        n->w = n->h = 1;
        n->rgba = {255, 255, 255, 255};
        n->hash = 0x5348414457ull << 24 | 0x4C4954ull;   // "SHADW" "LIT": a fixed identity, no guest bytes behind it
        return n;
    }();
    return t;
}
}  // namespace

NvTexStage Kelvin::texture_stage(int i, unsigned mode) {
    NvTexStage st;
    switch (mode) {
    case 0: st.mode = NvTexMode::None; return st;
    case 1: st.mode = NvTexMode::Project2D; break;
    case 4: st.mode = NvTexMode::PassThru; return st;
    case 6: case 7:
        if (i > 0 && bumpmap_enabled()) {
            // BUMPENVMAP(_LUMINANCE): this stage's texture, offset by an earlier stage's (b, g) (NvTexStage::NvBump).
            const Tex& bt = tex_[static_cast<std::size_t>(i)];
            st.mode = mode == 6 ? NvTexMode::BumpEnv : NvTexMode::BumpEnvLum;
            for (int k = 0; k < 4; ++k) st.bump.mat[k] = bt.bump_mat[k];
            st.bump.scale = bt.bump_scale;
            st.bump.offset = bt.bump_offset;
            const unsigned in = i == 1 ? 0u : i == 2 ? (other_stage_input_ >> 16) & 0xF : (other_stage_input_ >> 20) & 0xF;
            st.bump.input = static_cast<int>(std::min<unsigned>(in, static_cast<unsigned>(i - 1)));
            // A source that is not a signed format has its bytes read as two's complement by the bump stage.
            st.bump.src_signed = nv_tex_signed((tex_[static_cast<std::size_t>(st.bump.input)].format >> 8) & 0xFF);
            // A SZ_G8B8 source has no luminance (its r decodes to 0, see nv_texture.cpp): the luminance factor keeps
            // the value it had when r decoded to 1, clamp(scale + offset), folded into the offset.
            if (mode == 7 && st.bump.src_signed) {
                st.bump.offset = st.bump.scale + st.bump.offset;
                st.bump.scale = 0;
            }
            ++bump_stages_;
            break;
        }
        [[fallthrough]];
    default:
        feature("texture shader mode other than none/project2d/passthru");
        ++unsupported_shader_mode_[mode & 31];
        st.mode = NvTexMode::Project2D;
        break;
    }
    const Tex& t = tex_[static_cast<std::size_t>(i)];
    if (!(t.control0 & (1u << 30))) return st;  // stage disabled: (0, 0, 0, 1)
    const unsigned fmt = (t.format >> 8) & 0xFF;
    const unsigned dims = (t.format >> 4) & 0xF;
    if (t.format & 0x4) feature("cube map");
    if (dims == 3) feature("3D texture");
    const ShadowPolicy sp = mode == 2 && depth_tex_format(fmt) ? effective_shadow_policy() : ShadowPolicy::Legacy;
    if (sp == ShadowPolicy::Map) {
        if (shadow_stage(t, fmt, fmt >= 0x2E, &st)) {   // LU_IMAGE_DEPTH_* (0x2E-0x31) are linear, SZ_ swizzled
            ++shadow_map_;
            ++st_.shadow_stages;
            return st;
        }
        ++shadow_miss_;   // no zeta buffer to compare with: lit, as below
    }
    if (sp != ShadowPolicy::Legacy) {
        // Simple shadows: every compare passes (see ShadowPolicy). Clamped so a border mode cannot show its colour.
        ++shadow_lit_;
        st.tex = shadow_lit_texture();
        sampler_params(t, &st);
        st.unnormalized = false;
        st.mip = 0;
        st.wrap_u = st.wrap_v = NvWrap::Clamp;
        return st;
    }
    // SZ_G8B8 is decoded only with bump-env stages on (off: undecoded, sampled (0, 0, 0, 1) as before).
    const NvTexFormatInfo info = nv_tex_signed(fmt) && !bumpmap_enabled() ? NvTexFormatInfo{} : nv_tex_format_info(fmt);
    int w = 1 << ((t.format >> 20) & 0xF), h = 1 << ((t.format >> 24) & 0xF);
    if (info.linear) {
        w = static_cast<int>(t.rect >> 16);
        h = static_cast<int>(t.rect & 0xFFFF);
    }
    const int pitch = static_cast<int>(t.control1 >> 16);
    // Mipmap levels (SET_TEXTURE_FORMAT bits 16-19) follow level 0; linear images have one level.
    int nlev = info.linear ? 1 : std::max(1, static_cast<int>((t.format >> 16) & 0xF));
    std::size_t bytes = 0;
    std::array<std::size_t, 16> lev_off{};
    for (int l = 0; l < nlev; ++l) {
        const int lw = std::max(1, w >> l), lh = std::max(1, h >> l);
        if (lw == 1 && lh == 1 && l + 1 < nlev) nlev = l + 1;
        lev_off[static_cast<std::size_t>(l)] = bytes;
        bytes += nv_tex_bytes(fmt, lw, lh, pitch);
    }
    // Larger than the decoder accepts (4096) or than a 32-bit DMA length (whole chain): never map or hash it. Without
    // this the length passed to map() is truncated while the hash below reads `bytes` (log2 sizes reach 2^15, so a
    // 32-bit 32768x32768 texture wraps to 0).
    if (w > 4096 || h > 4096 || bytes > 0xFFFFFFFFull || !info.known) bytes = 0;
    const std::uint32_t dma = ((t.format & 3) == 2) ? dma_b_ : dma_a_;
    if (rt_stage(dma, t.offset, fmt, info.linear, pitch, w, h, &st)) {
        st.unnormalized = info.linear;
        sampler_params(t, &st);
        return st;
    }
    const std::uint8_t* src = (bytes && mem_) ? mem_->map(dma, t.offset, static_cast<std::uint32_t>(bytes)) : nullptr;
    const std::uint8_t* pal = nullptr;
    std::size_t pal_n = 0;
    if (fmt == 0x0B && mem_) {
        pal_n = 256u >> ((t.palette >> 2) & 3);
        pal = mem_->map((t.palette & 1) ? dma_b_ : dma_a_, t.palette & 0xFFFFFFC0u, static_cast<std::uint32_t>(pal_n * 4));
    }
    // Decoded-texture cache: an entry validated during this frame is reused as is; from the next frame on its source
    // (and palette) bytes are hashed again and it is decoded only if they changed. Guest writes to a texture within
    // one frame after its first use are therefore not seen (bounded like the vertex data, ADR 0025).
    const TexKey key{dma, t.offset, t.format, t.control1, t.rect, fmt == 0x0B ? t.palette : 0u};
    std::shared_ptr<NvTexture> tex;
    if (fmt == 0x12 && src && !movies_.empty()) {
        auto mv = movies_.find(key);
        if (mv != movies_.end()) {
            if (r_->texture_movie()) tex = movie_frame(mv->second, src, w, h, pitch);
            else movies_.erase(mv);   // the renderer stopped taking them: back to the cache
        }
        if (tex) {
            st.tex = tex;
            st.unnormalized = true;
            sampler_params(t, &st);
            return st;
        }
    }
    TexMemo& memo = tex_memo_[static_cast<std::size_t>(i)];
    auto ce = memo.epoch == tex_cache_epoch_ && memo.key == key ? memo.it : tex_cache_.find(key);
    if (ce != tex_cache_.end()) memo = TexMemo{key, ce, tex_cache_epoch_};
    if (ce != tex_cache_.end() && ce->second.frame == st_.flips) {
        tex = ce->second.tex;
    } else if (src) {
        ngb::prof::RenderScope decode_phase(ngb::prof::kTexDecode);   // texel hash, and the decode when they changed
        if (frame_hashes_flip_ != st_.flips) {
            frame_hashes_.clear();
            frame_hashes_flip_ = st_.flips;
        }
        std::uint64_t sh = 0;
        bool have = false;
        for (const RangeHash& r : frame_hashes_)
            if (r.src == src && r.bytes == bytes && r.pal == pal && r.pal_n == pal_n) {
                sh = r.h;
                have = true;
                st_.tex_hash_dup_bytes += bytes;
                break;
            }
        if (!have) {
            const auto t0 = std::chrono::steady_clock::now();
            sh = hash64_wide(src, bytes);
            if (pal) sh ^= hash64_wide(pal, pal_n * 4, 31);
            st_.tex_hash_ns += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            st_.tex_hash_bytes += bytes + pal_n * 4;
            ++st_.tex_hash_calls;
            frame_hashes_.push_back(RangeHash{src, bytes, pal, pal_n, sh});
        }
        const unsigned changes =
            ce == tex_cache_.end() ? 0u : st_.flips - ce->second.changed_at <= kMovieWindow ? ce->second.changes + 1 : 1u;
        if (ce != tex_cache_.end() && ce->second.src_hash == sh) {
            ce->second.frame = st_.flips;
            tex = ce->second.tex;
        } else if (fmt == 0x12 && nlev == 1 && changes >= kMoviePromote && w * 4 <= pitch && r_->texture_movie()) {
            promote_movie(ce);
            tex = movie_frame(movies_[key], src, w, h, pitch);
        } else {
            auto fresh = std::make_shared<NvTexture>();
            bool ok;
            const bool bc = info.compressed && r_->texture_bc();
            if (info.compressed && !bc) ++st_.tex_cpu_dxt;
            if (bc) {
                // Kept as BC1-3 blocks for the GPU (MEM-7): a quarter (DXT1: an eighth) of the decoded bytes.
                fresh->bc = static_cast<std::uint8_t>(fmt == 0x0C ? 1 : fmt == 0x0E ? 2 : 3);
                ok = true;
                for (int l = 0; ok && l < nlev; ++l) {
                    const std::size_t o = lev_off[static_cast<std::size_t>(l)];
                    const std::size_t n = nv_tex_bytes(fmt, std::max(1, w >> l), std::max(1, h >> l), pitch);
                    ok = o + n <= bytes;
                    if (ok) fresh->blocks.emplace_back(src + o, src + o + n);
                }
            } else {
                const auto d0 = std::chrono::steady_clock::now();
                ok = nv_tex_decode(fmt, src, bytes, w, h, pitch, &fresh->rgba, pal, pal ? pal_n : 0);
                for (int l = 1; ok && l < nlev; ++l) {
                    fresh->mips.emplace_back();
                    const std::size_t o = lev_off[static_cast<std::size_t>(l)];
                    ok = nv_tex_decode(fmt, src + o, bytes - o, std::max(1, w >> l), std::max(1, h >> l), pitch,
                                       &fresh->mips.back(), pal, pal ? pal_n : 0);
                }
                st_.tex_decode_ns += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - d0).count());
                ++st_.tex_decode_calls;
            }
            if (ok) {
                fresh->w = w;
                fresh->h = h;
                fresh->snorm = nv_tex_signed(fmt);
                // Identity for the GPU texture cache: the same source (and palette) bytes decoded with the same format,
                // size, pitch and level count give the same texels, so no hash over the decoded pixels is needed.
                fresh->hash = mix64(sh ^ mix64(static_cast<std::uint64_t>(fmt) << 56 ^ static_cast<std::uint64_t>(w) << 40 ^
                                               static_cast<std::uint64_t>(h) << 24 ^ static_cast<std::uint64_t>(nlev) << 16 ^
                                               static_cast<std::uint64_t>(pitch) ^ static_cast<std::uint64_t>(fresh->bc) << 8));
                if (tex_cache_.size() >= kTexCacheMax) clear_tex_cache();
                memo = TexMemo{key, tex_cache_.insert_or_assign(key, TexEntry{fresh, sh, st_.flips, changes, st_.flips}).first,
                               tex_cache_epoch_};
                tex = fresh;
            }
        }
    }
    if (!tex) {
        ++st_.texture_failures;
        if (!info.known) {
            ++st_.unsupported_features;
            if (unknown_tex_fmt_[fmt & 0xFF]++ == 0 && log_) {
                char b[80];
                std::snprintf(b, sizeof b, "[pgraph] unsupported feature: texture format 0x%02x not decoded (first use)", fmt);
                log_(b);
            }
        }
        return st;
    }
    st.tex = tex;
    st.unnormalized = info.linear;
    sampler_params(t, &st);
    return st;
}

bool Kelvin::bumpmap_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("NGB_PGRAPH_BUMPMAP");
        return !(e && e[0] == '0');   // on since rc11 (GFX-RC11-1); NGB_PGRAPH_BUMPMAP=0 is the rc10 image
    }();
    return on;
}

// Moves a cache entry to the movie streams (its memo pointers are voided first: they hold its iterator).
void Kelvin::promote_movie(std::map<TexKey, TexEntry>::iterator ce) {
    const TexKey key = ce->first;
    for (TexMemo& m : tex_memo_)
        if (m.epoch == tex_cache_epoch_ && m.it == ce) m.epoch = 0;
    tex_cache_.erase(ce);
    for (auto j = movies_.begin(); j != movies_.end();)   // streams the title stopped drawing (their pooled frames go)
        j = j->second.frame + kMovieWindow < st_.flips ? movies_.erase(j) : std::next(j);
    if (movies_.size() >= kMovieMax) {   // drop the least recently used stream
        auto old = movies_.begin();
        for (auto j = movies_.begin(); j != movies_.end(); ++j)
            if (j->second.frame < old->second.frame) old = j;
        movies_.erase(old);
    }
    Movie& m = movies_[key];
    m.id = ++next_movie_id_;
    if (m.id == 0) m.id = ++next_movie_id_;
    ++st_.movie_streams;
}

// This frame's copy of a movie buffer: made at the stream's first use in the frame, reused after. A pooled NvTexture
// whose only owner is the pool (the renderer dropped it) is refilled; with all of them still queued, a fresh one.
std::shared_ptr<NvTexture> Kelvin::movie_frame(Movie& m, const std::uint8_t* src, int w, int h, int pitch) {
    if (m.cur && m.frame == st_.flips && m.cur->w == w && m.cur->h == h) return m.cur;
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<NvTexture> t;
    for (auto& p : m.pool)
        if (p && p.use_count() == 1) {
            t = p;
            break;
        }
    if (!t)
        for (auto& p : m.pool)
            if (!p) {
                p = std::make_shared<NvTexture>();
                t = p;
                break;
            }
    if (!t) t = std::make_shared<NvTexture>();
    std::atomic_thread_fence(std::memory_order_acquire);   // the last reader's release (its shared_ptr drop) is seen
    NvTexture& n = *t;
    n.w = w;
    n.h = h;
    n.bgra = true;
    n.movie = m.id;
    n.bc = 0;
    n.mips.clear();
    n.blocks.clear();
    const std::size_t row = static_cast<std::size_t>(w) * 4;
    n.rgba.resize(row * static_cast<std::size_t>(h));
    if (static_cast<std::size_t>(pitch) == row) {
        std::memcpy(n.rgba.data(), src, row * static_cast<std::size_t>(h));
    } else {
        for (int y = 0; y < h; ++y)
            std::memcpy(n.rgba.data() + row * static_cast<std::size_t>(y), src + static_cast<std::size_t>(y) * pitch, row);
    }
    n.hash = mix64(static_cast<std::uint64_t>(m.id) << 40 ^ ++movie_seq_);
    m.cur = t;
    m.frame = st_.flips;
    ++st_.movie_frames;
    st_.movie_copy_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    return t;
}

void Kelvin::sampler_params(const Tex& t, NvTexStage* out) {
    NvTexStage& st = *out;
    const unsigned mag = (t.filter >> 24) & 0xF, minf = (t.filter >> 16) & 0xFF;
    // MIN: 1 nearest, 2 linear, 3/4 nearest/linear with the nearest level, 5/6 with linear between levels (1).
    // The title's own mip LOD bias: 13-bit signed, 8 fractional bits (xemu pgraph TEXFILTER BIAS, read for facts, (U) on
    // the unit; the title sets -1 to -2 levels, which unbiased sampling blurs).
    {
        int b = static_cast<int>(t.filter & 0x1FFF);
        if (b & 0x1000) b -= 0x2000;
        st.lod_bias = static_cast<float>(b) / 256.0f;
    }
    st.mag_linear = mag == 2 || mag == 4;
    st.min_linear = minf == 2 || minf == 4 || minf == 6;
    st.mip = (minf == 3 || minf == 4) ? 1 : (minf == 5 || minf == 6) ? 2 : 0;
    // SET_TEXTURE_CONTROL0 LOG_MAX_ANISO (bits 4-5; xemu pgraph TEXCTL0 MAX_ANISOTROPY, read for facts): the title's
    // per-texture anisotropy, D3D's MAXANISOTROPY sampler state.
    {
        const unsigned la = (t.control0 >> 4) & 3;
        st.max_aniso = static_cast<std::uint8_t>(1u << la);
        ++st_.tex_title_aniso[la];
        if (st.min_linear && st.mip == 2) ++st_.tex_trilinear;
        ++st_.tex_minf[minf & 7];
    }
    if (minf == 7) feature("convolution texture filter");
    auto wrap = [](unsigned v) {
        switch (v & 7) {
        case 2: return NvWrap::Mirror;
        case 3: case 5: return NvWrap::Clamp;
        case 4: return NvWrap::Border;
        default: return NvWrap::Wrap;
        }
    };
    st.wrap_u = wrap(t.address);
    st.wrap_v = wrap(t.address >> 8);
    st.border = nv_argb(t.border);
}

// Disjoint rectangles covering base intersected with the union of rs (inclusive) or with its complement (exclusive):
// the rectangle edges cut base into a grid of at most 17 x 17 cells; covered cells merge into row spans and equal spans
// of adjacent rows merge into taller rectangles.
void Kelvin::window_clip_regions(const IRect& base, const std::vector<IRect>& rs, bool exclusive, std::vector<IRect>* out) {
    std::vector<int> xs{base.x0, base.x1}, ys{base.y0, base.y1};
    for (const IRect& r : rs) {
        for (int x : {r.x0, r.x1}) if (x > base.x0 && x < base.x1) xs.push_back(x);
        for (int y : {r.y0, r.y1}) if (y > base.y0 && y < base.y1) ys.push_back(y);
    }
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    std::vector<IRect> open;   // spans of the previous band that may still grow downwards
    auto flush = [&](std::vector<IRect>& v) { for (const IRect& r : v) out->push_back(r); v.clear(); };
    for (std::size_t j = 0; j + 1 < ys.size(); ++j) {
        std::vector<IRect> row;
        for (std::size_t i = 0; i + 1 < xs.size(); ++i) {
            bool in = false;
            for (const IRect& r : rs)
                in = in || (xs[i] >= r.x0 && xs[i + 1] <= r.x1 && ys[j] >= r.y0 && ys[j + 1] <= r.y1);
            if (in == exclusive) continue;
            if (!row.empty() && row.back().x1 == xs[i]) row.back().x1 = xs[i + 1];
            else row.push_back(IRect{xs[i], ys[j], xs[i + 1], ys[j + 1]});
        }
        std::vector<IRect> next, closed;
        for (const IRect& o : open) {
            bool grown = false;
            for (IRect& r : row)
                if (r.x0 == o.x0 && r.x1 == o.x1 && r.y0 == ys[j] && o.y1 == ys[j]) {
                    r.y0 = o.y0;
                    grown = true;
                    break;
                }
            if (!grown) closed.push_back(o);
        }
        flush(closed);
        open = row;
    }
    flush(open);
}

const NvDrawState& Kelvin::draw_state() {
    // rc8: one state block reused across draws (no CombinerConfig constructed and copied twice per draw); the combiner
    // is copied in only when its generation moved (always with NGB_PGRAPH_KELVIN_DIRTY=0, generation 0).
    NvDrawState& d = ds_;
    d.blend = blend_;
    d.zs = zs_;
    d.raster = raster_;
    if (poly_fill_ && effective_shadow_policy() == ShadowPolicy::Map) {
        d.raster.poly_offset = true;
        d.raster.offset_factor = poly_scale_;
        d.raster.offset_units = poly_bias_;
    }
    d.alpha = alpha_;
    if (control0_ & (1u << 16)) feature("w-buffered depth (z perspective)");
    d.color_mask = color_mask_;
    const CombinerConfig& cc = combiner_config();
    if (comb_gen_ == 0 || d.combiner_gen != comb_gen_) d.combiner = cc;
    d.combiner_gen = comb_gen_;
    // SET_FOG_COLOR carries ABGR (red in bits 0-7; xemu pgraph.c, (1)).
    d.fog_color = nv_argb((fog_color_ & 0xFF00FF00u) | ((fog_color_ & 0xFFu) << 16) | ((fog_color_ >> 16) & 0xFFu));
    d.scissor = IRect{static_cast<int>(clip_h_ & 0xFFFF), static_cast<int>(clip_v_ & 0xFFFF),
                      static_cast<int>((clip_h_ & 0xFFFF) + (clip_h_ >> 16)),
                      static_cast<int>((clip_v_ & 0xFFFF) + (clip_v_ >> 16))};
    // Window clip (xemu psh.c applies it per fragment, (1)): up to eight rectangles, inclusive (a pixel passes inside any
    // of them) or exclusive (it passes outside all of them). One rectangle in inclusive mode narrows the scissor; any
    // other shape becomes a set of disjoint rectangles inside the scissor and the draw is issued once per rectangle
    // (Q-06), so blending and stencil see each pixel once and the renderers need no per-fragment test.
    clip_regions_.clear();
    if (window_clip_h_ != std::array<std::uint32_t, 8>{} || window_clip_v_ != std::array<std::uint32_t, 8>{}) {
        IRect base = d.scissor;
        const NvSurface sf = surface();
        if (base.w() <= 0 || base.h() <= 0) base = IRect{0, 0, sf.w, sf.h};
        std::vector<IRect> rs;   // distinct non-empty rectangles
        for (int i = 0; i < 8; ++i) {
            const IRect r{static_cast<int>(window_clip_h_[i] & 0xFFF), static_cast<int>(window_clip_v_[i] & 0xFFF),
                          static_cast<int>((window_clip_h_[i] >> 16) & 0xFFF) + 1,
                          static_cast<int>((window_clip_v_[i] >> 16) & 0xFFF) + 1};
            if (r.w() <= 0 || r.h() <= 0) continue;
            bool dup = false;
            for (const IRect& q : rs) dup = dup || (q.x0 == r.x0 && q.y0 == r.y0 && q.x1 == r.x1 && q.y1 == r.y1);
            if (!dup) rs.push_back(r);
        }
        const bool exclusive = window_clip_type_ == 1;
        if (!exclusive && rs.size() == 1) {
            d.scissor = base;
            d.scissor.x0 = std::max(base.x0, rs[0].x0);
            d.scissor.y0 = std::max(base.y0, rs[0].y0);
            d.scissor.x1 = std::min(base.x1, rs[0].x1);
            d.scissor.y1 = std::min(base.y1, rs[0].y1);
            if (d.scissor.w() <= 0 || d.scissor.h() <= 0) d.scissor = IRect{-2, -2, -1, -1};   // nothing passes
        } else if (exclusive && rs.empty()) {
            // nothing excluded
        } else {
            window_clip_regions(base, rs, exclusive, &clip_regions_);
            if (clip_regions_.empty()) d.scissor = IRect{-2, -2, -1, -1};   // nothing passes
            else d.scissor = base;
        }
    }
    for (int i = 0; i < 4; ++i) d.stages[static_cast<std::size_t>(i)] = texture_stage(i, (stage_program_ >> (5 * i)) & 0x1F);
    return d;
}

void Kelvin::finish_immediate_vertex() {
    std::array<Vec4f, kVpInputs> v;
    for (int i = 0; i < kVpInputs; ++i) v[static_cast<std::size_t>(i)] = attr_[static_cast<std::size_t>(i)].inline_value;
    if (batch_room(immediate_.size() + 1)) immediate_.push_back(v);
}

namespace {
// Reads one attribute value of `count` components of `type` at p (xemu SET_VERTEX_DATA_ARRAY_FORMAT types, (1)).
Vec4f decode_attr(unsigned type, unsigned count, const std::uint8_t* p) {
    Vec4f v{0, 0, 0, 1};
    switch (type) {
    case 0:  // UB_D3D: D3DCOLOR bytes B, G, R, A
        v = Vec4f{p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, p[3] / 255.0f};
        break;
    case 4:  // UB_OGL
        for (unsigned i = 0; i < count && i < 4; ++i) set_comp(v, i, p[i] / 255.0f);
        break;
    case 1:  // S1: normalised signed short (U)
    case 5:  // S32K: signed short, not normalised
        for (unsigned i = 0; i < count && i < 4; ++i) {
            std::int16_t s;
            std::memcpy(&s, p + 2 * i, 2);
            set_comp(v, i, type == 1 ? std::max(-1.0f, s / 32767.0f) : float(s));
        }
        break;
    case 2:  // F
        for (unsigned i = 0; i < count && i < 4; ++i) {
            float f;
            std::memcpy(&f, p + 4 * i, 4);
            set_comp(v, i, f);
        }
        break;
    case 6: {  // CMP: 11, 11, 10 signed normalised
        std::uint32_t w;
        std::memcpy(&w, p, 4);
        auto sx = [](std::uint32_t x, int bits) {
            const std::int32_t s = static_cast<std::int32_t>(x << (32 - bits)) >> (32 - bits);
            return std::max(-1.0f, s / float((1 << (bits - 1)) - 1));
        };
        v = Vec4f{sx(w & 0x7FF, 11), sx((w >> 11) & 0x7FF, 11), sx(w >> 22, 10), 1};
        break;
    }
    default: break;
    }
    return v;
}
unsigned attr_bytes(unsigned type, unsigned count) {
    switch (type) {
    case 0: case 4: return count;
    case 1: case 5: return 2 * count;
    case 2: return 4 * count;
    case 6: return 4;
    default: return 0;
    }
}
}  // namespace

bool Kelvin::fetch_array_vertex(std::uint32_t index, std::array<Vec4f, kVpInputs>* in) {
    bool ok = true;
    for (int i = 0; i < kVpInputs; ++i) {
        const Attr& a = attr_[static_cast<std::size_t>(i)];
        if (a.count == 0) {
            (*in)[static_cast<std::size_t>(i)] = a.inline_value;
            continue;
        }
        const unsigned n = attr_bytes(a.type, a.count);
        const std::uint8_t* p = mem_ ? mem_->map(a.dma_b ? dma_vtx_b_ : dma_vtx_a_, a.offset + index * a.stride, n) : nullptr;
        if (!p) {
            ok = false;
            (*in)[static_cast<std::size_t>(i)] = Vec4f{0, 0, 0, 1};
            continue;
        }
        (*in)[static_cast<std::size_t>(i)] = decode_attr(a.type, a.count, p);
    }
    return ok;
}

void Kelvin::transform(const std::array<Vec4f, kVpInputs>& in, NvVertex* out) {
    VpOutputs o;
    if (exec_mode_ == 2) {
        vp_run(program_, static_cast<int>(prog_start_), consts_, in, &o, &vps_);
        // Fog: the program's oFog.x is the fog distance (xemu vsh.c, (1)).
        o.o[kOutFog].x = fog_enable_ ? fog_factor(o.o[kOutFog].x) : 1.0f;
    } else {
        ff_transform(in, &o);
    }
    const NvSurface s = surface();
    Vec4f p = o.o[kOutPos];
    // Screen space -> Vulkan clip space (xemu vsh.c epilogue: 1/16-pixel truncation, w kept away from 0, (1)).
    p.x = std::trunc(p.x * 16.0f) / 16.0f;
    p.y = std::trunc(p.y * 16.0f) / 16.0f;
    p.w = clamp_w(p.w, w_min_);   // NGB_PGRAPH_W_MIN (transform_ab.hpp); 1e-20 unless set
    const float zr = clip_max_ > 0 ? clip_max_ : 1.0f;
    out->pos[0] = (2.0f * p.x - s.w) / s.w * p.w;
    out->pos[1] = (2.0f * p.y - s.h) / s.h * p.w;
    out->pos[2] = std::min(std::max(p.z / zr, 0.0f), 1.0f) * p.w;
    out->pos[3] = p.w;
    auto c01 = [](float f) { return std::isnan(f) ? 1.0f : std::min(std::max(f, 0.0f), 1.0f); };
    const Vec4f d0 = o.o[kOutD0];
    const Vec4f d1 = specular_ ? o.o[kOutD1] : Vec4f{0, 0, 0, 1};
    const float v0[4] = {c01(d0.x), c01(d0.y), c01(d0.z), c01(d0.w)}, v1[4] = {c01(d1.x), c01(d1.y), c01(d1.z), c01(d1.w)};
    std::memcpy(out->v0, v0, sizeof v0);
    std::memcpy(out->v1, v1, sizeof v1);
    if (two_side_) {   // back colours for back-facing triangles (draw_arrays swaps them in)
        const Vec4f b0 = o.o[kOutB0];
        const Vec4f b1 = specular_ ? o.o[kOutB1] : Vec4f{0, 0, 0, 1};
        last_b0_ = Vec4f{c01(b0.x), c01(b0.y), c01(b0.z), c01(b0.w)};
        last_b1_ = Vec4f{c01(b1.x), c01(b1.y), c01(b1.z), c01(b1.w)};
    }
    for (int t = 0; t < 4; ++t) {
        const Vec4f& tc = o.o[static_cast<std::size_t>(kOutT0 + t)];
        out->t[t][0] = tc.x;
        out->t[t][1] = tc.y;
        out->t[t][2] = tc.z;
        out->t[t][3] = tc.w;
    }
    out->fog = c01(o.o[kOutFog].x);  // fog factor, evaluated per vertex as xemu does (1)
}

namespace {
float dot4(const Vec4f& a, const float* m) { return a.x * m[0] + a.y * m[1] + a.z * m[2] + a.w * m[3]; }
Vec4f mul(const Vec4f& v, const std::array<float, 16>& m) {
    return Vec4f{dot4(v, &m[0]), dot4(v, &m[4]), dot4(v, &m[8]), dot4(v, &m[12])};
}
float dot4v(const Vec4f& a, const Vec4f& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
}  // namespace

// Fog factor from a fog distance, per NV097_SET_FOG_MODE (xemu vsh.c: linear f = p0 + d * p1 - 1; exp
// f = p0 + 2^(d * p1 * 16) - 1.5; exp2 f = p0 + 2^(-d^2 * p1^2 * 32) - 1.5; the _ABS modes take |f|; an infinite
// distance or a NaN factor gives 1 for LINEAR, LINEAR_ABS and EXP, else 0) (1).
float Kelvin::fog_factor(float d) const {
    const float fallback = (fog_mode_ == 0x2601 || fog_mode_ == 0x804 || fog_mode_ == 0x800) ? 1.0f : 0.0f;
    if (std::isinf(d)) return fallback;
    float f;
    switch (fog_mode_) {
    case 0x800: case 0x802: f = fog_params_[0] + std::exp2(d * fog_params_[1] * 16.0f) - 1.5f; break;
    case 0x801: case 0x803: f = fog_params_[0] + std::exp2(-d * d * fog_params_[1] * fog_params_[1] * 32.0f) - 1.5f; break;
    default: f = fog_params_[0] + d * fog_params_[1] - 1.0f; break;
    }
    if (fog_mode_ == 0x802 || fog_mode_ == 0x803 || fog_mode_ == 0x804) f = std::fabs(f);
    if (std::isnan(f)) f = fallback;
    return f;
}

// Lighting and material methods (xemu nv2a_regs.h and pgraph.c, (1)): SET_COLOR_MATERIAL 0x298, material emission
// 0x3A8-0x3B0 and alpha 0x3B4, texgen view model 0x9CC, specular params 0x9E0-0x9F8, scene ambient 0xA10-0xA18, eye
// position 0xA50-0xA5C, two-sided lighting 0x17C4, and per light (0x1000 + 0x80 * i): ambient, diffuse and specular
// colours, local range, infinite half vector and direction, spot falloff and direction, local position, attenuation.
bool Kelvin::light_method(std::uint32_t m, std::uint32_t p) {
    const float f = as_f(p);
    auto in = [&](std::uint32_t base, std::uint32_t n) { return m >= base && m < base + 4 * n; };
    if (m == 0x0298) { color_material_ = p; return true; }
    if (in(0x03A8, 3)) { material_emission_[(m - 0x03A8) / 4] = f; return true; }
    if (m == 0x03B4) { material_alpha_ = f; return true; }
    if (m == 0x09CC) { texgen_view_ = p & 1; return true; }
    if (in(0x09E0, 7)) { specular_params_[(m - 0x09E0) / 4] = f; return true; }
    if (in(0x0A10, 3)) { scene_ambient_[(m - 0x0A10) / 4] = f; return true; }
    if (in(0x0A50, 4)) { eye_position_[(m - 0x0A50) / 4] = f; return true; }
    if (m == 0x17C4) { two_side_ = p != 0; return true; }
    if (in(0x17A0, 3)) { back_scene_ambient_[(m - 0x17A0) / 4] = f; return true; }
    if (m == 0x17AC) { back_material_alpha_ = f; return true; }
    if (in(0x17B0, 3)) { back_material_emission_[(m - 0x17B0) / 4] = f; return true; }
    if (in(0x1E28, 3)) { specular_params_back_[(m - 0x1E28) / 4] = f; return true; }
    if (m >= 0x0C00 && m < 0x0E00) {   // back light colours: 0x40 per light, ambient +0, diffuse +0x0C, specular +0x18
        Light& BL = lights_[(m - 0x0C00) / 0x40];
        const std::uint32_t bo = (m - 0x0C00) % 0x40;
        if (bo < 0x0C) { BL.bamb[bo / 4] = f; return true; }
        if (bo >= 0x0C && bo < 0x18) { BL.bdif[(bo - 0x0C) / 4] = f; return true; }
        if (bo >= 0x18 && bo < 0x24) { BL.bspc[(bo - 0x18) / 4] = f; return true; }
        return false;
    }
    if (m < 0x1000 || m >= 0x1400) return false;
    Light& L = lights_[(m - 0x1000) / 0x80];
    const std::uint32_t o = (m - 0x1000) % 0x80;
    auto put3 = [&](std::array<float, 3>& a, std::uint32_t base) {
        if (o >= base && o < base + 12) { a[(o - base) / 4] = f; return true; }
        return false;
    };
    if (put3(L.amb, 0x00) || put3(L.dif, 0x0C) || put3(L.spc, 0x18) || put3(L.half, 0x28) || put3(L.dir, 0x34) ||
        put3(L.falloff, 0x40) || put3(L.pos, 0x5C) || put3(L.atten, 0x68))
        return true;
    if (o == 0x24) { L.range = f; return true; }
    if (o >= 0x4C && o < 0x5C) { L.spot_dir[(o - 0x4C) / 4] = f; return true; }
    return false;
}

namespace {
float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void norm3(float* v) {
    const float l = std::sqrt(dot3(v, v));
    if (l > 0) { v[0] /= l; v[1] /= l; v[2] /= l; }
}
// (x + L) / (M x + N), the NV2A's rational approximation of the specular power and the spot cone (xemu vsh-ff.c,
// after US6417851B1, (1)).
float specular_factor(const float* lmn, float n_dot_vp, float n_dot_hv) {
    if (!(n_dot_vp > 0.0f && n_dot_hv > -lmn[0])) return 0.0f;
    const float den = lmn[1] * n_dot_hv + lmn[2];
    if (den == 0.0f) return 10000.0f;
    if (den < 0.0f) return 0.0f;
    return std::min(std::max((n_dot_hv + lmn[0]) / den, 0.0f), 10000.0f);
}
}  // namespace

// Fixed-function lighting, per vertex (xemu vsh-ff.c, (1)): colour material sources 0 material, 1 vertex
// diffuse, 2 vertex specular; lights infinite (1), local (2) and spot (3) from SET_LIGHT_ENABLE_MASK; specular per
// SET_LIGHT_CONTROL (separate specular, local eye, alpha from material specular) and SET_SPECULAR_ENABLE. With
// two-sided lighting (SET_LIGHT_TWO_SIDE_ENABLE) the back colours oB0/oB1 are lit the same way with the negated normal,
// the back light colours, back scene ambient, back material and the back colour-material sources (Q-06).
void Kelvin::ff_lighting(const std::array<Vec4f, kVpInputs>& in, const Vec4f& tp, const Vec4f& tn, VpOutputs* out) {
    VpOutputs& o = *out;
    const Vec4f& dif = in[kAttrDiffuse];
    const Vec4f& spc = in[kAttrSpecular];
    const bool local_eye = (light_control_ & (1u << 16)) != 0;
    float vpeye[3] = {0, 0, 0};
    if (local_eye) {
        const float ew = eye_position_[3] != 0 ? eye_position_[3] : 1.0f, pw = tp.w != 0 ? tp.w : 1.0f;
        vpeye[0] = eye_position_[0] / ew - tp.x / pw;
        vpeye[1] = eye_position_[1] / ew - tp.y / pw;
        vpeye[2] = eye_position_[2] / ew - tp.z / pw;
        norm3(vpeye);
    }
    for (int side = 0; side < (two_side_ ? 2 : 1); ++side) {
        const bool back = side == 1;
        const unsigned shift = back ? 8 : 0;
        const unsigned emission_src = (color_material_ >> shift) & 3, ambient_src = (color_material_ >> (shift + 2)) & 3,
                       diffuse_src = (color_material_ >> (shift + 4)) & 3, specular_src = (color_material_ >> (shift + 6)) & 3;
        const std::array<float, 3>& scene = back ? back_scene_ambient_ : scene_ambient_;
        const std::array<float, 3>& memis = back ? back_material_emission_ : material_emission_;
        const float* lmn = back ? specular_params_back_.data() : specular_params_.data();
        auto vcol = [&](unsigned src, int c) { return src == 1 ? comp(dif, c) : src == 2 ? comp(spc, c) : 1.0f; };
        const float alpha = diffuse_src == 0 ? (back ? back_material_alpha_ : material_alpha_) : diffuse_src == 2 ? spc.w : dif.w;
        float d0[3], d1[3] = {0, 0, 0};
        for (int c = 0; c < 3; ++c) {
            if (emission_src == 0 || ambient_src == 0) {
                d0[c] = scene[static_cast<std::size_t>(c)];
                const unsigned added = emission_src != 0 ? emission_src : ambient_src;
                if (added != 0) d0[c] += vcol(added, c) * memis[static_cast<std::size_t>(c)];
            } else {
                d0[c] = vcol(emission_src, c) + vcol(ambient_src, c) * memis[static_cast<std::size_t>(c)];
            }
        }
        const float sgn = back ? -1.0f : 1.0f;
        const float n[3] = {sgn * tn.x, sgn * tn.y, sgn * tn.z};
        for (int i = 0; i < 8; ++i) {
            const unsigned type = (light_mask_ >> (2 * i)) & 3;
            if (!type) continue;
            const Light& L = lights_[static_cast<std::size_t>(i)];
            const std::array<float, 3>& lamb = back ? L.bamb : L.amb;
            const std::array<float, 3>& ldif = back ? L.bdif : L.dif;
            const std::array<float, 3>& lspc = back ? L.bspc : L.spc;
            float atten = 1.0f, vp[3], hv[3];
            if (type == 1) {
                vp[0] = L.dir[0]; vp[1] = L.dir[1]; vp[2] = L.dir[2];
                norm3(vp);
                if (local_eye) {
                    hv[0] = vp[0] + vpeye[0]; hv[1] = vp[1] + vpeye[1]; hv[2] = vp[2] + vpeye[2];
                    norm3(hv);
                } else {
                    hv[0] = L.half[0]; hv[1] = L.half[1]; hv[2] = L.half[2];
                }
            } else {
                const float pw = tp.w != 0 ? tp.w : 1.0f;
                vp[0] = L.pos[0] - tp.x / pw; vp[1] = L.pos[1] - tp.y / pw; vp[2] = L.pos[2] - tp.z / pw;
                const float d = std::sqrt(dot3(vp, vp));
                if (!(d <= L.range)) continue;
                norm3(vp);
                atten = 1.0f / (L.atten[0] + L.atten[1] * d + L.atten[2] * d * d);
                hv[0] = vp[0] + vpeye[0]; hv[1] = vp[1] + vpeye[1]; hv[2] = vp[2] + vpeye[2];
                norm3(hv);
                if (type == 3) {
                    const float s = dot3(L.spot_dir.data(), vp) + L.spot_dir[3];
                    if (s <= 0.0f) {
                        atten = 0.0f;
                    } else if (s < 1.0f) {
                        float sf = 0.0f;
                        if (s > -L.falloff[0]) {
                            const float den = L.falloff[1] * s + L.falloff[2];
                            if (den == 0.0f) sf = 1.0f;
                            else if (den > 0.0f) sf = std::min(std::max((s + L.falloff[0]) / den, 0.0f), 1.0f);
                        }
                        atten *= sf;
                    }
                }
            }
            const float ndvp = std::max(0.0f, dot3(n, vp)), ndhv = std::max(0.0f, dot3(n, hv));
            const float pf = specular_factor(lmn, ndvp, ndhv);
            for (int c = 0; c < 3; ++c) {
                const std::size_t k = static_cast<std::size_t>(c);
                d0[c] += vcol(ambient_src, c) * lamb[k] * atten;
                d0[c] += vcol(diffuse_src, c) * ldif[k] * atten * ndvp;
                d1[c] += vcol(specular_src, c) * lspc[k] * atten * pf;
            }
        }
        Vec4f od0{d0[0], d0[1], d0[2], alpha};
        Vec4f od1{d1[0], d1[1], d1[2], spc.w};
        if (specular_ && !(light_control_ & 1u)) {   // not separate: specular folds into diffuse, D1 passes through
            od0.x += od1.x; od0.y += od1.y; od0.z += od1.z;
            od1 = spc;
        }
        if (specular_ && !(light_control_ & (1u << 17))) od1.w = 1.0f;   // alpha not from material specular
        o.o[back ? kOutB0 : kOutD0] = od0;
        o.o[back ? kOutB1 : kOutD1] = od1;
    }
}

// Fixed-function transform (xemu vsh-ff.c, (1)): eye-space position and normal from model-view 0
// and its inverse (skinning off), texgen (eye/object linear, sphere, reflection, normal map), texture matrices, fog
// distance by NV097_SET_FOG_GEN_MODE, then the composite matrix for the position.
void Kelvin::ff_transform(const std::array<Vec4f, kVpInputs>& in, VpOutputs* out) {
    VpOutputs& o = *out;
    const Vec4f& pos = in[kAttrPosition];
    o.o[kOutD0] = in[kAttrDiffuse];
    o.o[kOutD1] = in[kAttrSpecular];
    // Unlit two-sided: the back colours are black (xemu vsh-ff.c: "not passed through when lighting is disabled").
    o.o[kOutB0] = o.o[kOutB1] = Vec4f{0, 0, 0, 1};
    for (int t = 0; t < 4; ++t) o.o[static_cast<std::size_t>(kOutT0 + t)] = in[static_cast<std::size_t>(kAttrTex0 + t)];
    bool need_eye = lighting_ || skin_mode_ != 0 || (fog_enable_ && (fog_gen_ == 1 || fog_gen_ == 2 || fog_gen_ == 3));
    for (const auto& st : texgen_mode_)
        for (std::uint32_t g : st) need_eye = need_eye || g != 0;
    // Skinning (SET_SKIN_MODE: 1/3/5 = 2/3/4 matrices with the last weight 1 - the others, 2/4/6 = 2/3/4 matrices
    // with their own weights; xemu vsh-ff.c, (1)): eye-space position and normal blended over model-view 0..n-1 and
    // their inverses. The composite matrix then holds the projection only, so oPos comes from the eye position.
    unsigned count = 0;
    bool sum_unity = false;
    switch (skin_mode_) {
    case 1: count = 2; sum_unity = true; break;
    case 2: count = 2; break;
    case 3: count = 3; sum_unity = true; break;
    case 4: count = 3; break;
    case 5: count = 4; sum_unity = true; break;
    case 6: count = 4; break;
    default: break;
    }
    Vec4f tp{0, 0, 0, 0}, tn{0, 0, 0, 0};
    if (need_eye) {
        const Vec4f& nrm = in[kAttrNormal];
        const Vec4f n4{nrm.x, nrm.y, nrm.z, 0.0f};
        if (count == 0) {
            tp = mul(pos, mv_[0]);
            tn = mul(n4, inv_mv_[0]);
        } else {
            const Vec4f& wv = in[kAttrWeight];
            float rest = 1.0f;
            for (unsigned i = 0; i < count; ++i) {
                float w;
                if (sum_unity && i + 1 == count) {
                    w = rest;
                } else {
                    w = comp(wv, static_cast<int>(i));
                    rest -= w;
                }
                const Vec4f a = mul(pos, mv_[i]), b = mul(n4, inv_mv_[i]);
                tp.x += a.x * w; tp.y += a.y * w; tp.z += a.z * w; tp.w += a.w * w;
                tn.x += b.x * w; tn.y += b.y * w; tn.z += b.z * w;
            }
        }
        tn.w = 0;
        if (normalization_) {
            const float l = std::sqrt(tn.x * tn.x + tn.y * tn.y + tn.z * tn.z);
            if (l > 0) { tn.x /= l; tn.y /= l; tn.z /= l; }
        }
    }
    o.o[kOutPos] = ff_position(consts_, count ? tp : pos);
    if (lighting_) ff_lighting(in, tp, tn, &o);
    else if (specular_ && !(light_control_ & (1u << 17))) o.o[kOutD1].w = 1.0f;   // xemu: ignore specular alpha
    if (need_eye) {
        // Reflection of the eye vector: SET_TEXGEN_VIEW_MODEL selects an infinite viewer (eye looks down +z) or a local
        // one (the normalised eye-space position), as xemu vsh-ff.c does; the register resets to the local viewer (1).
        // Lighting's LOCALEYE bit does not apply here.
        Vec4f u{0, 0, 1, 0};
        if (texgen_view_ == 0) {
            const float l = std::sqrt(tp.x * tp.x + tp.y * tp.y + tp.z * tp.z);
            if (l > 0) u = Vec4f{tp.x / l, tp.y / l, tp.z / l, 0};
        }
        const float ud = u.x * tn.x + u.y * tn.y + u.z * tn.z;
        const Vec4f r{u.x - 2 * ud * tn.x, u.y - 2 * ud * tn.y, u.z - 2 * ud * tn.z, 0};
        const float rm = std::sqrt(r.x * r.x + r.y * r.y + (r.z + 1) * (r.z + 1));
        const float inv_m = rm > 0 ? 1.0f / (2.0f * rm) : 0.0f;
        for (int t = 0; t < 4; ++t) {
            Vec4f& oc = o.o[static_cast<std::size_t>(kOutT0 + t)];
            for (int c = 0; c < 4; ++c) {
                const float rc = c == 0 ? r.x : c == 1 ? r.y : r.z, nc = c == 0 ? tn.x : c == 1 ? tn.y : tn.z;
                switch (texgen_mode_[static_cast<std::size_t>(t)][static_cast<std::size_t>(c)]) {
                case 0x2400: set_comp(oc, static_cast<unsigned>(c), dot4v(tex_plane_[t][c], tp)); break;
                case 0x2401: set_comp(oc, static_cast<unsigned>(c), dot4v(tex_plane_[t][c], pos)); break;
                case 0x2402: if (c < 2) set_comp(oc, static_cast<unsigned>(c), rc * inv_m + 0.5f); break;
                case 0x8512: if (c < 3) set_comp(oc, static_cast<unsigned>(c), rc); break;
                case 0x8511: if (c < 3) set_comp(oc, static_cast<unsigned>(c), nc); break;
                default: break;
                }
            }
        }
        if (fog_enable_) {
            float d = 0;
            switch (fog_gen_) {
            case 1: d = std::sqrt(tp.x * tp.x + tp.y * tp.y + tp.z * tp.z); break;
            case 2: d = fog_plane_.x * tp.x + fog_plane_.y * tp.y + fog_plane_.z * tp.z + fog_plane_.w; break;
            case 3: d = std::fabs(fog_plane_.x * tp.x + fog_plane_.y * tp.y + fog_plane_.z * tp.z + fog_plane_.w); break;
            default: break;
            }
            o.o[kOutFog].x = fog_factor(d);
        }
    }
    if (fog_enable_ && !(fog_gen_ == 1 || fog_gen_ == 2 || fog_gen_ == 3)) {
        // Specular alpha (0) or the fog coordinate attribute (6).
        const float d = fog_gen_ == 0 ? std::min(std::max(in[kAttrSpecular].w, 0.0f), 1.0f) : in[kAttrFog].x;
        o.o[kOutFog].x = fog_factor(d);
    } else if (!fog_enable_) {
        o.o[kOutFog].x = 1.0f;
    }
    for (int t = 0; t < 4; ++t)
        if (tex_mat_enable_[static_cast<std::size_t>(t)])
            o.o[static_cast<std::size_t>(kOutT0 + t)] = mul(o.o[static_cast<std::size_t>(kOutT0 + t)], tex_mat_[static_cast<std::size_t>(t)]);
}

void Kelvin::count_draw_kind(const std::vector<NvVertex>& v, const CombinerConfig& cfg) {
    if (exec_mode_ == 2) {
        ++st_.draws_vp;
    } else {
        ++st_.draws_ff;
        if (lighting_) ++st_.draws_ff_lit;
    }
    for (const Attr& a : attr_)
        if (a.count && attr_bytes(a.type, a.count) == 0) {
            ++st_.draws_bad_attr;
            break;
        }
    if (!fog_enable_) return;
    ++st_.draws_fog;
    unsigned mi = 6;
    switch (fog_mode_) {
    case 0x2601: mi = 0; break;
    case 0x800: mi = 1; break;
    case 0x801: mi = 2; break;
    case 0x802: mi = 3; break;
    case 0x803: mi = 4; break;
    case 0x804: mi = 5; break;
    default: break;
    }
    ++st_.fog_mode_draws[mi];
    ++st_.fog_gen_draws[fog_gen_ < 7 ? fog_gen_ : 7];
    bool out = !v.empty();   // GPU path (ADR 0028): no CPU vertices, not counted
    for (const NvVertex& x : v) out = out && x.fog < 1.0f / 64;
    if (out) ++st_.draws_fogged_out;
    const FinalStage& f = cfg.fin;
    for (const Input* in : {&f.a, &f.b, &f.c, &f.d, &f.e, &f.f, &f.g})
        if (in->reg == Reg::Fog) {
            ++st_.draws_fog_final;
            break;
        }
}

namespace {
inline std::uint32_t f2u(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }
}  // namespace

// The GPU path's state block (layout: nv_renderer.hpp, kNvFfStateWords). Mirrors what ff_transform, ff_lighting and
// transform() read.
void Kelvin::ff_gpu_state(NvFfDraw* d, unsigned groups) const {
    std::array<std::uint32_t, kNvFfStateWords>& w = d->state;
    auto f4 = [&](int at, float a, float b, float c, float e) {
        w[static_cast<std::size_t>(at)] = f2u(a);
        w[static_cast<std::size_t>(at + 1)] = f2u(b);
        w[static_cast<std::size_t>(at + 2)] = f2u(c);
        w[static_cast<std::size_t>(at + 3)] = f2u(e);
    };
    auto v4 = [&](int at, const Vec4f& v) { f4(at, v.x, v.y, v.z, v.w); };
    auto m16 = [&](int at, const std::array<float, 16>& m) {
        for (int i = 0; i < 16; ++i) w[static_cast<std::size_t>(at + i)] = f2u(m[static_cast<std::size_t>(i)]);
    };
    if (groups & (kFfMisc | kFfTexgen)) {
    bool texgen = false;
    for (const auto& st : texgen_mode_)
        for (std::uint32_t g : st) texgen = texgen || g != 0;
    unsigned texmat = 0;
    for (int t = 0; t < 4; ++t) texmat |= tex_mat_enable_[static_cast<std::size_t>(t)] ? 1u << t : 0u;
    w[0] = color_material_;
    w[1] = light_mask_;
    w[2] = light_control_;
    w[3] = (lighting_ ? 1u : 0u) | (specular_ ? 2u : 0u) | (normalization_ ? 4u : 0u) | (texgen_view_ ? 8u : 0u);
    w[4] = fog_enable_ ? 1u : 0u;
    w[5] = fog_mode_;
    w[6] = fog_gen_;
    w[7] = skin_mode_ <= 6 ? skin_mode_ : 0u;
    w[8] = texmat;
    w[9] = texgen ? 1u : 0u;
    w[10] = w[11] = 0;
    const NvSurface s = surface();
    f4(12, static_cast<float>(s.w), static_cast<float>(s.h), clip_max_ > 0 ? clip_max_ : 1.0f, 0.0f);
    d->variant.lit = lighting_ ? 1 : 0;
    d->variant.skin = static_cast<std::uint8_t>(w[7]);
    d->variant.texgen = (texgen || texmat) ? 1 : 0;
    d->variant.fog = fog_enable_ ? 1 : 0;
    }
    if (groups & kFfConst)
        for (int r = 0; r < 4; ++r) v4(16 + 4 * r, consts_[static_cast<std::size_t>(r)]);
    if (groups & kFfMisc) {
    v4(32, consts_[59]);
    f4(36, fog_params_[0], fog_params_[1], fog_params_[2], 0.0f);
    v4(40, fog_plane_);
    f4(44, material_emission_[0], material_emission_[1], material_emission_[2], material_alpha_);
    f4(48, scene_ambient_[0], scene_ambient_[1], scene_ambient_[2], 0.0f);
    f4(52, eye_position_[0], eye_position_[1], eye_position_[2], eye_position_[3]);
    f4(56, specular_params_[0], specular_params_[1], specular_params_[2], 0.0f);
    }
    if (groups & kFfAttr)
        for (int i = 0; i < 16; ++i) v4(60 + 4 * i, attr_[static_cast<std::size_t>(i)].inline_value);
    for (int m = 0; m < 4; ++m) {
        if (groups & kFfMv) m16(124 + 16 * m, mv_[static_cast<std::size_t>(m)]);
        if (groups & kFfInvMv) m16(188 + 16 * m, inv_mv_[static_cast<std::size_t>(m)]);
        if (groups & kFfTexMat) m16(252 + 16 * m, tex_mat_[static_cast<std::size_t>(m)]);
    }
    if (groups & kFfTexgen)
    for (int t = 0; t < 4; ++t)
        for (int c = 0; c < 4; ++c) {
            w[static_cast<std::size_t>(316 + 4 * t + c)] = texgen_mode_[static_cast<std::size_t>(t)][static_cast<std::size_t>(c)];
            v4(332 + 16 * t + 4 * c, tex_plane_[static_cast<std::size_t>(t)][static_cast<std::size_t>(c)]);
        }
    if (groups & kFfLights)
    for (int i = 0; i < 8; ++i) {
        const Light& L = lights_[static_cast<std::size_t>(i)];
        const int b = 396 + 36 * i;
        f4(b, L.amb[0], L.amb[1], L.amb[2], L.range);
        f4(b + 4, L.dif[0], L.dif[1], L.dif[2], 0.0f);
        f4(b + 8, L.spc[0], L.spc[1], L.spc[2], 0.0f);
        f4(b + 12, L.half[0], L.half[1], L.half[2], 0.0f);
        f4(b + 16, L.dir[0], L.dir[1], L.dir[2], 0.0f);
        f4(b + 20, L.pos[0], L.pos[1], L.pos[2], 0.0f);
        f4(b + 24, L.atten[0], L.atten[1], L.atten[2], 0.0f);
        f4(b + 28, L.falloff[0], L.falloff[1], L.falloff[2], 0.0f);
        f4(b + 32, L.spot_dir[0], L.spot_dir[1], L.spot_dir[2], L.spot_dir[3]);
    }
}

// NGB_PGRAPH_KELVIN_DIRTY=0 rebuilds the whole block every draw; =verify rebuilds it too and counts a difference from
// the diffed block as an unsupported feature (the A/B check that no method writing an input lacks its group mark).
void Kelvin::ff_gpu_state_diffed(NvFfDraw* d) {
    static const int mode = [] {
        const char* e = std::getenv("NGB_PGRAPH_KELVIN_DIRTY");
        return e && e[0] == '0' ? 0 : e && std::strcmp(e, "verify") == 0 ? 2 : 1;
    }();
    ff_gpu_state(d, mode == 0 ? unsigned(kFfAll) : ff_dirty_);
    ff_dirty_ = 0;
    if (mode == 2) {
        NvFfDraw full;
        ff_gpu_state(&full, kFfAll);
        if (full.state != d->state || full.variant.lit != d->variant.lit || full.variant.skin != d->variant.skin ||
            full.variant.texgen != d->variant.texgen || full.variant.fog != d->variant.fog) {
            feature("FF state dirty-bit mismatch (verify)");
            d->state = full.state;
            d->variant = full.variant;
        }
    }
}

// Attribute streams for the GPU path, read in place: an inline array (gidx null: vertex k is the k-th packed vertex)
// or vertex arrays (gidx: the guest index of each position; the streams start at the lowest index and `vid` receives
// each position's index from there). False when an attribute type is not decoded, memory is not mapped, or the
// indices are too sparse to upload their span.
bool Kelvin::ff_gpu_prepare(std::size_t n, const std::vector<std::uint32_t>* gidx, bool contiguous,
                            std::vector<std::uint32_t>* vid, std::array<NvFfAttr, 16>* attr, std::uint32_t* vertices,
                            std::uint32_t* base) {
    for (const Attr& a : attr_)
        if (a.count && attr_bytes(a.type, a.count) == 0) return false;
    if (vid) vid->clear();
    *base = 0;
    if (!gidx) {
        unsigned vsize = 0;
        for (const Attr& a : attr_) vsize += a.count ? attr_bytes(a.type, a.count) : 0;
        vsize = (vsize + 3) / 4;
        const std::uint8_t* base = reinterpret_cast<const std::uint8_t*>(inline_array_.data());
        const std::uint32_t total = static_cast<std::uint32_t>(inline_array_.size() * 4);
        unsigned off = 0;
        for (int i = 0; i < kVpInputs; ++i) {
            const Attr& a = attr_[static_cast<std::size_t>(i)];
            NvFfAttr& o = (*attr)[static_cast<std::size_t>(i)];
            o = NvFfAttr{};
            if (!a.count) continue;
            o.data = base + off;
            o.bytes = total - off;
            o.stride = vsize * 4;
            o.type = static_cast<std::uint8_t>(a.type);
            o.count = static_cast<std::uint8_t>(a.count);
            off += attr_bytes(a.type, a.count);
        }
        *vertices = static_cast<std::uint32_t>(n);
        return true;
    }
    if (!mem_ || gidx->empty()) return false;
    // A run of consecutive indices (DRAW_ARRAYS ranges that follow each other) is its own span: each position is
    // vertex k of it, so `vid` stays empty (the identity) and nothing is scanned.
    std::uint32_t lo, hi;
    if (contiguous) {
        lo = gidx->front();
        hi = gidx->back();
    } else {
        vtx::minmax(gidx->data(), gidx->size(), &lo, &hi);
    }
    const std::uint64_t span = std::uint64_t(hi) - lo + 1;
    if (span > 4 * std::uint64_t(n) + 1024) return false;
    for (int i = 0; i < kVpInputs; ++i) {
        const Attr& a = attr_[static_cast<std::size_t>(i)];
        NvFfAttr& o = (*attr)[static_cast<std::size_t>(i)];
        o = NvFfAttr{};
        if (!a.count) continue;
        const std::uint64_t len = (span - 1) * a.stride + attr_bytes(a.type, a.count);
        if (len > (64u << 20)) return false;
        const std::uint8_t* p = mem_->map(a.dma_b ? dma_vtx_b_ : dma_vtx_a_, a.offset + lo * a.stride,
                                          static_cast<std::uint32_t>(len));
        if (!p) return false;
        o.data = p;
        o.bytes = static_cast<std::uint32_t>(len);
        o.stride = a.stride;
        o.type = static_cast<std::uint8_t>(a.type);
        o.count = static_cast<std::uint8_t>(a.count);
    }
    *base = lo;
    if (!contiguous && vid) {
        vid->resize(gidx->size());
        vtx::rebase(gidx->data(), gidx->size(), lo, vid->data());
    }
    *vertices = static_cast<std::uint32_t>(span);
    return true;
}

// The VP shader's state block (layout: nv_renderer.hpp, kNvVpStateWords) and program. Mirrors what vp_run and
// transform()'s VP branch read.
void Kelvin::vp_gpu_state(NvVpDraw* d) {
    static_assert(sizeof(program_) == kNvVpProgramWords * 4, "program words are contiguous");
    static_assert(kNvVpProgramWords == kVpMaxInstructions * 4 && kNvVpStateWords == kNvVpHeaderWords + kVpConstants * 4,
                  "VP block layout");
    std::array<std::uint32_t, kNvVpStateWords>& w = d->state;
    auto f4 = [&](int at, float a, float b, float c, float e) {
        w[static_cast<std::size_t>(at)] = f2u(a);
        w[static_cast<std::size_t>(at + 1)] = f2u(b);
        w[static_cast<std::size_t>(at + 2)] = f2u(c);
        w[static_cast<std::size_t>(at + 3)] = f2u(e);
    };
    w[0] = prog_start_;
    w[1] = (fog_enable_ ? 1u : 0u) | (specular_ ? 2u : 0u);
    w[2] = fog_mode_;
    w[3] = 0;
    const NvSurface s = surface();
    f4(4, static_cast<float>(s.w), static_cast<float>(s.h), clip_max_ > 0 ? clip_max_ : 1.0f, 0.0f);
    f4(8, fog_params_[0], fog_params_[1], fog_params_[2], 0.0f);
    for (int i = 0; i < 16; ++i) {
        const Vec4f& v = attr_[static_cast<std::size_t>(i)].inline_value;
        f4(12 + 4 * i, v.x, v.y, v.z, v.w);
    }
    // Dirty bits (ADR 0041, as the combiner's): the constants are copied and given a new generation only after a
    // method changed one (transform constants, composite matrix, viewport offset or scale) or a reset; the program is
    // hashed only after a program word changed. NGB_PGRAPH_KELVIN_DIRTY=0 copies every draw with generation and hash 0
    // (the renderer then compares the words).
    static const bool dirty_bits = [] { const char* e = std::getenv("NGB_PGRAPH_KELVIN_DIRTY"); return !(e && e[0] == '0'); }();
    if (!dirty_bits || vp_const_dirty_) {
        for (int c = 0; c < kVpConstants; ++c) {
            const Vec4f& v = consts_[static_cast<std::size_t>(c)];
            f4(kNvVpHeaderWords + 4 * c, v.x, v.y, v.z, v.w);
        }
        static std::atomic<std::uint64_t> next_gen{0};   // unique across Kelvin instances sharing a renderer
        vp_const_gen_ = dirty_bits ? next_gen.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
        vp_const_dirty_ = false;
    }
    if (!dirty_bits || vp_prog_dirty_) {
        vp_prog_hash_ = dirty_bits ? (hash64_fast(program_.data(), sizeof(program_)) | 1u) : 0;   // never 0 (= unknown)
        vp_prog_dirty_ = false;
    }
    d->program = program_[0].data();
    d->program_hash = vp_prog_hash_;
    d->const_gen = vp_const_gen_;
}

// G5a (shadow_pcf_size.hpp, opt-in): a draw with a filtered shadow-map stage whose screen box, estimated from its
// transformed vertices (CPU draws) or the CPU transform of up to kShadowPcfSizeSamples of them (GPU draws), covers
// fewer than shadow_pcf_min_px_ surface pixels. Near draws (a vertex at or behind the eye) and draws whose vertices
// cannot be read here (immediate/inline data on the GPU path) are never small.
bool Kelvin::shadow_draw_small(const NvDrawState& ds, bool on_gpu, const std::vector<NvVertex>& v,
                               const std::vector<std::uint32_t>* garr, std::size_t n) {
    bool shadow = false;
    for (const NvTexStage& t : ds.stages) shadow = shadow || (t.mode == NvTexMode::Shadow && t.mag_linear);
    if (!shadow) return false;
    const NvSurface s = surface();
    ScreenBox box(s.w, s.h);
    if (!on_gpu) {
        for (const NvVertex& x : v) {
            box.add(x.pos);
            if (box.near()) return false;
        }
    } else {
        if (!garr || garr->empty()) return false;
        const std::size_t samples = std::min<std::size_t>(kShadowPcfSizeSamples, std::min(n, garr->size()));
        std::array<Vec4f, kVpInputs> in;
        NvVertex o;
        for (std::size_t k = 0; k < samples; ++k) {
            if (!fetch_array_vertex((*garr)[sample_at(k, samples, garr->size())], &in)) return false;
            transform(in, &o);
            box.add(o.pos);
            if (box.near()) return false;
        }
    }
    return box.small(shadow_pcf_min_px_);
}

void Kelvin::draw_end() {
    ngb::prof::RenderScope vertex_phase(ngb::prof::kVertex);
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    // Vertex source and count: an inline array, vertex arrays (indices or DRAW_ARRAYS ranges), or immediate vertices.
    enum { kInline, kArrays, kImmediate } src = kImmediate;
    unsigned vsize = 0;
    std::size_t n = 0;
    std::vector<std::uint32_t>& gidx = gidx_scratch_;
    const std::vector<std::uint32_t>* garr = nullptr;   // vertex arrays: the guest index of each position
    bool gcontig = false;                               // ... and they are consecutive (one DRAW_ARRAYS run)
    if (!inline_array_.empty()) {
        // Inline array: enabled attributes packed in slot order, tightly (pgraph renderers, (U)).
        src = kInline;
        for (const Attr& a : attr_) vsize += a.count ? attr_bytes(a.type, a.count) : 0;
        vsize = (vsize + 3) / 4;  // words
        n = vsize ? inline_array_.size() / vsize : 0;
    } else if (!elements_.empty() || !ranges_.empty()) {
        src = kArrays;
        if (!elements_.empty()) {
            garr = &elements_;
        } else {
            std::size_t total = 0;
            for (const auto& r : ranges_) total += r.second;
            gidx.resize(total);
            std::uint32_t* g = gidx.data();
            gcontig = true;
            for (const auto& r : ranges_) {
                gcontig = gcontig && (g == gidx.data() || r.first == g[-1] + 1);
                for (std::uint32_t i = 0; i < r.second; ++i) g[i] = r.first + i;
                g += r.second;
            }
            garr = &gidx;
        }
        n = garr->size();
    } else {
        n = immediate_.size();
    }
    if (n == 0) return;
    if (prim_ < kTriangles || prim_ > kPolygon) {
        ++st_.skipped_prims;
        feature("points and lines");
        return;
    }
    // Fixed function (ADR 0028) and vertex programs (amendment 4) on the GPU when the renderer has the path; the CPU
    // transform otherwise, and for immediate mode, two-sided lighting (back colours are chosen per triangle here) and
    // traced draws (whose log line shows a transformed vertex).
    NvFfDraw& ffd = ff_scratch_;
    NvVpDraw& vpd = vp_scratch_;
    std::vector<std::uint32_t>& vid = vid_scratch_;
    // Renderers that write their own indices (index_gen) get the guest indices and the span base instead of a list.
    const bool gen = r_->index_gen();
    std::uint32_t gbase = 0;
    const bool raw_ok = src != kImmediate && trace_draws_ == 0 && !two_side_ && guard_clip_ == 0.0f;
    const bool gpu_vp = raw_ok && exec_mode_ == 2 && r_->gpu_vp() &&
                        ff_gpu_prepare(n, src == kArrays ? garr : nullptr, gcontig, gen ? nullptr : &vid, &vpd.attr,
                                       &vpd.vertices, &gbase);
    // NGB_PGRAPH_CPU_SKIN (transform_ab.hpp, opt-in): skinned FF draws take the CPU transform.
    const bool gpu = raw_ok && exec_mode_ != 2 && r_->gpu_ff() && !(cpu_skin_ && skin_mode_ != 0) &&
                     ff_gpu_prepare(n, src == kArrays ? garr : nullptr, gcontig, gen ? nullptr : &vid, &ffd.attr,
                                    &ffd.vertices, &gbase);
    const bool on_gpu = gpu || gpu_vp;
    std::vector<NvVertex>& v = v_scratch_;   // reused across draws: no allocation per draw once warmed up
    if (gpu) {
        v.clear();
        ff_gpu_state_diffed(&ffd);
    } else if (gpu_vp) {
        v.clear();
        vp_gpu_state(&vpd);
    } else {
        std::vector<std::array<Vec4f, kVpInputs>> in;
        if (src == kInline) {
            const std::uint8_t* base = reinterpret_cast<const std::uint8_t*>(inline_array_.data());
            in.resize(n);
            for (std::size_t k = 0; k < n; ++k) {
                std::array<Vec4f, kVpInputs>& vv = in[k];
                unsigned off = 0;
                for (int i = 0; i < kVpInputs; ++i) {
                    const Attr& a = attr_[static_cast<std::size_t>(i)];
                    if (!a.count) { vv[static_cast<std::size_t>(i)] = a.inline_value; continue; }
                    vv[static_cast<std::size_t>(i)] = decode_attr(a.type, a.count, base + k * vsize * 4 + off);
                    off += attr_bytes(a.type, a.count);
                }
            }
        } else if (src == kArrays) {
            in.resize(n);
            for (std::size_t i = 0; i < n; ++i)
                if (!fetch_array_vertex((*garr)[i], &in[i])) ++st_.vertex_fetch_failures;
        } else {
            in = immediate_;
        }
        v.resize(n);
        if (two_side_) back_scratch_.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            transform(in[i], &v[i]);
            if (two_side_) {
                const Vec4f& b0 = last_b0_;
                const Vec4f& b1 = last_b1_;
                back_scratch_[i] = {b0.x, b0.y, b0.z, b0.w, b1.x, b1.y, b1.z, b1.w};
            }
        }
    }
    st_.vertices += n;
    const auto t1 = clk::now();
    st_.transform_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    std::vector<std::uint32_t>& idx = idx_scratch_;
    if (flat_shade_) feature("flat shading (drawn smooth)");
    // Triangle list (src/gfx/vtx_index.hpp). GPU draws map each position to its vertex of the uploaded span here, in
    // the same pass (vid empty = the identity); CPU draws index the transformed vertices directly. A renderer with
    // index_gen builds the list itself into its index buffer from `ig` (the same list: guest index - span base).
    NvIndexGen ig;
    const bool use_gen = on_gpu && gen;
    if (use_gen) {
        ig.prim = prim_;
        ig.n = n;
        ig.count = vtx::tri_list_size(prim_, n);
        ig.gidx = src == kArrays && !gcontig ? garr->data() : nullptr;
        ig.base = gbase;
        idx.clear();
    } else {
        idx.resize(vtx::tri_list_size(prim_, n));
        idx.resize(vtx::tri_list(prim_, n, on_gpu && !vid.empty() ? vid.data() : nullptr, idx.data()));
    }
    const std::size_t icount = use_gen ? ig.count : idx.size();
    if (icount == 0) return;
    if (two_side_ && !on_gpu) {
        // Two-sided colour (xemu psh.c: gl_FrontFacing ? vtxD : vtxB): back-facing triangles take the back colours. A
        // vertex shared with front-facing triangles is copied once with its back colours. Facing is the sign of the
        // homogeneous determinant, which survives clipping and matches the renderers' winding test.
        back_dup_.assign(v.size(), -1);
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
            const NvVertex& a = v[idx[t]];
            const NvVertex& b = v[idx[t + 1]];
            const NvVertex& c = v[idx[t + 2]];
            const double det = double(a.pos[0]) * (double(b.pos[1]) * c.pos[3] - double(b.pos[3]) * c.pos[1]) -
                               double(a.pos[1]) * (double(b.pos[0]) * c.pos[3] - double(b.pos[3]) * c.pos[0]) +
                               double(a.pos[3]) * (double(b.pos[0]) * c.pos[1] - double(b.pos[1]) * c.pos[0]);
            if (det == 0 || !std::isfinite(det)) continue;
            const bool front = raster_.front_ccw ? det < 0 : det > 0;
            if (front) continue;
            for (int k = 0; k < 3; ++k) {
                std::uint32_t& vi = idx[t + static_cast<std::size_t>(k)];
                if (back_dup_[vi] < 0) {
                    back_dup_[vi] = static_cast<std::int32_t>(v.size());
                    NvVertex nv = v[vi];
                    const std::array<float, 8>& bk = back_scratch_[vi];
                    std::memcpy(nv.v0, bk.data(), sizeof nv.v0);
                    std::memcpy(nv.v1, bk.data() + 4, sizeof nv.v1);
                    v.push_back(nv);
                }
                vi = static_cast<std::uint32_t>(back_dup_[vi]);
            }
        }
    }
    ++st_.draws;
    st_.triangles += icount / 3;
    const auto t2 = clk::now();
    // Draw state (combiner, texture and render-target stages) is the profiler's "state" phase, not "vertex".
    const NvDrawState& ds = [&]() -> const NvDrawState& {
        ngb::prof::RenderScope state_phase(ngb::prof::kState);
        const NvDrawState& d = draw_state();
        count_draw_kind(v, d.combiner);
        return d;
    }();
    const auto t3 = clk::now();
    st_.state_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t2).count());
    // G5a (opt-in NGB_PGRAPH_SHADOW_PCF_MIN_PX): a small or far shadow draw goes out with its shadow stages marked
    // pcf_small (one compare). Off, the renderer gets ds itself.
    const NvDrawState* dsp = &ds;
    if (shadow_pcf_min_px_ > 0 && shadow_draw_small(ds, on_gpu, v, src == kArrays ? garr : nullptr, n)) {
        pcf_ds_ = ds;
        for (NvTexStage& t : pcf_ds_.stages) t.pcf_small = t.mode == NvTexMode::Shadow;
        dsp = &pcf_ds_;
        ++st_.shadow_pcf_small;
    }
    const NvDrawState& dsd = *dsp;
    if (trace_draws_ > 0 && log_) {
        --trace_draws_;
        const NvSurface s = surface();
        char b[512];
        const NvVertex& v0v = v[idx[0]];
        std::snprintf(b, sizeof b,
                      "[pgraph] draw %llu: prim=%u verts=%zu mode=%u surf=%dx%d fmt=%u off=%08x v0.pos=(%g,%g,%g,%g) "
                      "v0.d0=(%g,%g,%g,%g) t0=(%g,%g,%g,%g) blend=%d %x/%x mask=%08x stages=%08x tex0=%dx%d fmt=%02x ctl=%08x "
                      "tex0_off=%08x rt=%d pitch=%u zoff=%08x",
                      (unsigned long long)st_.draws, prim_, n, exec_mode_, s.w, s.h, s.color_format, s.color_offset,
                      v0v.pos[0], v0v.pos[1], v0v.pos[2], v0v.pos[3], v0v.v0[0], v0v.v0[1], v0v.v0[2], v0v.v0[3],
                      v0v.t[0][0], v0v.t[0][1], v0v.t[0][2], v0v.t[0][3], ds.blend.enable ? 1 : 0, ds.blend.sfactor, ds.blend.dfactor, ds.color_mask,
                      stage_program_, ds.stages[0].tex ? ds.stages[0].tex->w : 0, ds.stages[0].tex ? ds.stages[0].tex->h : 0,
                      (tex_[0].format >> 8) & 0xFF, combiner_ctl_, tex_[0].offset, ds.stages[0].rt.valid() ? 1 : 0,
                      surf_pitch_, zeta_offset_);
        log_(b);
        log_("[pgraph] combiner: " + to_text(ds.combiner));
    }
    // NGB_PGRAPH_GUARD_CLIP (opt-in): in-front triangles beyond the guard band are clipped here, for every renderer.
    if (guard_clip_ > 0.0f && !on_gpu) st_.guard_clipped += guard_clip(v, idx, guard_clip_);
    note_render_target();
    note_zeta(true);
    ngb::prof::RenderScope record_phase(ngb::prof::kRecord);
    if (gpu_vp) {
        ++st_.draws_vp_gpu;
        st_.vp_gpu_vertices += n;
        vpd.idx = use_gen ? nullptr : &idx;
        vpd.gen = ig;
        if (clip_regions_.empty()) {
            r_->draw_vp(surface(), dsd, vpd);
        } else {
            NvDrawState part = dsd;
            for (const IRect& rg : clip_regions_) { part.scissor = rg; r_->draw_vp(surface(), part, vpd); }
            st_.window_clip_splits += clip_regions_.size();
        }
    } else if (gpu) {
        ++st_.draws_ff_gpu;
        for (const NvFfAttr& a : ffd.attr) st_.ff_gpu_attr_bytes += a.count ? a.bytes : 0;
        ffd.idx = use_gen ? nullptr : &idx;
        ffd.gen = ig;
        if (clip_regions_.empty()) {
            r_->draw_ff(surface(), dsd, ffd);
        } else {
            NvDrawState part = dsd;
            for (const IRect& rg : clip_regions_) { part.scissor = rg; r_->draw_ff(surface(), part, ffd); }
            st_.window_clip_splits += clip_regions_.size();
            st_.draws_ff_gpu += clip_regions_.size() - 1;   // one counted above; each renderer call is one FF draw
        }
    } else if (clip_regions_.empty()) {
        r_->draw_indexed(surface(), dsd, v, idx);
    } else {
        NvDrawState part = dsd;
        for (const IRect& rg : clip_regions_) { part.scissor = rg; r_->draw_indexed(surface(), part, v, idx); }
        st_.window_clip_splits += clip_regions_.size();
    }
    st_.renderer_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now() - t3).count());
}

namespace {
// Methods that act instead of setting state, or whose state capture_state() emits from the decoded values.
bool capture_skips(std::uint32_t m) {
    auto in = [m](std::uint32_t lo, std::uint32_t hi) { return m >= lo && m <= hi; };
    return in(0x0100, 0x013C) ||   // NOP, WAIT_FOR_IDLE, flips
           in(0x02C0, 0x02FC) ||   // window clips (a write fills the later slots): emitted from the decoded arrays
           in(0x0B00, 0x0BFC) ||   // transform program and constant data (cursor writes): emitted from the arrays
           in(0x1500, 0x169C) ||   // immediate named attributes (a position finishes a vertex)
           in(0x17C8, 0x17D4) ||   // report / zpass counters
           in(0x17FC, 0x181C) ||   // BEGIN_END, ARRAY_ELEMENT16/32, DRAW_ARRAYS, INLINE_ARRAY
           in(0x1880, 0x1A7C) ||   // immediate VERTEX_DATA (attribute 0 finishes a vertex)
           in(0x1D6C, 0x1D70) ||   // semaphore
           m == 0x1D94 ||          // CLEAR_SURFACE
           in(0x1E9C, 0x1EA4);     // program / constant cursors: emitted last
}
std::uint32_t f_bits(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}
}  // namespace

void Kelvin::capture_state(std::vector<std::pair<std::uint32_t, std::uint32_t>>* out) const {
    out->clear();
    out->emplace_back(0x0000u, raw_set_[0] ? raw_[0] : 0x97u);   // SET_OBJECT
    for (std::uint32_t i = 1; i < raw_.size(); ++i)
        if (raw_set_[i] && !capture_skips(i << 2)) out->emplace_back(i << 2, raw_[i]);
    for (std::uint32_t i = 0; i < 8; ++i) {   // ascending: slot i's write fills i..7, the next one overrides
        out->emplace_back(M_WINDOW_CLIP_H + 4 * i, window_clip_h_[i]);
        out->emplace_back(M_WINDOW_CLIP_V + 4 * i, window_clip_v_[i]);
    }
    for (std::uint32_t a = 1; a < 16; ++a) {   // current values (attribute 0 would emit a vertex)
        const Vec4f& v = attr_[a].inline_value;
        const float c[4] = {v.x, v.y, v.z, v.w};
        for (std::uint32_t k = 0; k < 4; ++k) out->emplace_back(M_VERTEX_DATA4F + 16 * a + 4 * k, f_bits(c[k]));
    }
    out->emplace_back(M_TRANSFORM_PROGRAM_LOAD, 0u);
    for (std::uint32_t i = 0; i < program_.size(); ++i)
        for (std::uint32_t k = 0; k < 4; ++k) out->emplace_back(M_TRANSFORM_PROGRAM + 4 * ((4 * i + k) % 32), program_[i][k]);
    out->emplace_back(M_TRANSFORM_CONSTANT_LOAD, 0u);
    for (std::uint32_t i = 0; i < consts_.size(); ++i) {
        const Vec4f& v = consts_[i];
        const float c[4] = {v.x, v.y, v.z, v.w};
        for (std::uint32_t k = 0; k < 4; ++k) out->emplace_back(M_TRANSFORM_CONSTANT + 4 * ((4 * i + k) % 32), f_bits(c[k]));
    }
    out->emplace_back(M_TRANSFORM_PROGRAM_LOAD, prog_load_);
    out->emplace_back(M_TRANSFORM_PROGRAM_START, prog_start_);
    out->emplace_back(M_TRANSFORM_CONSTANT_LOAD, const_load_);
}

}  // namespace ngb::gfx
