// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic Kelvin method streams (written by us, no game data) for the first renderer slice (ADR 0025): a clear,
// a vertex-program triangle from an inline array, and textured quads from a vertex buffer and an index list. Used by
// tests/gfx/test_kelvin.cpp (CPU reference, goldens) and tests/pgraph/test_vk_renderer.cpp (Vulkan vs goldens).
#pragma once
#include "../../src/gfx/kelvin.hpp"
#include "../../src/gfx/nv_texture.hpp"
#include "../../src/gfx/nv_vertex_program.hpp"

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

inline std::vector<Stream> all_scenes() { return {scene_clear(), scene_triangle(), scene_textured_quad()}; }

// Runs a stream through a Kelvin decoder bound to renderer `r`; returns the image presented by the last flip.
inline bool run(Stream& s, ngb::gfx::NvRenderer& r, ngb::gfx::Image* out, ngb::gfx::KelvinStats* stats = nullptr) {
    ngb::gfx::Kelvin k(r, &s.ram);
    bool got = false;
    k.set_present([&](const ngb::gfx::NvSurface& surf) { got = r.read(surf, out); });
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    if (stats) *stats = k.stats();
    return got;
}

}  // namespace ngbt_nv
