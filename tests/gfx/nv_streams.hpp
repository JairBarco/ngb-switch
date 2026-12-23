// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic Kelvin method streams (written by us, no game data) for the first renderer slice (ADR 0025): a clear,
// a vertex-program triangle from an inline array, and textured quads from a vertex buffer and an index list. Used by
// tests/gfx/test_kelvin.cpp (CPU reference, goldens) and tests/pgraph/test_vk_renderer.cpp (Vulkan vs goldens).
#pragma once
#include "../../src/gfx/hash.hpp"
#include "../../src/gfx/kelvin.hpp"
#include "../../src/gfx/nv_texture.hpp"
#include "../../src/gfx/nv_vertex_program.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace ngbt_nv {

// Flat synthetic guest RAM: every DMA object maps the same buffer with base 0.
struct FakeRam final : ngb::gfx::NvMemory {
    std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(1u << 16, 0);
    const std::uint8_t* map(std::uint32_t, std::uint32_t off, std::uint32_t len) override {
        if (off > bytes.size() || len > bytes.size() - off) return nullptr;
        return bytes.data() + off;
    }
    void put32(std::uint32_t off, std::uint32_t v) { std::memcpy(&bytes[off], &v, 4); }
    void putf(std::uint32_t off, float f) { std::memcpy(&bytes[off], &f, 4); }
};

struct Stream {
    std::string name;
    // False for scenes whose content is deliberately high-frequency (per-pixel gradients, sub-pixel skinned edges):
    // the 2x box-downscale and MSAA checks budget only a few edge pixels against the 1x goldens.
    bool scale_check = true;
    // Shadow-map stages (Kelvin::ShadowPolicy): set explicitly so the goldens never depend on NGB_PGRAPH_SHADOWS.
    bool shadows_lit = false;
    bool shadows_map = false;   // NGB_PGRAPH_SHADOWS=map (wins over shadows_lit)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m;  // method, param (class 0x97)
    FakeRam ram;
    void op(std::uint32_t method, std::uint32_t param) { m.emplace_back(method, param); }
    void opf(std::uint32_t method, float f) { std::uint32_t v; std::memcpy(&v, &f, 4); op(method, v); }
};

constexpr int kW = 64, kH = 48;

inline void surface_setup(Stream& s, std::uint32_t color_offset) {
    s.op(0x0194, 0x1000);                                   // SET_CONTEXT_DMA_COLOR (instance)
    s.op(0x0200, static_cast<std::uint32_t>(kW) << 16);     // clip x = 0, width
    s.op(0x0204, static_cast<std::uint32_t>(kH) << 16);     // clip y = 0, height
    s.op(0x0208, 0x08 | (1u << 8));                         // A8R8G8B8, pitch type
    s.op(0x020C, kW * 4);
    s.op(0x0210, color_offset);
    s.opf(0x0398, 16777215.0f);                             // clip max (Z24)
}

inline void combiner_final(Stream& s, std::uint32_t cw0, std::uint32_t cw1) {
    s.op(0x1E60, 1);          // one stage, its inputs/outputs zero = writes discarded
    s.op(0x0AC0, 0); s.op(0x1E40, 0); s.op(0x0260, 0); s.op(0x0AA0, 0);
    s.op(0x0288, cw0);
    s.op(0x028C, cw1);
}

inline void clear(Stream& s, std::uint32_t argb, int x0, int y0, int x1i, int y1i, std::uint32_t mask) {
    s.op(0x1D98, static_cast<std::uint32_t>(x0) | static_cast<std::uint32_t>(x1i) << 16);
    s.op(0x1D9C, static_cast<std::uint32_t>(y0) | static_cast<std::uint32_t>(y1i) << 16);
    s.op(0x1D90, argb);
    s.op(0x1D94, mask);
}

inline Stream scene_clear() {
    Stream s;
    s.name = "nv_clear";
    surface_setup(s, 0x0);
    clear(s, 0xFF336699u, 0, 0, kW - 1, kH - 1, 0xF0);
    clear(s, 0x80FFC020u, 8, 16, 39, 31, 0xF0);
    clear(s, 0x00FF0000u, 30, 4, 59, 43, 0x10);  // red channel only
    s.op(0x012C, 0);                             // FLIP_INCREMENT_WRITE
    return s;
}

// MOV oPos, v0; MOV oD0, v3 (final)
inline void vp_passthrough(Stream& s, bool with_tex) {
    using namespace ngb::gfx;
    std::vector<VpInstr> prog;
    VpInstr a;
    a.mac = 1; a.a.mux = 2; a.a.reg = 0; a.out_o = kOutPos; a.o_mask = 0xF;
    prog.push_back(a);
    VpInstr b;
    b.mac = 1; b.a.mux = 2; b.a.reg = 3; b.out_o = kOutD0; b.o_mask = 0xF; b.final = !with_tex;
    prog.push_back(b);
    if (with_tex) {
        VpInstr c;
        c.mac = 1; c.a.mux = 2; c.a.reg = 9; c.out_o = kOutT0; c.o_mask = 0xF; c.final = true;
        prog.push_back(c);
    }
    s.op(0x1E9C, 0);  // program load slot 0
    std::uint32_t n = 0;  // incrementing methods 0x0B00..0x0B7C, as a pushbuffer sends them
    for (const VpInstr& in : prog)
        for (std::uint32_t w : vp_encode(in)) s.op(0x0B00 + 4 * (n++ % 32), w);
    s.op(0x1EA0, 0);  // start
    s.op(0x1E94, 2);  // program mode
}

inline void attr_formats(Stream& s, unsigned pos_count, bool diffuse, unsigned tex_count, unsigned stride) {
    for (unsigned i = 0; i < 16; ++i) {
        std::uint32_t f = 2;  // float, count 0 = disabled
        if (i == 0) f = 2 | pos_count << 4 | stride << 8;
        if (i == 3 && diffuse) f = 0 | 4u << 4 | stride << 8;   // UB_D3D colour
        if (i == 9 && tex_count) f = 2 | tex_count << 4 | stride << 8;
        s.op(0x1760 + 4 * i, f);
    }
}

inline Stream scene_triangle() {
    Stream s;
    s.name = "nv_triangle";
    surface_setup(s, 0x0);
    clear(s, 0xFF101010u, 0, 0, kW - 1, kH - 1, 0xF0);
    vp_passthrough(s, false);
    combiner_final(s, 0x04, 0x14u << 8);  // out = v0, alpha = v0.a
    attr_formats(s, 4, true, 0, 20);
    s.op(0x17FC, 5);  // triangles
    const float pos[3][4] = {{4.0f, 4.0f, 0.0f, 1.0f}, {60.0f, 12.0f, 0.0f, 1.0f}, {20.0f, 44.0f, 0.0f, 1.0f}};
    const std::uint32_t col[3] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu};  // D3DCOLOR ARGB
    for (int v = 0; v < 3; ++v) {
        for (int k = 0; k < 4; ++k) s.opf(0x1818, pos[v][k]);
        s.op(0x1818, col[v]);
    }
    s.op(0x17FC, 0);
    s.op(0x012C, 0);
    return s;
}

// 8x8 swizzled A8R8G8B8 texture (four coloured 4x4 quadrants with a diagonal) at `off`.
inline void put_texture(FakeRam& r, std::uint32_t off) {
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            std::uint32_t c = (x < 4) == (y < 4) ? 0xFFE04030u : 0xFF3050E0u;
            if (x == y) c = 0xFFFFFFFFu;
            r.put32(off + 4 * ngb::gfx::nv_swizzle_offset(x, y, 8, 8), c);
        }
}

inline Stream scene_textured_quad() {
    Stream s;
    s.name = "nv_textured_quad";
    surface_setup(s, 0x0);
    clear(s, 0xFF202830u, 0, 0, kW - 1, kH - 1, 0xF0);
    // Fixed function: composite = identity, viewport offset 0: positions are pixels.
    for (int i = 0; i < 16; ++i) s.opf(0x0680 + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);
    for (int i = 0; i < 4; ++i) s.opf(0x0A20 + 4 * i, 0.0f);
    s.op(0x1E94, 0);
    // Texture stage 0: 8x8 swizzled A8R8G8B8 at 0x8000 in DMA A, nearest, wrap, enabled; mode project2d.
    put_texture(s.ram, 0x8000);
    s.op(0x0184, 0x2000);                                 // SET_CONTEXT_DMA_A
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24);
    s.op(0x1B08, 0x00010101);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B14, 0x01010000);                             // min/mag nearest
    s.op(0x1E70, 1);                                      // stage 0: project2d
    combiner_final(s, (0x08u << 24) | (0x04u << 16), 0x18u << 8);  // A = t0, B = v0 -> t0 * v0; alpha = t0.a
    s.op(0x156C, 0xFFFFFFFFu);                            // diffuse immediate (attribute disabled in arrays)
    // Vertex buffer in DMA vertex A at 0x1000: pos xyzw + uv0 (s, t, 0, 1).
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    s.op(0x1720 + 0, 0x1000);
    s.op(0x1720 + 4 * 9, 0x1000 + 16);
    // Whole pixels per texel, so no pixel centre falls on a texel boundary (nearest-sampling ties differ by GPU).
    const float quad[4][8] = {{6, 6, 0, 1, 0, 0, 0, 1}, {38, 6, 0, 1, 1, 0, 0, 1},
                              {38, 38, 0, 1, 1, 1, 0, 1}, {6, 38, 0, 1, 0, 1, 0, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(0x1000 + 32 * v + 4 * k, quad[v][k]);
    s.op(0x17FC, 8);              // quads
    s.op(0x1810, 0 | 3u << 24);   // DRAW_ARRAYS start 0, count 4
    s.op(0x17FC, 0);
    // Second quad, half transparent, through an index list (ARRAY_ELEMENT16), with texture coordinates x2 (wrap).
    const float quad2[4][8] = {{28, 14, 0, 1, 0, 0, 0, 1}, {60, 14, 0, 1, 2, 0, 0, 1},
                               {60, 46, 0, 1, 2, 2, 0, 1}, {28, 46, 0, 1, 0, 2, 0, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(0x1000 + 32 * (4 + v) + 4 * k, quad2[v][k]);
    s.op(0x156C, 0x80FFFFFFu);
    combiner_final(s, (0x08u << 24) | (0x04u << 16), (0x14u << 8));  // alpha = v0.a
    s.op(0x0304, 1);              // blend on: src alpha, 1 - src alpha
    s.op(0x0344, 0x0302);
    s.op(0x0348, 0x0303);
    s.op(0x0350, 0x8006);
    s.op(0x17FC, 6);              // triangle strip: 4 5 7 6
    s.op(0x1800, 4u | 5u << 16);
    s.op(0x1800, 7u | 6u << 16);
    s.op(0x17FC, 0);
    s.op(0x0304, 0);
    s.op(0x012C, 0);
    return s;
}

// --- Slice 2: depth/stencil, culling, alpha test, near-plane clipping ------------------------------------------------

constexpr float kZr = 16777215.0f;  // clip max for Z24

// Fixed function with composite = identity and viewport offset 0: positions are pixels, z is depth * clip max.
inline void ff_identity(Stream& s) {
    for (int i = 0; i < 16; ++i) s.opf(0x0680 + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);
    for (int i = 0; i < 4; ++i) s.opf(0x0A20 + 4 * i, 0.0f);
    s.op(0x1E94, 0);
}

struct V { float x, y, z, w; std::uint32_t argb; };

// One primitive from an inline array: position xyzw (float) + D3DCOLOR diffuse; out = v0, alpha = v0.a.
inline void prim(Stream& s, unsigned type, const std::vector<V>& vs) {
    attr_formats(s, 4, true, 0, 20);
    s.op(0x17FC, type);
    for (const V& v : vs) {
        s.opf(0x1818, v.x); s.opf(0x1818, v.y); s.opf(0x1818, v.z); s.opf(0x1818, v.w);
        s.op(0x1818, v.argb);
    }
    s.op(0x17FC, 0);
}
inline void rect(Stream& s, float x0, float y0, float x1, float y1, float z, std::uint32_t c) {
    prim(s, 8, {{x0, y0, z, 1, c}, {x1, y0, z, 1, c}, {x1, y1, z, 1, c}, {x0, y1, z, 1, c}});
}

// Z24S8 surface; depth LESS overlap, depth mask off, stencil REPLACE then EQUAL, depth+stencil clear.
inline Stream scene_depth_stencil() {
    Stream s;
    s.name = "nv_depth_stencil";
    surface_setup(s, 0x0);
    s.op(0x0198, 0x1000);                       // SET_CONTEXT_DMA_ZETA
    s.op(0x0208, 0x08 | 2u << 4 | 1u << 8);     // A8R8G8B8, Z24S8, pitch
    s.op(0x0214, 0x40000);                      // zeta offset
    s.op(0x1D8C, 0xFFFFFF00u);                  // depth 1.0, stencil 0
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF3);
    ff_identity(s);
    combiner_final(s, 0x04, 0x14u << 8);
    s.op(0x030C, 1);  // depth test
    s.op(0x0354, 0x201);  // LESS
    s.op(0x035C, 1);
    rect(s, 2, 2, 42, 30, 0.75f * kZr, 0xFF2040E0u);   // far blue
    rect(s, 22, 2, 62, 30, 0.25f * kZr, 0xFFE03020u);  // near red: covers blue where they overlap
    rect(s, 8, 10, 56, 22, 0.5f * kZr, 0xFF20C040u);   // green: over blue, under red
    s.op(0x035C, 0);                                    // depth mask off: this one draws but leaves depth alone
    rect(s, 4, 24, 20, 28, 0.1f * kZr, 0xFFFFFF00u);
    rect(s, 4, 26, 20, 30, 0.6f * kZr, 0xFF00FFFFu);    // still tested against blue (0.75): passes
    s.op(0x035C, 1);
    // Stencil: write 1 in a rectangle with colour writes off, then draw white where stencil == 1.
    s.op(0x030C, 0);
    s.op(0x032C, 1);
    s.op(0x0364, 0x207);  // ALWAYS
    s.op(0x0368, 1);
    s.op(0x036C, 0xFF);
    s.op(0x0360, 0xFF);
    s.op(0x0370, 0x1E00); s.op(0x0374, 0x1E00); s.op(0x0378, 0x1E01);  // keep, keep, replace
    s.op(0x0358, 0);      // colour mask off
    rect(s, 10, 33, 40, 45, 0, 0xFFFFFFFFu);
    s.op(0x0358, 0x01010101);
    s.op(0x0364, 0x202);  // EQUAL
    s.op(0x0378, 0x1E02); // incr-sat on pass (stencil becomes 2 there)
    rect(s, 0, 32, 64, 48, 0, 0xFFFFFFFFu);
    s.op(0x0364, 0x205);  // NOTEQUAL, ref 0: passes only where stencil was incremented to 2
    s.op(0x0368, 0);
    s.op(0x0378, 0x1E00);
    rect(s, 30, 40, 60, 47, 0, 0xFF808080u);  // grey where stencil != 0 (the incremented area only)
    s.op(0x032C, 0);
    s.op(0x012C, 0);
    return s;
}

// Culling (back, front, both; front face CW and CCW) and alpha test (GREATER, LEQUAL).
inline Stream scene_cull_alpha() {
    Stream s;
    s.name = "nv_cull_alpha";
    surface_setup(s, 0x0);
    clear(s, 0xFF101820u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    combiner_final(s, 0x04, 0x14u << 8);
    // Screen-clockwise (y down) and screen-counter-clockwise triangles, side by side, in four columns.
    auto pair = [&](float x, std::uint32_t c) {
        prim(s, 5, {{x, 2, 0, 1, c}, {x + 7, 2, 0, 1, c}, {x, 9, 0, 1, c}});           // clockwise on screen
        prim(s, 5, {{x + 8, 2, 0, 1, c}, {x + 8, 9, 0, 1, c}, {x + 15, 2, 0, 1, c}});  // counter-clockwise
    };
    pair(0, 0xFFFFFFFFu);                 // no culling: both
    s.op(0x0308, 1);
    s.op(0x03A0, 0x901);                  // front = CCW
    s.op(0x039C, 0x405);                  // cull back
    pair(16, 0xFFFF4040u);
    s.op(0x039C, 0x404);                  // cull front
    pair(32, 0xFF40FF40u);
    s.op(0x03A0, 0x900);                  // front = CW, cull front
    pair(48, 0xFF4080FFu);
    s.op(0x039C, 0x408);                  // both: nothing
    prim(s, 5, {{0, 10, 0, 1, 0xFFFFFFFFu}, {63, 10, 0, 1, 0xFFFFFFFFu}, {0, 14, 0, 1, 0xFFFFFFFFu}});
    s.op(0x0308, 0);
    // Alpha test on a horizontal alpha ramp (0 at x = 8, 1 at x = 56).
    auto ramp = [&](float y0, float y1, std::uint32_t rgb) {
        prim(s, 8, {{8, y0, 0, 1, rgb}, {56, y0, 0, 1, rgb | 0xFF000000u}, {56, y1, 0, 1, rgb | 0xFF000000u},
                    {8, y1, 0, 1, rgb}});
    };
    s.op(0x0300, 1);
    s.op(0x033C, 0x204);  // GREATER
    s.op(0x0340, 0x80);
    ramp(18, 30, 0x00FFC000u);
    s.op(0x033C, 0x203);  // LEQUAL
    s.op(0x0340, 0x40);
    ramp(32, 44, 0x0000C0FFu);
    s.op(0x0300, 0);
    s.op(0x012C, 0);
    return s;
}

// A perspective composite matrix and a triangle with one vertex behind the eye (w < 0): clipped at the near plane.
inline Stream scene_near_clip() {
    Stream s;
    s.name = "nv_near_clip";
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    // Rows: x' = 24x, y' = 24y, z' = kZr * (z - 0.5), w' = z; the viewport offset (32, 24) centres it.
    const float m[16] = {24, 0, 0, 0, 0, 24, 0, 0, 0, 0, kZr, -0.5f * kZr, 0, 0, 1, 0};
    for (int i = 0; i < 16; ++i) s.opf(0x0680 + 4 * i, m[i]);
    s.opf(0x0A20, 32.0f); s.opf(0x0A24, 24.0f); s.opf(0x0A28, 0.0f); s.opf(0x0A2C, 0.0f);
    s.op(0x1E94, 0);
    combiner_final(s, 0x04, 0x14u << 8);
    prim(s, 5, {{-1.0f, -0.8f, 2.0f, 1, 0xFFFF0000u}, {1.2f, -0.6f, 2.0f, 1, 0xFF00FF00u}, {0.1f, 0.9f, -1.0f, 1, 0xFF0000FFu}});
    // A second one fully in front, for reference.
    prim(s, 5, {{-1.2f, 0.4f, 3.0f, 1, 0xFFFFFF00u}, {-0.2f, 0.5f, 3.0f, 1, 0xFFFFFF00u}, {-0.8f, 0.9f, 1.5f, 1, 0xFF00FFFFu}});
    s.op(0x012C, 0);
    return s;
}

// Palettised (SZ_I8_A8R8G8B8) 8x8 texture with a 32-entry palette in DMA B, and an inclusive window clip.
inline Stream scene_palette() {
    Stream s;
    s.name = "nv_palette";
    surface_setup(s, 0x0);
    clear(s, 0xFF202020u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const std::uint32_t pal[4] = {0xFFE02020u, 0xFF20E020u, 0xFF2020E0u, 0x80FFFFFFu};
    for (int i = 0; i < 32; ++i) s.ram.put32(0x9000 + 4 * i, i < 4 ? pal[i] : 0xFFFF00FFu);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            s.ram.bytes[0x8000 + ngb::gfx::nv_swizzle_offset(x, y, 8, 8)] =
                static_cast<std::uint8_t>(x == y ? 3 : ((x / 2 + y / 2) % 3));
    s.op(0x0184, 0x2000);                                 // DMA A (texture)
    s.op(0x0188, 0x2100);                                 // DMA B (palette)
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x0Bu << 8 | 1u << 16 | 3u << 20 | 3u << 24);
    s.op(0x1B08, 0x00030303);                             // clamp
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B14, 0x01010000);
    s.op(0x1B20, 0x9000 | 3u << 2 | 1u);                  // palette: offset 0x9000, 32 entries, DMA B
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);                  // out = t0, alpha = t0.a
    s.op(0x02B4, 0);                                      // inclusive
    s.op(0x02C0, 4u | 51u << 16);                         // x 4..51 (all eight slots)
    s.op(0x02E0, 2u | 41u << 16);                         // y 2..41
    attr_formats(s, 4, false, 4, 32);
    s.op(0x019C, 0x3000);
    s.op(0x1720 + 0, 0x1000);
    s.op(0x1720 + 4 * 9, 0x1000 + 16);
    const float quad[4][8] = {{0, 0, 0, 1, 0, 0, 0, 1}, {48, 0, 0, 1, 1, 0, 0, 1},
                              {48, 48, 0, 1, 1, 1, 0, 1}, {0, 48, 0, 1, 0, 1, 0, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(0x1000 + 32 * v + 4 * k, quad[v][k]);
    s.op(0x17FC, 8);
    s.op(0x1810, 0 | 3u << 24);
    s.op(0x17FC, 0);
    s.op(0x012C, 0);
    return s;
}

// Fixed function: linear planar fog (distance = x / 64 in eye space), fog colour mixed in by the final combiner;
// object-linear texgen on stage 0 with a texture matrix that scales s by 2 (wrap).
inline Stream scene_ff_fog_texgen() {
    Stream s;
    s.name = "nv_ff_fog_texgen";
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    for (int i = 0; i < 16; ++i) s.opf(0x0480 + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);  // model-view 0 = identity
    s.op(0x02A4, 1);                       // fog on
    s.op(0x029C, 0x2601);                  // linear
    s.op(0x02A0, 2);                       // planar
    s.opf(0x09C0, 2.0f); s.opf(0x09C4, -1.0f); s.opf(0x09C8, 0.0f);  // f = 2 - d - 1 = 1 - d
    s.opf(0x09D0, 1.0f / 64); s.opf(0x09D4, 0); s.opf(0x09D8, 0); s.opf(0x09DC, 0);
    s.op(0x02A8, 0xFF20C0FFu);             // fog colour ABGR: r = 0xFF, g = 0xC0, b = 0x20
    // final: A = fog.a, B = v0, C = fog.rgb, D = 0 -> fog * v0 + (1 - fog) * fogcolour; G = v0.a
    combiner_final(s, 0x13u << 24 | 0x04u << 16 | 0x03u << 8, 0x14u << 8);
    rect(s, 0, 0, 64, 20, 0, 0xFF2040A0u);
    // Texgen: s = x / 16, t = y / 16 (object linear), texture matrix doubles s; texture = 8x8 quadrants, wrap.
    s.op(0x02A4, 0);
    put_texture(s.ram, 0x8000);
    s.op(0x0184, 0x2000);
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24);
    s.op(0x1B08, 0x00010101);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B14, 0x01010000);
    s.op(0x1E70, 1);
    s.op(0x03C0, 0x2401); s.op(0x03C4, 0x2401);  // S, T object linear
    s.opf(0x0840, 1.0f / 64); s.opf(0x0844, 0); s.opf(0x0848, 0); s.opf(0x084C, 0);
    s.opf(0x0850, 0); s.opf(0x0854, 1.0f / 64); s.opf(0x0858, 0); s.opf(0x085C, 0);
    const float tm[16] = {2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (int i = 0; i < 16; ++i) s.opf(0x06C0 + 4 * i, tm[i]);
    s.op(0x0420, 1);
    combiner_final(s, 0x08, 0x18u << 8);
    rect(s, 0, 24, 64, 48, 0, 0xFFFFFFFFu);
    s.op(0x0420, 0);
    s.op(0x03C0, 0); s.op(0x03C4, 0);
    s.op(0x012C, 0);
    return s;
}

// A 16x16 three-level mip chain (red, green, blue levels) drawn at 1:1, 1:2 and 1:4 with nearest-mipmap-nearest,
// and a linear YUY2 (LC_IMAGE_CR8YB8CB8YA8) 4x2 image with unnormalised coordinates.
inline void tex_quad(Stream& s, float x0, float y0, float x1, float y1, float s1, float t1, std::uint32_t at) {
    const float q[4][8] = {{x0, y0, 0, 1, 0, 0, 0, 1}, {x1, y0, 0, 1, s1, 0, 0, 1},
                           {x1, y1, 0, 1, s1, t1, 0, 1}, {x0, y1, 0, 1, 0, t1, 0, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(at + 32 * v + 4 * k, q[v][k]);
    s.op(0x1720 + 0, at);
    s.op(0x1720 + 4 * 9, at + 16);
    s.op(0x17FC, 8);
    s.op(0x1810, 0 | 3u << 24);
    s.op(0x17FC, 0);
}

inline Stream scene_mip_yuv() {
    Stream s;
    s.name = "nv_mip_yuv";
    surface_setup(s, 0x0);
    clear(s, 0xFF101010u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const std::uint32_t lc[3] = {0xFFE02020u, 0xFF20E020u, 0xFF2020E0u};
    std::uint32_t off = 0x8000;
    for (int l = 0; l < 3; ++l) {
        const int n = 16 >> l;
        for (int i = 0; i < n * n; ++i) s.ram.put32(off + 4 * i, lc[l]);
        off += static_cast<std::uint32_t>(n * n * 4);
    }
    s.op(0x0184, 0x2000);
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x06u << 8 | 3u << 16 | 4u << 20 | 4u << 24);  // 3 levels, 16x16
    s.op(0x1B08, 0x00030303);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B14, 0x01030000);  // mag nearest, min nearest-mipmap-nearest
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    tex_quad(s, 2, 2, 18, 18, 1, 1, 0x1000);    // 16 px: level 0
    tex_quad(s, 22, 2, 30, 10, 1, 1, 0x1100);   // 8 px: level 1
    tex_quad(s, 34, 2, 38, 6, 1, 1, 0x1200);    // 4 px: level 2
    // YUY2 4x2: Y0 U Y1 V per pair, pitch 8.
    const std::uint8_t yuv[16] = {82, 90, 145, 240, 41, 240, 210, 110, 170, 166, 35, 212, 120, 128, 235, 128};
    for (int i = 0; i < 16; ++i) s.ram.bytes[0xA000 + static_cast<std::size_t>(i)] = yuv[i];
    s.op(0x1B00, 0xA000);
    s.op(0x1B04, 1u | 2u << 4 | 0x24u << 8 | 1u << 16);
    s.op(0x1B10, 8u << 16);         // pitch
    s.op(0x1B1C, 4u << 16 | 2u);    // 4 x 2
    s.op(0x1B14, 0x01010000);
    tex_quad(s, 2, 24, 18, 32, 4, 2, 0x1300);   // 4 px per texel, unnormalised coordinates
    s.op(0x012C, 0);
    return s;
}

// The title's own mip LOD bias (SET_TEXTURE_FILTER bits 0-12, signed, 8 fractional bits): the 16x16 three-level chain
// (red, green, blue) drawn 1:2 with bias 0 (level 1, green), -1 (level 0, red) and +1 (level 2, blue), and 1:1 with -1
// (magnified level 0, red). Without the bias the title's sharper-than-default mips blur (found in the rc4 console video).
inline Stream scene_lod_bias() {
    Stream s;
    s.name = "nv_lod_bias";
    surface_setup(s, 0x0);
    clear(s, 0xFF101010u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const std::uint32_t lc[3] = {0xFFE02020u, 0xFF20E020u, 0xFF2020E0u};
    std::uint32_t off = 0x8000;
    for (int l = 0; l < 3; ++l) {
        const int n = 16 >> l;
        for (int i = 0; i < n * n; ++i) s.ram.put32(off + 4 * i, lc[l]);
        off += static_cast<std::uint32_t>(n * n * 4);
    }
    s.op(0x0184, 0x2000);
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x06u << 8 | 3u << 16 | 4u << 20 | 4u << 24);  // 3 levels, 16x16
    s.op(0x1B08, 0x00030303);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    s.op(0x1B14, 0x01030000);                  // bias 0
    tex_quad(s, 2, 2, 10, 10, 1, 1, 0x1000);
    s.op(0x1B14, 0x01030000 | 0x1F00);         // bias -1.0
    tex_quad(s, 14, 2, 22, 10, 1, 1, 0x1100);
    s.op(0x1B14, 0x01030000 | 0x0100);         // bias +1.0
    tex_quad(s, 26, 2, 34, 10, 1, 1, 0x1200);
    s.op(0x1B14, 0x01030000 | 0x1F00);
    tex_quad(s, 2, 14, 18, 30, 1, 1, 0x1300);  // 1:1 with -1: magnified level 0
    s.op(0x012C, 0);
    return s;
}

// Render to texture (ADR 0025 amendment 8): a 32x16 target at 0x4000 (pitch 128) gets two clears and a Gouraud
// triangle, then the main surface samples it as a linear A8R8G8B8 texture (unnormalised, 1:1) and as a swizzled one
// (normalised, magnified 2x), and a 12x12 corner of it repeated (wrap within that region). The guest bytes at 0x4000
// hold green, which shows wherever the target is not used.
constexpr std::uint32_t kRtOffset = 0x4000;
inline Stream scene_rtt() {
    Stream s;
    s.name = "nv_rtt";
    for (std::uint32_t o = 0; o < 128 * 16; o += 4) s.ram.put32(kRtOffset + o, 0xFF00FF00u);
    // The target.
    s.op(0x0194, 0x1000);
    s.op(0x0200, 32u << 16);
    s.op(0x0204, 16u << 16);
    s.op(0x0208, 0x08 | (1u << 8));
    s.op(0x020C, 128);
    s.op(0x0210, kRtOffset);
    s.opf(0x0398, 16777215.0f);
    clear(s, 0xFF2040C0u, 0, 0, 31, 15, 0xF0);
    clear(s, 0xFFE04020u, 0, 0, 15, 7, 0xF0);
    vp_passthrough(s, false);
    combiner_final(s, 0x04, 0x14u << 8);
    attr_formats(s, 4, true, 0, 20);
    s.op(0x17FC, 5);
    const float pos[3][4] = {{20.0f, 2.0f, 0.0f, 1.0f}, {30.0f, 14.0f, 0.0f, 1.0f}, {6.0f, 13.0f, 0.0f, 1.0f}};
    const std::uint32_t col[3] = {0xFFFFFF00u, 0xFF00FFFFu, 0xFFFF00FFu};
    for (int v = 0; v < 3; ++v) {
        for (int k = 0; k < 4; ++k) s.opf(0x1818, pos[v][k]);
        s.op(0x1818, col[v]);
    }
    s.op(0x17FC, 0);
    // The main surface samples it.
    surface_setup(s, 0x0);
    clear(s, 0xFF101010u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    s.op(0x0184, 0x1000);                                   // DMA A: same memory as the colour DMA
    s.op(0x1B00, kRtOffset);
    s.op(0x1B04, 1u | 2u << 4 | 0x12u << 8 | 1u << 16);     // LU_IMAGE_A8R8G8B8, one level
    s.op(0x1B08, 0x00030303);                               // clamp
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B10, 128u << 16);                               // pitch
    s.op(0x1B1C, 32u << 16 | 16u);                          // 32 x 16
    s.op(0x1B14, 0x01010000);                               // nearest
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);                    // out = t0
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    tex_quad(s, 2, 2, 34, 18, 32, 16, 0x1000);              // 1:1, texel coordinates
    s.op(0x1B04, 1u | 2u << 4 | 0x06u << 8 | 1u << 16 | 5u << 20 | 4u << 24);   // SZ_A8R8G8B8 32 x 16
    tex_quad(s, 0, 22, 64, 46, 1, 0.75f, 0x1100);           // 2x magnified, normalised
    // A 12x12 linear texture over the target's top-left corner, repeated: it wraps within its own 12x12 region.
    s.op(0x1B04, 1u | 2u << 4 | 0x12u << 8 | 1u << 16);
    s.op(0x1B08, 0x00010101);                               // wrap
    s.op(0x1B1C, 12u << 16 | 12u);
    tex_quad(s, 40, 2, 64, 20, 24, 18, 0x1200);             // 1:1, two repeats across, 1.5 down
    s.op(0x012C, 0);
    return s;
}

// Fixed-function lighting and skinning (ADR 0025 amendment 8): two-matrix skinning with per-vertex weights (model-view
// 1 moves x by +24), one infinite light, diffuse from the vertex colour, ambient from the material. The left edge's
// normal faces the light (lit), the right edge's is perpendicular (ambient only); a second quad uses a spot light.
inline Stream scene_ff_light() {
    Stream s;
    s.name = "nv_ff_light";
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const float tx[2] = {0.0f, 24.0f};
    for (int m = 0; m < 2; ++m)
        for (int i = 0; i < 16; ++i) {
            float v = (i % 5) == 0 ? 1.0f : 0.0f;
            if (i == 3) v = tx[m];
            s.opf(0x0480 + 64 * m + 4 * i, v);                       // model-view m
            s.opf(0x0580 + 64 * m + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);  // inverse: identity (normals)
        }
    s.op(0x0328, 2);                        // skin: 2 matrices, own weights
    s.op(0x0314, 1);                        // lighting
    s.op(0x0298, 1u << 4);                  // colour material: diffuse from the vertex colour
    s.opf(0x0A10, 0.05f); s.opf(0x0A14, 0.05f); s.opf(0x0A18, 0.05f);   // scene ambient
    s.op(0x03BC, 1);                        // light 0 infinite
    s.opf(0x1000, 0.1f); s.opf(0x1004, 0.1f); s.opf(0x1008, 0.1f);      // light ambient
    s.opf(0x100C, 0.8f); s.opf(0x1010, 0.6f); s.opf(0x1014, 0.4f);      // light diffuse
    s.opf(0x1034, 0.0f); s.opf(0x1038, 0.0f); s.opf(0x103C, -1.0f);     // direction (towards the light)
    combiner_final(s, 0x04, 0x14u << 8);   // out = v0
    // Vertex buffer at 0x1000: pos xyzw, weight xy, normal xyz, diffuse (D3DCOLOR): 40 bytes.
    s.op(0x019C, 0x3000);
    for (unsigned i = 0; i < 16; ++i) {
        std::uint32_t f = 2;
        if (i == 0) f = 2 | 4u << 4 | 40u << 8;
        if (i == 1) f = 2 | 2u << 4 | 40u << 8;
        if (i == 2) f = 2 | 3u << 4 | 40u << 8;
        if (i == 3) f = 0 | 4u << 4 | 40u << 8;
        s.op(0x1760 + 4 * i, f);
    }
    auto quad = [&](float y0, float y1, std::uint32_t at) {
        // x0 = 4 (model-view 0), x1 = 12 moved by +24 (model-view 1) -> 36.
        const float v[4][9] = {{4, y0, 0, 1, 1, 0, 0, 0, -1}, {12, y0, 0, 1, 0, 1, 1, 0, 0},
                               {12, y1, 0, 1, 0, 1, 1, 0, 0}, {4, y1, 0, 1, 1, 0, 0, 0, -1}};
        for (int k = 0; k < 4; ++k) {
            for (int j = 0; j < 9; ++j) s.ram.putf(at + 40 * k + 4 * j, v[k][j]);
            s.ram.put32(at + 40 * k + 36, 0xFFFFFFFFu);
        }
        s.op(0x1720 + 0, at);
        s.op(0x1720 + 4, at + 16);
        s.op(0x1720 + 8, at + 24);
        s.op(0x1720 + 12, at + 36);
        s.op(0x17FC, 8);
        s.op(0x1810, 0 | 3u << 24);
        s.op(0x17FC, 0);
    };
    quad(4, 20, 0x1000);
    // Local spot light 1 at eye (8, 32, -20) pointing at +z with a cone that cuts the quad's right side.
    s.op(0x03BC, 3u << 2);
    s.opf(0x1080, 0.0f); s.opf(0x1084, 0.0f); s.opf(0x1088, 0.0f);
    s.opf(0x108C, 1.0f); s.opf(0x1090, 1.0f); s.opf(0x1094, 1.0f);
    s.opf(0x10A4, 1000.0f);                                              // range
    s.opf(0x10C0, 0.0f); s.opf(0x10C4, 0.0f); s.opf(0x10C8, 1.0f);      // falloff L, M, N: s / 1
    s.opf(0x10CC, 0.0f); s.opf(0x10D0, 0.0f); s.opf(0x10D4, -2.0f); s.opf(0x10D8, -0.9f);   // s = -2 * VP.z - 0.9
    s.opf(0x10DC, 8.0f); s.opf(0x10E0, 32.0f); s.opf(0x10E4, -20.0f);   // position
    s.opf(0x10E8, 1.0f); s.opf(0x10EC, 0.0f); s.opf(0x10F0, 0.0f);      // attenuation 1
    quad(26, 44, 0x1200);
    s.op(0x0314, 0);
    s.op(0x0328, 0);
    s.op(0x012C, 0);
    return s;
}

// Two-sided colour (Q-06): quads with the same normal facing away from the light. Front-wound quads are lit with the
// front colours (ambient only), back-wound ones with the back colours (back scene ambient + back light ambient + back
// light diffuse x 1, with the normal negated); unlit back-wound quads are black; with two-sided lighting off the
// back-wound quad shows the front colours.
inline Stream scene_two_sided() {
    Stream s;
    s.name = "nv_two_sided";
    surface_setup(s, 0x0);
    clear(s, 0xFF202020u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    for (int i = 0; i < 16; ++i) {
        s.opf(0x0480 + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);      // model-view 0, inverse
        s.opf(0x0580 + 4 * i, (i % 5) == 0 ? 1.0f : 0.0f);
    }
    s.op(0x03A0, 0x901);                    // front = counter-clockwise
    s.op(0x0314, 1);                        // lighting
    s.op(0x17C4, 1);                        // two-sided
    s.op(0x0298, 1u << 4);                  // front diffuse from the vertex colour; back sources: material
    s.opf(0x0A10, 0.05f); s.opf(0x0A14, 0.05f); s.opf(0x0A18, 0.05f);   // front scene ambient
    s.opf(0x17A0, 0.1f); s.opf(0x17A4, 0.0f); s.opf(0x17A8, 0.2f);      // back scene ambient
    s.op(0x03BC, 1);                        // light 0 infinite
    s.opf(0x1000, 0.1f); s.opf(0x1004, 0.1f); s.opf(0x1008, 0.1f);      // front light ambient
    s.opf(0x100C, 0.8f); s.opf(0x1010, 0.6f); s.opf(0x1014, 0.4f);      // front light diffuse
    s.opf(0x0C00, 0.0f); s.opf(0x0C04, 0.1f); s.opf(0x0C08, 0.0f);      // back light ambient
    s.opf(0x0C0C, 0.6f); s.opf(0x0C10, 0.2f); s.opf(0x0C14, 0.1f);      // back light diffuse
    s.opf(0x1034, 0.0f); s.opf(0x1038, 0.0f); s.opf(0x103C, -1.0f);     // direction (towards the light)
    combiner_final(s, 0x04, 0x14u << 8);   // out = v0
    s.op(0x019C, 0x3000);
    for (unsigned i = 0; i < 16; ++i) {
        std::uint32_t f = 2;
        if (i == 0) f = 2 | 4u << 4 | 32u << 8;
        if (i == 2) f = 2 | 3u << 4 | 32u << 8;
        if (i == 3) f = 0 | 4u << 4 | 32u << 8;
        s.op(0x1760 + 4 * i, f);
    }
    // Normal (0, 0, 1) is turned away from the light for the front, towards it for the back.
    auto quad = [&](float x0, float x1, float y0, float y1, bool back_wound, std::uint32_t at) {
        const float px[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};   // clockwise on screen (y down): back
        for (int k = 0; k < 4; ++k) {
            const int j = back_wound ? k : 3 - k;
            s.ram.putf(at + 32 * k + 0, px[j][0]);
            s.ram.putf(at + 32 * k + 4, px[j][1]);
            s.ram.putf(at + 32 * k + 8, 0);
            s.ram.putf(at + 32 * k + 12, 1);
            s.ram.putf(at + 32 * k + 16, 0);
            s.ram.putf(at + 32 * k + 20, 0);
            s.ram.putf(at + 32 * k + 24, 1);
            s.ram.put32(at + 32 * k + 28, 0xFFFFFFFFu);
        }
        s.op(0x1720 + 0, at);
        s.op(0x1720 + 8, at + 16);
        s.op(0x1720 + 12, at + 28);
        s.op(0x17FC, 8);
        s.op(0x1810, 0 | 3u << 24);
        s.op(0x17FC, 0);
    };
    quad(4, 12, 4, 20, true, 0x1000);       // back-wound, lit: back colours
    quad(20, 28, 4, 20, false, 0x1100);     // front-wound, lit: front colours
    s.op(0x0314, 0);
    quad(36, 44, 4, 20, true, 0x1200);      // back-wound, unlit: black
    quad(52, 60, 4, 20, false, 0x1300);     // front-wound, unlit: the vertex colour
    s.op(0x0314, 1);
    s.op(0x17C4, 0);
    quad(4, 12, 28, 44, true, 0x1400);      // two-sided off: back-wound shows the front colours
    s.op(0x17C4, 1);
    s.op(0x012C, 0);
    return s;
}

// Multi-rectangle window clips (Q-06): a half-transparent white quad drawn through three overlapping inclusive rectangles
// and, below it, through two overlapping exclusive ones. Blending makes a pixel drawn twice visible.
constexpr int kClipInc[3][4] = {{2, 1, 30, 12}, {20, 6, 50, 18}, {40, 2, 61, 9}};      // x0, y0, x1, y1 (inclusive)
constexpr int kClipExc[2][4] = {{10, 28, 40, 40}, {30, 34, 55, 45}};
inline Stream scene_window_clip() {
    Stream s;
    s.name = "nv_window_clip";
    surface_setup(s, 0x0);
    clear(s, 0xFF202020u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    combiner_final(s, 0x04, 0x14u << 8);   // out = v0, alpha = v0.a
    s.op(0x0304, 1);
    s.op(0x0344, 0x0302);
    s.op(0x0348, 0x0303);
    s.op(0x0350, 0x8006);
    auto rects = [&](const int (*r)[4], int n) {   // slot i fills slots i..7
        for (int i = 0; i < n; ++i) {
            s.op(0x02C0 + 4 * i, static_cast<std::uint32_t>(r[i][0]) | static_cast<std::uint32_t>(r[i][2]) << 16);
            s.op(0x02E0 + 4 * i, static_cast<std::uint32_t>(r[i][1]) | static_cast<std::uint32_t>(r[i][3]) << 16);
        }
    };
    s.op(0x02B4, 0);
    rects(kClipInc, 3);
    prim(s, 8, {{0, 0, 0, 1, 0x80FFFFFFu}, {64, 0, 0, 1, 0x80FFFFFFu}, {64, 22, 0, 1, 0x80FFFFFFu}, {0, 22, 0, 1, 0x80FFFFFFu}});
    s.op(0x02B4, 1);
    rects(kClipExc, 2);
    prim(s, 8, {{0, 24, 0, 1, 0x80FFFFFFu}, {64, 24, 0, 1, 0x80FFFFFFu}, {64, 47, 0, 1, 0x80FFFFFFu}, {0, 47, 0, 1, 0x80FFFFFFu}});
    s.op(0x0304, 0);
    s.op(0x012C, 0);
    return s;
}

// --- ADR 0028: scenes for the GPU fixed-function vertex shader (also drawn by the CPU reference for the goldens) -----

// Little-endian vertex-buffer writer into the fake RAM (unaligned on purpose where a layout says so).
struct VbWriter {
    FakeRam& r;
    std::uint32_t at;
    void f(float v) { r.putf(at, v); at += 4; }
    void s16(float v) {   // normalised signed short
        const std::int16_t x = static_cast<std::int16_t>(v * 32767.0f);
        std::memcpy(&r.bytes[at], &x, 2);
        at += 2;
    }
    void u32(std::uint32_t v) { r.put32(at, v); at += 4; }
    void ub4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
        r.bytes[at] = a; r.bytes[at + 1] = b; r.bytes[at + 2] = c; r.bytes[at + 3] = d;
        at += 4;
    }
    void cmp(float x, float y, float z) {   // 11:11:10 signed normalised
        auto q = [](float v, int bits) {
            const int m = (1 << (bits - 1)) - 1;
            return static_cast<std::uint32_t>(static_cast<int>(v * m)) & ((1u << bits) - 1);
        };
        u32(q(x, 11) | q(y, 11) << 11 | q(z, 10) << 22);
    }
};
inline void matrix(Stream& s, std::uint32_t method, const float m[16]) {
    for (int i = 0; i < 16; ++i) s.opf(method + 4 * i, m[i]);
}
inline void array_formats(Stream& s, const std::vector<std::pair<int, std::uint32_t>>& fmt /* slot, type | count << 4 */,
                          unsigned stride) {
    for (unsigned i = 0; i < 16; ++i) {
        std::uint32_t f = 2;   // float, count 0: disabled
        for (const auto& x : fmt)
            if (x.first == static_cast<int>(i)) f = x.second | stride << 8;
        s.op(0x1760 + 4 * i, f);
    }
}

// Lighting and skinning on unaligned, mixed-type attributes (stride 42: float4 position, float3 weights, normalised
// short normal, D3DCOLOR diffuse, unsigned-byte specular). Rows of 8 pixels: (A) four-matrix skinning with the last
// weight 1 - the others, an infinite light with a local eye, separate specular (v0 then v1); (B) four matrices with
// their own weights, a local light with attenuation and a spot light, specular folded into diffuse, normalisation
// (v0 then v1); (C) three-matrix skinning without lighting (v0, then v1 with the specular-alpha rule).
inline Stream scene_ff_gpu_light() {
    Stream s;
    s.name = "nv_ff_gpu_light";
    s.scale_check = false;
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const float c = 0.866f, sn = 0.5f;
    const float mv[4][16] = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                             {1, 0, 0, 4, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                             {1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1},
                             {0.9f, 0, 0, 2, 0, 0.9f, 0, 0.5f, 0, 0, 1, 0, 0, 0, 0, 1}};
    const float imv[4][16] = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
                              {c, 0, sn, 0, 0, 1, 0, 0, -sn, 0, c, 0, 0, 0, 0, 1},
                              {1, 0, 0, 0, 0, 0.94f, -0.34f, 0, 0, 0.34f, 0.94f, 0, 0, 0, 0, 1},
                              {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1}};
    for (int m = 0; m < 4; ++m) {
        matrix(s, 0x0480 + 64 * m, mv[m]);
        matrix(s, 0x0580 + 64 * m, imv[m]);
    }
    // Vertex buffer at 0x1000: 4 vertices per row, 6 rows, 42 bytes each.
    struct Vx { float x, y; float w0, w1, w2; float nx, ny, nz; std::uint32_t dif; std::uint8_t spc[4]; };
    std::uint32_t at = 0x1000;
    auto row = [&](float y0, float y1) {
        const Vx v[4] = {{2, y0, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0xFF4080C0u, {200, 40, 90, 30}},
                         {56, y0, 0.2f, 0.5f, 0.1f, 0.5f, 0.0f, -0.8f, 0x80C04020u, {30, 220, 60, 250}},
                         {56, y1, 0.3f, 0.3f, 0.3f, -0.3f, 0.4f, -0.8f, 0xFF20E080u, {90, 90, 200, 120}},
                         {2, y1, 0.0f, 0.4f, 0.2f, 0.0f, 0.7f, -0.7f, 0x40FFFFFFu, {250, 250, 10, 200}}};
        const std::uint32_t first = (at - 0x1000) / 42;
        VbWriter w{s.ram, at};
        for (const Vx& x : v) {
            w.f(x.x); w.f(x.y); w.f(0.0f); w.f(1.0f);
            w.f(x.w0); w.f(x.w1); w.f(x.w2);
            w.s16(x.nx); w.s16(x.ny); w.s16(x.nz);
            w.u32(x.dif);
            w.ub4(x.spc[0], x.spc[1], x.spc[2], x.spc[3]);
        }
        at = w.at;
        return first;
    };
    s.op(0x019C, 0x3000);
    array_formats(s, {{0, 2 | 4u << 4}, {1, 2 | 3u << 4}, {2, 1 | 3u << 4}, {3, 0 | 4u << 4}, {4, 4 | 4u << 4}}, 42);
    for (int i : {0, 1, 2, 3, 4}) {
        const std::uint32_t off[5] = {0, 16, 28, 34, 38};
        s.op(0x1720 + 4 * i, 0x1000 + off[i]);
    }
    auto draw = [&](std::uint32_t first, std::uint32_t final_d) {
        combiner_final(s, final_d, 0x14u << 8);
        s.op(0x17FC, 8);
        s.op(0x1810, first | 3u << 24);
        s.op(0x17FC, 0);
    };
    // (A)
    s.op(0x0328, 5);                                   // skin: 4 matrices, last weight = 1 - the others
    s.op(0x0314, 1);                                   // lighting
    s.op(0x03B8, 1);                                   // specular
    s.op(0x0294, 1u | 1u << 16 | 1u << 17);            // separate specular, local eye, alpha from material specular
    s.op(0x0298, 0u | 2u << 2 | 1u << 4 | 0u << 6);   // emission material, ambient specular attr, diffuse attr, spec material
    s.opf(0x03A8, 0.10f); s.opf(0x03AC, 0.05f); s.opf(0x03B0, 0.0f); s.opf(0x03B4, 0.6f);   // emission, alpha
    s.opf(0x0A10, 0.08f); s.opf(0x0A14, 0.06f); s.opf(0x0A18, 0.04f);                      // scene ambient
    s.opf(0x0A50, 32.0f); s.opf(0x0A54, 24.0f); s.opf(0x0A58, -60.0f); s.opf(0x0A5C, 1.0f);  // eye position
    s.opf(0x09E0, -0.1f); s.opf(0x09E4, -0.4f); s.opf(0x09E8, 1.3f);                       // specular L, M, N
    s.op(0x03BC, 1);                                   // light 0 infinite
    s.opf(0x1000, 0.1f); s.opf(0x1004, 0.2f); s.opf(0x1008, 0.1f);
    s.opf(0x100C, 0.7f); s.opf(0x1010, 0.5f); s.opf(0x1014, 0.6f);
    s.opf(0x1018, 0.9f); s.opf(0x101C, 0.8f); s.opf(0x1020, 0.3f);   // specular colour
    s.opf(0x1034, 0.3f); s.opf(0x1038, -0.2f); s.opf(0x103C, -1.0f);  // direction
    const std::uint32_t ra = row(0, 8), rb = row(8, 16);
    draw(ra, 0x04);
    draw(rb, 0x05);
    // (B)
    s.op(0x0328, 6);                                   // 4 matrices, own weights (w = 0 for the 4th: weight.w is 1)
    s.op(0x03A4, 1);                                   // normalisation
    s.op(0x0294, 0);                                   // specular folds into diffuse; infinite eye
    s.op(0x0298, 1u << 4 | 1u << 2);                   // ambient and diffuse from the vertex diffuse
    s.op(0x03BC, 2u << 2 | 3u << 4);                   // light 1 local, light 2 spot
    s.opf(0x1080, 0.05f); s.opf(0x1084, 0.05f); s.opf(0x1088, 0.1f);
    s.opf(0x108C, 1.0f); s.opf(0x1090, 0.6f); s.opf(0x1094, 0.3f);
    s.opf(0x1098, 0.5f); s.opf(0x109C, 0.5f); s.opf(0x10A0, 0.9f);
    s.opf(0x10A4, 200.0f);                                              // range
    s.opf(0x10DC, 10.0f); s.opf(0x10E0, 20.0f); s.opf(0x10E4, -30.0f);  // position
    s.opf(0x10E8, 1.0f); s.opf(0x10EC, 0.01f); s.opf(0x10F0, 0.0002f);  // attenuation
    s.opf(0x1100, 0.0f); s.opf(0x1104, 0.0f); s.opf(0x1108, 0.0f);
    s.opf(0x110C, 0.3f); s.opf(0x1110, 0.9f); s.opf(0x1114, 0.6f);
    s.opf(0x1124, 500.0f);
    s.opf(0x1140, -0.2f); s.opf(0x1144, 0.5f); s.opf(0x1148, 0.8f);     // falloff
    s.opf(0x114C, 0.0f); s.opf(0x1150, 0.0f); s.opf(0x1154, -1.5f); s.opf(0x1158, -0.6f);   // spot direction
    s.opf(0x115C, 50.0f); s.opf(0x1160, 30.0f); s.opf(0x1164, -40.0f);
    s.opf(0x1168, 1.0f); s.opf(0x116C, 0.0f); s.opf(0x1170, 0.0f);
    const std::uint32_t rc = row(16, 24), rd = row(24, 32);
    draw(rc, 0x04);
    draw(rd, 0x05);
    // (C)
    s.op(0x0314, 0);
    s.op(0x03A4, 0);
    s.op(0x0328, 3);                                   // 3 matrices, last weight = 1 - the others
    const std::uint32_t re = row(32, 40), rf = row(40, 48);
    draw(re, 0x04);
    draw(rf, 0x05);
    s.op(0x03B8, 0);
    s.op(0x0328, 0);
    s.op(0x012C, 0);
    return s;
}

// Texgen and fog on the GPU path: texture coordinates shown through pass-through texture stages (colour = the
// coordinate). Vertices: float3 position, CMP-packed normal, fog coordinate, float2 texcoord (stride 28). Rows of 8
// pixels: sphere map (local viewer); reflection map (infinite viewer) and normal map through a texture matrix; eye
// linear; radial fog exp2 and fog-coordinate exp_abs fog mixing the inline diffuse with the fog colour; the last row
// drawn from a 16-bit index list starting above index 0.
inline Stream scene_ff_gpu_texgen() {
    Stream s;
    s.name = "nv_ff_gpu_texgen";
    s.scale_check = false;
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    const float mv[16] = {0.98f, 0.0f, 0.17f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, -0.17f, 0.0f, 0.98f, -40.0f, 0, 0, 0, 1};
    const float imv[16] = {0.98f, 0.0f, -0.17f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.17f, 0.0f, 0.98f, 0.0f, 0, 0, 0, 1};
    matrix(s, 0x0480, mv);
    matrix(s, 0x0580, imv);
    // The composite stays identity: positions are pixels; eye space only feeds texgen and fog.
    std::uint32_t at = 0x2000;
    auto row = [&](float y0, float y1) {
        const float v[4][7] = {{1, y0, 0, -0.6f, -0.5f, 0.6f, -0.2f}, {63, y0, 0, 0.7f, -0.3f, 0.6f, 0.05f},
                               {63, y1, 0, 0.5f, 0.6f, -0.6f, 0.1f}, {1, y1, 0, -0.4f, 0.6f, -0.7f, -0.05f}};
        const std::uint32_t first = (at - 0x2000) / 28;
        VbWriter w{s.ram, at};
        for (const auto& x : v) {
            w.f(x[0]); w.f(x[1]); w.f(x[2]);
            w.cmp(x[3], x[4], x[5]);
            w.f(x[6]);
            w.f(x[0] / 64.0f); w.f(x[1] / 48.0f);
        }
        at = w.at;
        return first;
    };
    s.op(0x019C, 0x3000);
    array_formats(s, {{0, 2 | 3u << 4}, {2, 6 | 1u << 4}, {5, 2 | 1u << 4}, {9, 2 | 2u << 4}}, 28);
    s.op(0x1720 + 0, 0x2000);
    s.op(0x1720 + 8, 0x2000 + 12);
    s.op(0x1720 + 20, 0x2000 + 16);
    s.op(0x1720 + 36, 0x2000 + 20);
    s.op(0x1E70, 4);   // stage 0 pass-through: colour = clamp(t0.xy)
    auto draw = [&](std::uint32_t first) {
        s.op(0x17FC, 6);   // fan
        s.op(0x1810, first | 3u << 24);
        s.op(0x17FC, 0);
    };
    combiner_final(s, 0x08, 0x14u << 8);   // out = t0
    // Sphere map, local viewer (texgen view model 0).
    s.op(0x09CC, 0);
    s.op(0x03C0, 0x2402); s.op(0x03C4, 0x2402);
    draw(row(0, 8));
    // Reflection map, infinite viewer, then the normal map; the texture matrix takes [-1, 1] to [0, 1].
    s.op(0x09CC, 1);
    const float tm[16] = {0.5f, 0, 0, 0.5f, 0, 0.5f, 0, 0.5f, 0, 0, 1, 0, 0, 0, 0, 1};
    matrix(s, 0x06C0, tm);
    s.op(0x0420, 1);
    s.op(0x03C0, 0x8512); s.op(0x03C4, 0x8512); s.op(0x03C8, 0x8512);
    draw(row(8, 16));
    s.op(0x03C0, 0x8511); s.op(0x03C4, 0x8511); s.op(0x03C8, 0x8511);
    draw(row(16, 24));
    s.op(0x0420, 0);
    s.op(0x03C8, 0);
    // Eye linear: s = x / 64 + 0.1 z, t = y / 48 in eye space.
    s.op(0x03C0, 0x2400); s.op(0x03C4, 0x2400);
    s.opf(0x0840, 1.0f / 64); s.opf(0x0844, 0); s.opf(0x0848, 0.004f); s.opf(0x084C, 0.1f);
    s.opf(0x0850, 0); s.opf(0x0854, 1.0f / 48); s.opf(0x0858, 0); s.opf(0x085C, 0);
    draw(row(24, 32));
    s.op(0x03C0, 0); s.op(0x03C4, 0);
    // Fog: radial exp2, then the fog coordinate with exp_abs; out = fog * v0 + (1 - fog) * fog colour.
    s.op(0x1E70, 0);
    s.op(0x156C, 0xFF3080E0u);              // inline diffuse
    s.op(0x02A8, 0xFF40C0FFu);              // fog colour
    combiner_final(s, 0x13u << 24 | 0x04u << 16 | 0x03u << 8, 0x14u << 8);
    s.op(0x02A4, 1);
    s.op(0x029C, 0x801);
    s.op(0x02A0, 1);
    s.opf(0x09C0, 1.5f); s.opf(0x09C4, 1.0f / 400); s.opf(0x09C8, 0.0f);
    draw(row(32, 40));
    s.op(0x029C, 0x802);
    s.op(0x02A0, 6);
    s.opf(0x09C0, 1.2f); s.opf(0x09C4, -0.6f);
    // Index list: the row's 4 vertices as a fan through ARRAY_ELEMENT16 (indices above 0).
    const std::uint32_t f = row(40, 48);
    s.op(0x17FC, 6);
    s.op(0x1800, f | (f + 1) << 16);
    s.op(0x1800, (f + 2) | (f + 3) << 16);
    s.op(0x17FC, 0);
    s.op(0x02A4, 0);
    s.op(0x012C, 0);
    return s;
}

// DXT1/3/5 (MEM-7: a Vulkan renderer with BC support samples the blocks as BC1-3, the CPU reference decodes them):
// 8x8 textures with two levels from deterministic pseudo-random blocks (any bytes are valid blocks; DXT1 covers both
// the opaque and the 1-bit-alpha mode), drawn magnified 2x with nearest filtering, then each minified to its 4x4 level.
inline Stream scene_dxt() {
    Stream s;
    s.name = "nv_dxt";
    surface_setup(s, 0x0);
    clear(s, 0xFF203040u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    std::uint32_t x = 0x2468ACE1u;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    s.op(0x0184, 0x2000);
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);   // out = t0, alpha = t0.a
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    const unsigned fmts[3] = {0x0C, 0x0E, 0x0F};
    for (int k = 0; k < 3; ++k) {
        const unsigned bb = fmts[k] == 0x0C ? 8 : 16;   // bytes per block
        const std::uint32_t at = 0x8000 + 0x400 * static_cast<std::uint32_t>(k);
        for (unsigned i = 0; i < 5 * bb; i += 4) s.ram.put32(at + i, rnd());   // 4 blocks (8x8) + 1 block (4x4)
        s.op(0x1B00, at);
        s.op(0x1B04, 1u | 2u << 4 | fmts[k] << 8 | 2u << 16 | 3u << 20 | 3u << 24);   // 8x8, 2 levels
        s.op(0x1B08, 0x00030303);
        s.op(0x1B0C, 1u << 30);
        s.op(0x1B14, 0x01010000);   // nearest, level 0
        const float x0 = 4.0f + 20.0f * static_cast<float>(k);
        tex_quad(s, x0, 4, x0 + 16, 20, 1, 1, 0x1000 + 0x100 * static_cast<std::uint32_t>(k));
        s.op(0x1B14, 0x01030000);   // nearest-mipmap-nearest: a 4x4 quad samples level 1
        tex_quad(s, x0, 28, x0 + 4, 32, 1, 1, 0x1800 + 0x100 * static_cast<std::uint32_t>(k));
    }
    s.op(0x012C, 0);
    return s;
}

// DXT mip levels with a side below 4 (2x2 and 1x1 take a whole block each): an 8x8 four-level chain per format, drawn
// minified onto levels 2 and 3 (nearest mipmap), so a decoder or an RGBA upload that mis-sizes those levels shows.
inline Stream scene_dxt_small_mips() {
    Stream s;
    s.name = "nv_dxt_small_mips";
    surface_setup(s, 0x0);
    clear(s, 0xFF203040u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    std::uint32_t x = 0x13579BDFu;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    s.op(0x0184, 0x2000);
    s.op(0x1E70, 1);
    combiner_final(s, 0x08, 0x18u << 8);
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    const unsigned fmts[3] = {0x0C, 0x0E, 0x0F};
    for (int k = 0; k < 3; ++k) {
        const unsigned bb = fmts[k] == 0x0C ? 8 : 16;
        const std::uint32_t at = 0x8000 + 0x400 * static_cast<std::uint32_t>(k);
        for (unsigned i = 0; i < 7 * bb; i += 4) s.ram.put32(at + i, rnd());   // 4 + 1 + 1 + 1 blocks
        s.op(0x1B00, at);
        s.op(0x1B04, 1u | 2u << 4 | fmts[k] << 8 | 4u << 16 | 3u << 20 | 3u << 24);   // 8x8, 4 levels
        s.op(0x1B08, 0x00030303);
        s.op(0x1B0C, 1u << 30);
        s.op(0x1B14, 0x01030000);   // nearest-mipmap-nearest
        const float x0 = 4.0f + 20.0f * static_cast<float>(k);
        tex_quad(s, x0, 4, x0 + 2, 6, 1, 1, 0x1000 + 0x100 * static_cast<std::uint32_t>(k));    // 2 px: level 2
        tex_quad(s, x0 + 8, 4, x0 + 9, 5, 1, 1, 0x1800 + 0x100 * static_cast<std::uint32_t>(k)); // 1 px: level 3
        s.op(0x1B14, 0x01010000);   // level 0 for the base image too
        tex_quad(s, x0, 12, x0 + 16, 28, 1, 1, 0x2000 + 0x100 * static_cast<std::uint32_t>(k));
    }
    s.op(0x012C, 0);
    return s;
}

// --- GFX-12 (ADR 0028 amendment 4): transform programs, one 8x8 tile per case --------------------------------------
// Each tile is a quad whose 4 vertices carry different inputs; its program writes oPos from v0 and computes R0, which
// the tile's last instruction maps into oD0 (R0 * c100.x + c100.y, final). The CPU interpreter (gfx::vp_run) writes
// the golden; the Vulkan test draws it with the VP uber shader and requires max delta <= 1 against the CPU transform.
namespace vp {
using ngb::gfx::VpInstr;
using ngb::gfx::VpSrc;
inline VpSrc src(int mux, int reg, const char* swz, bool neg) {
    VpSrc s;
    s.mux = mux;
    s.reg = reg;
    for (int i = 0; i < 4; ++i) {
        const char c = swz[i < static_cast<int>(std::strlen(swz)) ? i : static_cast<int>(std::strlen(swz)) - 1];
        s.swz[i] = static_cast<std::uint8_t>(c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3);
    }
    s.neg = neg;
    return s;
}
inline VpSrc r(int i, const char* swz = "xyzw", bool neg = false) { return src(1, i, swz, neg); }
inline VpSrc v(int i, const char* swz = "xyzw", bool neg = false) { return src(2, i, swz, neg); }
inline VpSrc c(int i, const char* swz = "xyzw", bool neg = false) { return src(3, i, swz, neg); }
// MAC op into R[out] (mask bits: 8 x, 4 y, 2 z, 1 w).
inline VpInstr mac(int op, int out, int mask, VpSrc a, VpSrc b = {}, VpSrc cc = {}) {
    VpInstr in;
    in.mac = op;
    in.out_r = out;
    in.mac_mask = mask;
    in.a = a;
    in.b = b;
    in.c = cc;
    return in;
}
// ILU op (reads C) into R[out].
inline VpInstr ilu(int op, int out, int mask, VpSrc cc) {
    VpInstr in;
    in.ilu = op;
    in.out_r = out;
    in.ilu_mask = mask;
    in.c = cc;
    return in;
}
inline VpInstr to_o(VpInstr in, int o, int mask, bool from_ilu = false) {
    in.out_o = o;
    in.o_mask = mask;
    in.o_from_ilu = from_ilu;
    return in;
}
enum { MOV = 1, MUL, ADD, MAD, DP3, DPH, DP4, DST, MIN, MAX, SLT, SGE, ARL };
enum { IMOV = 1, RCP, RCC, RSQ, EXP, LOG, LIT };
inline VpInstr pos() { return to_o(mac(MOV, 0, 0, v(0)), ngb::gfx::kOutPos, 0xF); }
inline VpInstr map_out() {   // oD0 = R0 * c100.x + c100.y (final)
    VpInstr in = to_o(mac(MAD, 0, 0, r(0), c(100, "x"), c(100, "y")), ngb::gfx::kOutD0, 0xF);
    in.final = true;
    return in;
}
inline void load_program(Stream& s, unsigned slot, const std::vector<std::array<std::uint32_t, 4>>& words) {
    s.op(0x1E9C, slot);
    std::uint32_t n = 0;
    for (const auto& t : words)
        for (std::uint32_t w : t) s.op(0x0B00 + 4 * (n++ % 32), w);
    s.op(0x1EA0, slot);
}
inline void load_program(Stream& s, unsigned slot, const std::vector<VpInstr>& prog) {
    std::vector<std::array<std::uint32_t, 4>> w;
    for (const VpInstr& in : prog) w.push_back(ngb::gfx::vp_encode(in));
    load_program(s, slot, w);
}
inline void constant(Stream& s, unsigned i, float x, float y, float z, float w) {
    s.op(0x1EA4, i);
    s.opf(0x0B80, x); s.opf(0x0B84, y); s.opf(0x0B88, z); s.opf(0x0B8C, w);
}
}  // namespace vp

inline Stream scene_vp_ops() {
    using namespace vp;
    using namespace ngb::gfx;
    Stream s;
    s.name = "nv_vp_ops";
    s.scale_check = false;
    surface_setup(s, 0x0);
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF0);
    // Constants (identity composite unused: programs write screen-space positions).
    constant(s, 0, 0.5f, -0.75f, 1.25f, 0.3f);
    constant(s, 1, 0.25f, 0.5f, -0.5f, 1.0f);
    constant(s, 2, 0.4f, -0.3f, 0.2f, 0.5f);
    constant(s, 3, 0.7f, 1.1f, -0.6f, 0.9f);
    constant(s, 4, 0.1f, -0.4f, 0.8f, -1.2f);
    constant(s, 5, 0.9f, 0.1f, 0.6f, 0.3f);
    constant(s, 6, 1.0f / 32, 1.0f / 24, 1.0f, 1.0f);
    {   // c7 = (+inf, -inf, 2, 2): anything times zero is zero
        s.op(0x1EA4, 7);
        s.op(0x0B80, 0x7F800000u); s.op(0x0B84, 0xFF800000u); s.opf(0x0B88, 2.0f); s.opf(0x0B8C, 2.0f);
    }
    constant(s, 10, 1.5f, -1.5f, 0.0f, 0.75f);
    constant(s, 11, -0.5f, 1.0f, 1.75f, -1.0f);
    constant(s, 12, 0.25f, 0.5f, -1.75f, 1.25f);
    constant(s, 13, -1.25f, 0.0f, 0.5f, 1.5f);
    constant(s, 189, 0.5f, 1.0f, -1.0f, 0.0f);
    constant(s, 190, 1.75f, -0.25f, 0.25f, 1.0f);
    constant(s, 191, -1.5f, 0.75f, 1.5f, -0.5f);
    // Skinning matrices (rows): c20-c23 identity, c24-c27 a translation by (1, -0.5, 0).
    for (int m = 0; m < 2; ++m)
        for (int row = 0; row < 4; ++row)
            constant(s, 20 + 4 * m + row, row == 0 ? 1.0f : 0.0f, row == 1 ? 1.0f : 0.0f, row == 2 ? 1.0f : 0.0f,
                     row == 3 ? 1.0f : (m == 1 && row == 0 ? 1.0f : m == 1 && row == 1 ? -0.5f : 0.0f));
    // Lighting: light direction, half vector, ambient, diffuse colour, specular colour, power.
    constant(s, 30, 0.0f, 0.6f, -0.8f, 0.0f);
    constant(s, 32, 0.1f, 0.08f, 0.12f, 1.0f);
    constant(s, 33, 0.8f, 0.5f, 0.3f, 1.0f);
    constant(s, 34, 0.3f, 0.4f, -0.866f, 0.0f);
    constant(s, 35, 0.0f, 0.0f, 0.0f, 12.0f);
    constant(s, 36, 0.6f, 0.7f, 0.9f, 0.0f);
    constant(s, 100, 0.2f, 0.4f, 0.0f, 0.0f);
    s.op(0x1E94, 2);   // program mode
    // Vertex buffer at 0x1000, stride 148: v0 position, v1 weights, v2 normal, v9-v14 inputs (float4), v3 D3DCOLOR.
    constexpr unsigned kStride = 148;
    const int slots[10] = {0, 1, 2, 9, 10, 11, 12, 13, 14, 3};
    const unsigned offs[10] = {0, 16, 32, 48, 64, 80, 96, 112, 128, 144};
    s.op(0x019C, 0x3000);
    array_formats(s, {{0, 2 | 4u << 4}, {1, 2 | 4u << 4}, {2, 2 | 4u << 4}, {9, 2 | 4u << 4}, {10, 2 | 4u << 4},
                      {11, 2 | 4u << 4}, {12, 2 | 4u << 4}, {13, 2 | 4u << 4}, {14, 2 | 4u << 4}, {3, 0 | 4u << 4}},
                  kStride);
    for (int i = 0; i < 10; ++i) s.op(0x1720 + 4 * static_cast<unsigned>(slots[i]), 0x1000 + offs[i]);
    std::uint32_t seed = 0x6F12C0DEu;
    auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return (seed >> 8) / 16777216.0f; };
    auto range = [&](float lo, float hi) { return lo + (hi - lo) * rnd(); };
    int tile = 0;
    std::vector<std::uint32_t> words_of_tile;   // the last tile's 4 vertices as an inline array
    // Writes the tile's 4 vertices; returns the first vertex index.
    auto vertices = [&]() {
        const float x0 = static_cast<float>(tile % 8) * 8, y0 = static_cast<float>(tile / 8) * 8;
        const float px[4] = {x0, x0 + 8, x0 + 8, x0}, py[4] = {y0, y0, y0 + 8, y0 + 8};
        const float arl_x[4] = {0.0f, 1.9995f, 2.5f, 3.0f}, arl_z[4] = {-2.0f, -1.0f, 0.0f, 1.0f};
        const std::uint32_t at0 = 0x1000 + static_cast<std::uint32_t>(tile) * 4 * kStride;
        words_of_tile.clear();
        for (int k = 0; k < 4; ++k) {
            VbWriter w{s.ram, at0 + static_cast<std::uint32_t>(k) * kStride};
            w.f(px[k]); w.f(py[k]); w.f(0.25f); w.f(1.0f);
            const bool half = (k & 1) != 0;
            w.f(half ? 0.5f : 0.25f); w.f(half ? 0.5f : 0.75f); w.f(0.0f); w.f(0.0f);
            const float nx = range(-0.6f, 0.6f), ny = range(-0.6f, 0.6f);
            w.f(nx); w.f(ny); w.f(-std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny))); w.f(0.0f);
            for (int j = 0; j < 4; ++j) w.f(range(-2.0f, 2.0f));                                // v9
            w.f(arl_x[k]); w.f(static_cast<float>(k)); w.f(arl_z[k]); w.f(0.0f);               // v10
            for (int j = 0; j < 4; ++j) w.f(range(0.3f, 3.5f));                                 // v11
            for (int j = 0; j < 4; ++j) w.f(range(-1.5f, 1.5f));                                // v12
            w.f(range(-0.5f, 1.0f)); w.f(range(0.0f, 1.0f)); w.f(0.0f); w.f(range(0.0f, 20.0f)); // v13
            w.f(0.0f); w.f(0.0f); w.f(range(0.0f, 1.0f)); w.f(range(0.0f, 1.0f));               // v14
            w.u32(0xFF000000u | static_cast<std::uint32_t>(rnd() * 16777215.0f));               // v3
            // Inline arrays pack the enabled attributes in slot order: v0, v1, v2, v3, v9-v14.
            for (int slot : {0, 1, 2, 3, 9, 10, 11, 12, 13, 14}) {
                int i = 0;
                while (slots[i] != slot) ++i;
                for (unsigned b = 0; b < (slot == 3 ? 4u : 16u); b += 4) {
                    std::uint32_t x;
                    std::memcpy(&x, &s.ram.bytes[at0 + static_cast<std::uint32_t>(k) * kStride + offs[i] + b], 4);
                    words_of_tile.push_back(x);
                }
            }
        }
        return static_cast<std::uint32_t>(tile) * 4;
    };
    auto draw = [&](unsigned slot, std::vector<VpInstr> prog, std::uint32_t final_cw0 = 0x04) {
        load_program(s, slot, prog);
        combiner_final(s, final_cw0, 0x14u << 8);
        const std::uint32_t first = vertices();
        s.op(0x17FC, 8);   // quads
        s.op(0x1810, first | 3u << 24);
        s.op(0x17FC, 0);
        ++tile;
    };
    auto body = [&](std::vector<VpInstr> b) {
        std::vector<VpInstr> p{pos()};
        p.insert(p.end(), b.begin(), b.end());
        p.push_back(map_out());
        draw(0, p);
    };
    // MAC operations, swizzles and negation.
    body({mac(MOV, 0, 0xF, v(9, "wzyx"))});
    body({mac(MUL, 0, 0xF, v(9), c(0))});
    body({mac(ADD, 0, 0xF, v(9), {}, c(1, "xyzw", true))});
    body({mac(MAD, 0, 0xF, v(9, "xyzw", true), c(0), c(0, "yzwx"))});
    body({mac(DP3, 0, 0xF, v(9), c(2))});
    body({mac(DPH, 0, 0xF, v(9), c(2))});
    body({mac(DP4, 0, 0xF, v(9), c(2))});
    body({mac(DST, 0, 0xF, v(9), v(9, "yxwz"))});
    body({mac(MIN, 0, 0xF, v(9), c(4))});
    body({mac(MAX, 0, 0xF, v(9), c(4, "xyzw", true))});
    body({mac(SLT, 0, 0xF, v(9), c(4))});
    body({mac(SGE, 0, 0xF, v(9), c(4, "wzyx"))});
    // ARL: a0 = floor(x + 0.001) per vertex, then c[a0 + n]; out of range reads 0.
    { VpInstr m = mac(MOV, 0, 0xF, c(10)); m.a0x = true; body({mac(ARL, 0, 0, v(10, "x")), m}); }
    { VpInstr m = mac(MOV, 0, 0xF, c(189)); m.a0x = true; body({mac(ARL, 0, 0, v(10, "y")), m}); }
    { VpInstr m = mac(MOV, 0, 0xF, c(1)); m.a0x = true; body({mac(ARL, 0, 0, v(10, "z")), m}); }
    // ILU operations.
    body({ilu(IMOV, 0, 0xF, v(9, "yzwx"))});
    body({ilu(RCP, 0, 0xF, v(11, "x"))});
    body({ilu(RCC, 0, 0xF, v(11, "y"))});
    body({ilu(RSQ, 0, 0xF, v(11, "z"))});
    body({ilu(EXP, 0, 0xF, v(12, "x"))});
    body({ilu(LOG, 0, 0xF, v(11, "w"))});
    body({ilu(LIT, 0, 0xF, v(13))});
    // Paired MAC + ILU: the ILU writes R1, the MAC its own register; both read the same C operand.
    {
        VpInstr p = mac(MAD, 2, 0xF, v(11), c(0), v(11, "wzyx"));
        p.ilu = RCP;
        p.ilu_mask = 0xF;
        body({p, mac(ADD, 0, 0xF, r(2), {}, r(1, "xyzw", true))});
    }
    {   // A paired MAC aimed at R1 is dropped: R1.zw keep c5, R1.xy take the ILU result.
        VpInstr p = mac(MOV, 1, 0xF, v(9));
        p.ilu = RSQ;
        p.ilu_mask = 0xC;
        p.c = v(9, "x");
        body({mac(MOV, 1, 0xF, c(5)), p, mac(MUL, 0, 0xF, r(1), v(11))});
    }
    // Write masks: R0 = c5, then R0.xz from v9, then R0.w from the ILU.
    body({mac(MOV, 0, 0xF, c(5)), mac(MOV, 0, 0xA, v(9)), ilu(IMOV, 0, 0x1, v(9, "y"))});
    // R12 reads back oPos; a write to R12 is a write to oPos.
    body({mac(MUL, 0, 0xF, r(12), c(6))});
    {
        std::vector<VpInstr> p{mac(MOV, 12, 0xF, v(0)), mac(MUL, 0, 0xF, r(12), c(6)), map_out()};
        draw(0, p);
    }
    {   // FINAL stops the program: the instruction after it is not run.
        std::vector<VpInstr> p{pos(), mac(MOV, 0, 0xF, v(9)), map_out(), to_o(mac(MOV, 0, 0, c(5)), kOutD0, 0xF)};
        draw(0, p);
    }
    {   // A write to a constant (output to C) is skipped: c7 stays.
        std::vector<std::array<std::uint32_t, 4>> w;
        w.push_back(vp_encode(pos()));
        std::array<std::uint32_t, 4> cw = vp_encode(to_o(mac(MOV, 0, 0, v(9)), 7, 0xF));
        cw[3] &= ~(1u << 11);
        w.push_back(cw);
        w.push_back(vp_encode(mac(MUL, 0, 0xF, v(14), c(7))));
        w.push_back(vp_encode(map_out()));
        load_program(s, 0, w);
        combiner_final(s, 0x04, 0x14u << 8);
        const std::uint32_t first = vertices();
        s.op(0x17FC, 8);
        s.op(0x1810, first | 3u << 24);
        s.op(0x17FC, 0);
        ++tile;
    }
    body({mac(MUL, 0, 0xF, v(9, "x", true), c(0, "y", true))});   // negated scalar swizzles
    body({mac(MUL, 0, 0xF, v(14), c(7))});                        // 0 * inf = 0
    body({ilu(RSQ, 0, 0xF, v(14, "x"))});                         // 1/sqrt(0) = inf (clamped to 1)
    body({ilu(LOG, 0, 0xF, v(14, "x"))});                         // log(0) = -inf (clamped to 0)
    body({ilu(RCP, 0, 0xF, v(14, "y"))});                         // 1/0 = inf
    // oD1 with specular on (shown through v1), then off (v1 = 0, 0, 0, 1).
    s.op(0x03B8, 1);
    draw(0, {pos(), to_o(mac(MOV, 0, 0, v(3)), kOutD0, 0xF), mac(ADD, 0, 0xF, v(9), {}, c(1)),
             [] { VpInstr m = to_o(mac(MAD, 0, 0, r(0), c(100, "x"), c(100, "y")), kOutD1, 0xF); m.final = true; return m; }()},
         0x05);
    s.op(0x03B8, 0);
    draw(0, {pos(), [] { VpInstr m = to_o(mac(MOV, 0, 0, v(9)), kOutD1, 0xF); m.final = true; return m; }()}, 0x05);
    // oT0 through a pass-through stage (colour = clamp(t0)).
    s.op(0x1E70, 4);
    draw(0, {pos(), mac(MUL, 0, 0xF, v(12), c(100, "x")), [] { VpInstr m = to_o(mac(ADD, 0, 0, r(0), {}, c(100, "y")), kOutT0, 0xF); m.final = true; return m; }()},
         0x08);
    s.op(0x1E70, 0);
    // Fog: oFog.x is the distance; linear, then exp2. out = fog * v0 + (1 - fog) * fog colour.
    s.op(0x02A8, 0xFF40C0FFu);
    s.op(0x02A4, 1);
    s.op(0x029C, 0x2601);
    s.opf(0x09C0, 2.0f); s.opf(0x09C4, -1.0f); s.opf(0x09C8, 0.0f);
    {
        load_program(s, 0, std::vector<VpInstr>{pos(), to_o(mac(MOV, 0, 0, v(3)), kOutD0, 0xF),
                                                [] { VpInstr m = to_o(mac(MOV, 0, 0, v(14, "z")), kOutFog, 0xF); m.final = true; return m; }()});
        combiner_final(s, 0x13u << 24 | 0x04u << 16 | 0x03u << 8, 0x14u << 8);
        const std::uint32_t first = vertices();
        s.op(0x17FC, 8); s.op(0x1810, first | 3u << 24); s.op(0x17FC, 0);
        ++tile;
        s.op(0x029C, 0x801);
        s.opf(0x09C0, 1.5f); s.opf(0x09C4, 0.4f);
        const std::uint32_t f2 = vertices();
        s.op(0x17FC, 8); s.op(0x1810, f2 | 3u << 24); s.op(0x17FC, 0);
        ++tile;
    }
    s.op(0x02A4, 0);
    // Skinning: oPos = (M0 v0) w.x + (M1 v0) w.y, colour from v3.
    draw(0, {mac(DP4, 2, 0x8, v(0), c(20)), mac(DP4, 2, 0x4, v(0), c(21)), mac(DP4, 2, 0x2, v(0), c(22)),
             mac(DP4, 2, 0x1, v(0), c(23)), mac(DP4, 3, 0x8, v(0), c(24)), mac(DP4, 3, 0x4, v(0), c(25)),
             mac(DP4, 3, 0x2, v(0), c(26)), mac(DP4, 3, 0x1, v(0), c(27)), mac(MUL, 2, 0xF, r(2), v(1, "x")),
             to_o(mac(MAD, 0, 0, r(3), v(1, "y"), r(2)), kOutPos, 0xF),
             [] { VpInstr m = to_o(mac(MOV, 0, 0, v(3)), kOutD0, 0xF); m.final = true; return m; }()});
    // Lighting: ambient + diffuse * max(N.L, 0) + specular * LIT's power term.
    draw(0, {pos(), mac(DP3, 1, 0x8, v(2), c(30)), mac(DP3, 1, 0x4, v(2), c(34)), mac(MOV, 1, 0x1, c(35)),
             ilu(LIT, 2, 0xF, r(1)), mac(MUL, 3, 0xF, r(2, "y"), c(33)), mac(ADD, 0, 0xF, r(3), {}, c(32)),
             mac(MUL, 3, 0xF, r(2, "z"), c(36)),
             [] { VpInstr m = to_o(mac(ADD, 0, 0, r(0), {}, r(3)), kOutD0, 0xF); m.final = true; return m; }()});
    // Program start slot other than 0; then a program without FINAL at the end of program memory.
    {
        std::vector<VpInstr> p{pos(), mac(MAD, 0, 0xF, v(12), c(3), c(3, "wzyx")), map_out()};
        draw(50, p);
        std::vector<VpInstr> q{pos(), mac(MUL, 0, 0xF, v(12), c(4)), mac(ADD, 0, 0xF, r(0), {}, c(5)), map_out()};
        q.back().final = false;
        draw(kVpMaxInstructions - 4, q);
    }
    // Inline array and index list (the other two vertex sources).
    {
        load_program(s, 0, std::vector<VpInstr>{pos(), mac(DP4, 0, 0xF, v(9), c(3)), map_out()});
        combiner_final(s, 0x04, 0x14u << 8);
        vertices();
        s.op(0x17FC, 8);
        for (std::uint32_t w : words_of_tile) s.op(0x1818, w);
        s.op(0x17FC, 0);
        ++tile;
        const std::uint32_t f = vertices();
        s.op(0x17FC, 8);
        s.op(0x1800, f | (f + 1) << 16);
        s.op(0x1800, (f + 2) | (f + 3) << 16);
        s.op(0x17FC, 0);
        ++tile;
    }
    // Outputs the fragment stage ignores (oB0, oPts) and an ILU result routed straight to oD0.
    body({to_o(mac(MOV, 0, 0, v(9)), kOutB0, 0xF), to_o(mac(MOV, 0, 0, v(9)), kOutPts, 0xF), mac(MOV, 0, 0xF, v(12))});
    draw(0, {pos(), [] { VpInstr m = to_o(ilu(RCP, 0, 0, v(11, "x")), kOutD0, 0xF, true); m.final = true; return m; }()});
    {   // Paired, the MAC writing a register and the ILU (EXP) going to oD0.
        VpInstr p = to_o(mac(MAD, 0, 0xF, v(12), c(0), c(0)), kOutD0, 0xF, true);
        p.ilu = EXP;
        p.final = true;
        draw(0, {pos(), p});
    }
    s.op(0x1E94, 0);
    s.op(0x012C, 0);
    return s;
}

// Bump-env (NGB_PGRAPH_BUMPMAP=1): stage 0 is an SZ_G8B8 du/dv map with du = 0, dv = 1 (G = 127) everywhere, stage 1
// the checker of put_texture in mode BUMPENVMAP (bump) or project2d, m10 = 1/8 (the fourth matrix method: the order is
// m00 m01 m11 m10): bumped, every pixel reads the checker one texel to the right. The combiner outputs t1.
// read_dudv: the final combiner outputs the du/dv stage itself (out = t0, alpha t0.a) over a flat map (du = dv = 0),
// like the level-2 lake of the rc11 console report: must draw (0, 0, 0), never the constant red of r = 1.
// lum: stage 1 is BUMPENVMAP_LUMINANCE with scale 0.5, offset 0.25 over the G8B8 map (no luminance of its own): rgb
// times 0.75, clamp(scale + offset), as when its r decoded to 1.
inline Stream scene_bumpenv(bool bump, bool read_dudv = false, bool lum = false) {
    Stream s;
    s.name = read_dudv ? "nv_bumpenv_dudv" : "nv_bumpenv";
    surface_setup(s, 0x0);
    clear(s, 0xFF202020u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    put_texture(s.ram, 0x8000);
    for (int i = 0; i < 64; ++i) {   // du = 0, dv = 1 everywhere
        s.ram.bytes[0x8400 + 2 * i] = 0x00;
        s.ram.bytes[0x8400 + 2 * i + 1] = read_dudv ? 0x00 : 0x7F;
    }
    s.op(0x0184, 0x2000);
    // Stage 0: the du/dv map (SZ_G8B8 8x8); stage 1: the checker (SZ_A8R8G8B8 8x8), nearest, clamped.
    s.op(0x1B00, 0x8400);
    s.op(0x1B04, 1u | 2u << 4 | 0x28u << 8 | 1u << 16 | 3u << 20 | 3u << 24);
    s.op(0x1B08, 0x00030303);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B14, 0x01010000);
    s.op(0x1B40, 0x8000);
    s.op(0x1B44, 1u | 2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24);
    s.op(0x1B48, 0x00030303);
    s.op(0x1B4C, 1u << 30);
    s.op(0x1B54, 0x01010000);
    s.opf(0x1B68, 0.0f);   // SET_TEXTURE_SET_BUMP_ENV_MAT stage 1 (0x1B28 + 64): m00 m01 m11 m10
    s.opf(0x1B6C, 0.0f);
    s.opf(0x1B70, 0.0f);
    s.opf(0x1B74, 0.125f);
    s.opf(0x1B78, 0.5f);    // SET_TEXTURE_SET_BUMP_ENV_SCALE stage 1
    s.opf(0x1B7C, 0.25f);   // SET_TEXTURE_SET_BUMP_ENV_OFFSET stage 1
    s.op(0x1E70, 1u | (bump ? (lum ? 7u : 6u) : 1u) << 5);
    if (read_dudv)
        combiner_final(s, 0x08, 0x18u << 8);   // out = t0 (the du/dv stage), alpha t0.a
    else
        combiner_final(s, 0x09, 0x19u << 8);   // out = t1
    attr_formats(s, 4, false, 2, 32);
    s.op(0x1760 + 4 * 10, 2u | 2u << 4 | 32u << 8);   // texcoord 1
    s.op(0x019C, 0x3000);
    s.op(0x1720 + 0, 0x1000);
    s.op(0x1720 + 4 * 9, 0x1000 + 16);
    s.op(0x1720 + 4 * 10, 0x1000 + 24);
    const float quad[4][8] = {{0, 0, 0, 1, 0, 0, 0, 0}, {48, 0, 0, 1, 1, 0, 1, 0},
                              {48, 48, 0, 1, 1, 1, 1, 1}, {0, 48, 0, 1, 0, 1, 0, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(0x1000 + 32 * v + 4 * k, quad[v][k]);
    s.op(0x17FC, 8);
    s.op(0x1810, 0 | 3u << 24);
    s.op(0x17FC, 0);
    s.op(0x012C, 0);
    return s;
}

// Shadow-map stage (texture shader mode 2 over LU_IMAGE_DEPTH_X8_Y24_FIXED, format 0x2E): a 16x16 depth texture with a
// gradient, drawn with out = t0 over a grey clear as a PROJECT3D stage (left) and as a PROJECT2D stage (right). Legacy:
// both sample (0, 0, 0, 1) (black, today's image). Lit ("simple shadows", NGB_PGRAPH_SHADOWS=lit): the PROJECT3D
// stage samples (1, 1, 1, 1) (white); the PROJECT2D one stays black (an undecoded texture, not a shadow compare).
// The depth compare itself is not modelled (RENDERER.md "Shadow maps").
inline Stream scene_shadow(bool lit) {
    Stream s;
    s.name = lit ? "nv_shadow_lit" : "nv_shadow_legacy";
    s.shadows_lit = lit;
    surface_setup(s, 0x0);
    clear(s, 0xFF606060u, 0, 0, kW - 1, kH - 1, 0xF0);
    ff_identity(s);
    for (int i = 0; i < 16 * 16; ++i) s.ram.put32(0x8000 + 4 * static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(i) * 0x10000u);
    s.op(0x0184, 0x2000);
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x2Eu << 8 | 1u << 16);   // LU_IMAGE_DEPTH_X8_Y24_FIXED, one level
    s.op(0x1B08, 0x00030303);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B10, 64u << 16);       // pitch
    s.op(0x1B1C, 16u << 16 | 16u); // 16 x 16
    s.op(0x1B14, 0x01010000);
    s.op(0x1E70, 2);               // stage 0: PROJECT3D
    combiner_final(s, 0x08, 0x18u << 8);   // out = t0
    s.op(0x019C, 0x3000);
    attr_formats(s, 4, false, 4, 32);
    tex_quad(s, 4, 4, 28, 28, 16, 16, 0x1000);
    s.op(0x1E70, 1);               // stage 0 back to PROJECT2D: the same depth texture is undecoded (0, 0, 0, 1)
    tex_quad(s, 36, 4, 60, 28, 16, 16, 0x1100);
    s.op(0x012C, 0);
    return s;
}

// Map shadows (NGB_PGRAPH_SHADOWS=map): a shadow pass draws two blocks into a Z24S8 zeta buffer at 0x8000 (colour writes
// off): depth 0.25 at x 4-27, depth 0.75 at x 36-59 (rows 4-43), 1.0 (the clear) elsewhere. The main pass samples that
// buffer as LU_IMAGE_DEPTH_X8_Y24_FIXED (0x2E, texel coordinates) with texture shader mode 2 and r = 0.5 * clip max:
// - rows 0-23: SET_SHADOW_DEPTH_FUNC GEQUAL, nearest, one texel per pixel: texel >= 0.5 is white, so the 0.25 block is
//   black (in shadow) and the 0.75 block and the cleared depth are white;
// - rows 24-47: LESS, linear (2x2 PCF), magnified 2x over the map's left half: the 0.25 block is white, the rest black,
//   with 1/4 and 3/4 greys on the block's edges (the compare results are blended, never the depths).
inline void shadow_quad(Stream& s, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1, float r,
                        std::uint32_t at) {
    const float q[4][8] = {{x0, y0, 0, 1, s0, t0, r, 1}, {x1, y0, 0, 1, s1, t0, r, 1},
                           {x1, y1, 0, 1, s1, t1, r, 1}, {x0, y1, 0, 1, s0, t1, r, 1}};
    for (int v = 0; v < 4; ++v)
        for (int k = 0; k < 8; ++k) s.ram.putf(at + 32 * v + 4 * k, q[v][k]);
    s.op(0x1720 + 0, at);
    s.op(0x1720 + 4 * 9, at + 16);
    s.op(0x17FC, 8);
    s.op(0x1810, 0 | 3u << 24);
    s.op(0x17FC, 0);
}

inline Stream scene_shadow_map() {
    Stream s;
    s.name = "nv_shadow_map";
    s.shadows_map = true;
    s.scale_check = false;   // the PCF greys sit on texel edges that move with the internal resolution
    // Shadow pass: colour surface 0x4000 (writes off), zeta 0x8000.
    surface_setup(s, 0x4000);
    s.op(0x0198, 0x1000);                       // SET_CONTEXT_DMA_ZETA
    s.op(0x0208, 0x08 | 2u << 4 | 1u << 8);     // A8R8G8B8, Z24S8, pitch
    s.op(0x0214, 0x8000);
    s.op(0x1D8C, 0xFFFFFF00u);                  // depth 1.0
    clear(s, 0xFF000000u, 0, 0, kW - 1, kH - 1, 0xF3);
    ff_identity(s);
    combiner_final(s, 0x04, 0x14u << 8);
    s.op(0x030C, 1);
    s.op(0x0354, 0x201);   // LESS
    s.op(0x035C, 1);
    s.op(0x0358, 0);       // colour writes off: a depth-only pass
    rect(s, 4, 4, 28, 44, 0.25f * kZr, 0xFFFFFFFFu);
    rect(s, 36, 4, 60, 44, 0.75f * kZr, 0xFFFFFFFFu);
    s.op(0x0358, 0x01010101);
    s.op(0x030C, 0);
    // Main pass: colour 0x0, no zeta; stage 0 = the zeta buffer as a depth texture.
    surface_setup(s, 0x0);
    clear(s, 0xFF606060u, 0, 0, kW - 1, kH - 1, 0xF0);
    s.op(0x0184, 0x2000);
    s.op(0x1B00, 0x8000);
    s.op(0x1B04, 1u | 2u << 4 | 0x2Eu << 8 | 1u << 16);   // LU_IMAGE_DEPTH_X8_Y24_FIXED, one level
    s.op(0x1B08, 0x00030303);
    s.op(0x1B0C, 1u << 30);
    s.op(0x1B10, static_cast<std::uint32_t>(kW * 4) << 16);
    s.op(0x1B1C, static_cast<std::uint32_t>(kW) << 16 | static_cast<std::uint32_t>(kH));
    s.op(0x1E70, 2);                            // stage 0: PROJECT3D
    combiner_final(s, 0x08, 0x18u << 8);        // out = t0
    attr_formats(s, 4, false, 4, 32);
    s.op(0x1E6C, 0x206);                        // SET_SHADOW_DEPTH_FUNC GEQUAL
    s.op(0x1B14, 0x01010000);                   // nearest
    shadow_quad(s, 0, 0, kW, 24, 0, 0, kW, 24, 0.5f * kZr, 0xC000);
    s.op(0x1E6C, 0x201);                        // LESS
    s.op(0x1B14, 0x02020000);                   // linear: 2x2 PCF
    shadow_quad(s, 0, 24, kW, kH, 0, 12, kW / 2, 36, 0.5f * kZr, 0xC100);
    s.op(0x012C, 0);
    return s;
}

inline std::vector<Stream> all_scenes() {
    return {scene_clear(), scene_triangle(), scene_textured_quad(), scene_depth_stencil(), scene_cull_alpha(),
            scene_near_clip(), scene_palette(), scene_ff_fog_texgen(), scene_mip_yuv(), scene_lod_bias(), scene_rtt(), scene_ff_light(),
            scene_ff_gpu_light(), scene_ff_gpu_texgen(), scene_dxt(), scene_dxt_small_mips(), scene_two_sided(), scene_window_clip(),
            scene_vp_ops(), scene_shadow(false), scene_shadow(true), scene_shadow_map()};
}

// ADR 0028 option 4: random register-combiner configurations (1-8 stages, mux, dot products, every final-combiner
// input) drawn as 48 tiles of 8x8 straight through an NvRenderer, with varying v0/v1, pass-through texture
// coordinates and fog. The CPU reference writes golden/nv_combiner_grid.pam; the Vulkan test draws the grid with the
// specialised combiner pipelines and with the uber combiner.
inline ngb::gfx::NvSurface combiner_grid(ngb::gfx::NvRenderer& r) {
    using namespace ngb::gfx;
    NvSurface s;
    s.color_offset = 0xA000;
    s.w = kW;
    s.h = kH;
    s.color_format = 0x08;
    r.clear(s, IRect{0, 0, kW, kH}, Vec4{0, 0, 0, 1}, 0xF);
    Rng rng(0xADB028ull);
    for (int i = 0; i < 48; ++i) {
        NvDrawState st;
        st.combiner = random_config(rng, 1 + i % 8);
        st.fog_color = Vec4{0.9, 0.3, 0.6, 1.0};
        for (auto& t : st.stages) t.mode = NvTexMode::PassThru;
        const float x0 = static_cast<float>(i % 8) * 8, y0 = static_cast<float>(i / 8) * 8;
        auto vx = [&](float u, float v) {
            NvVertex n;
            n.pos[0] = 2.0f * (x0 + 8 * u) / kW - 1.0f;
            n.pos[1] = 2.0f * (y0 + 8 * v) / kH - 1.0f;
            n.pos[2] = 0.5f;
            const float a = 0.1f + 0.8f * u, b = 0.1f + 0.8f * v;
            const float v0[4] = {a, b, 1.0f - a, 0.3f + 0.6f * b}, v1[4] = {b, 1.0f - b, a, a};
            std::memcpy(n.v0, v0, sizeof v0);
            std::memcpy(n.v1, v1, sizeof v1);
            for (int t = 0; t < 4; ++t) {
                n.t[t][0] = t & 1 ? b : a;
                n.t[t][1] = t & 2 ? 1.0f - a : b;
                n.t[t][3] = 1.0f;
            }
            n.fog = 0.2f + 0.6f * a;
            return n;
        };
        const NvVertex q[4] = {vx(0, 0), vx(1, 0), vx(1, 1), vx(0, 1)};
        r.draw(s, st, {q[0], q[1], q[2], q[0], q[2], q[3]});
    }
    return s;
}

// Runs a stream through a Kelvin decoder bound to renderer `r`; returns the image presented by the last flip.
inline bool run(Stream& s, ngb::gfx::NvRenderer& r, ngb::gfx::Image* out, ngb::gfx::KelvinStats* stats = nullptr) {
    ngb::gfx::Kelvin k(r, &s.ram);
    k.set_shadow_policy(s.shadows_map   ? ngb::gfx::Kelvin::ShadowPolicy::Map
                        : s.shadows_lit ? ngb::gfx::Kelvin::ShadowPolicy::Lit
                                        : ngb::gfx::Kelvin::ShadowPolicy::Legacy);
    bool got = false;
    k.set_present([&](const ngb::gfx::NvSurface& surf) { got = r.read(surf, out); });
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    if (stats) *stats = k.stats();
    return got;
}

}  // namespace ngbt_nv
