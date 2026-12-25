// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay on the GPU, the part that is not a graphics API (RC13 plan C(d), ADR 0048): the glyph atlas (which cell holds
// which code point, what still has to be uploaded) and the batch builder that turns an overlay::DrawList into two-triangle quads
// over that atlas. A backend (Vulkan's VkCompositor today, a deko3d pass next) keeps the actual image and draw call; it uploads the
// cells this module hands out and draws the vertices it builds. No graphics type here.
//
// Atlas: kOverlayAtlasCols x kOverlayAtlasRows cells of 8x16, one coverage byte per texel (255 inside a glyph pixel, 0 outside).
// Cell 0 is solid (rectangles sample its centre). A cell is "uploaded" by the backend when it appears in `uploads`:
// upload = cell << 21 | code point (cell 0 = the solid cell, its code point is ignored).
#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "../overlay/drawlist.hpp"
#include "../overlay/font.hpp"

namespace ngb::present {

constexpr int kOverlayAtlasCols = 128, kOverlayAtlasRows = 16;
constexpr int kOverlayAtlasCells = kOverlayAtlasCols * kOverlayAtlasRows;   // 2048 glyphs of 8x16
constexpr int kOverlayAtlasW = kOverlayAtlasCols * overlay::kGlyphW, kOverlayAtlasH = kOverlayAtlasRows * overlay::kGlyphH;
constexpr int kOverlayCellBytes = overlay::kGlyphW * overlay::kGlyphH;

// One corner of a quad: pixel position, atlas texel position (cell centre for rectangles), colour packed r | g << 8 | b << 16 | a << 24.
struct OverlayVertex {
    float x, y, u, v;
    std::uint32_t rgba;
};

std::uint32_t overlay_pack_color(overlay::Color c);
// The coverage bytes (kOverlayCellBytes, row-major 8x16) of one entry of `uploads`.
void overlay_fill_cell(std::uint32_t upload, std::uint8_t* px);

class OverlayBatch {
public:
    // Quads (6 vertices each, painter's order) for every rectangle and glyph of `dl`; cells newly needed are appended to
    // `uploads`. A glyph with no free atlas cell this frame is skipped once (recycle_if_nearly_full() frees the atlas before the
    // next frame).
    void build(const overlay::DrawList& dl, std::vector<OverlayVertex>* verts, std::vector<std::uint32_t>* uploads);
    // Call once per frame before build(): when the atlas is nearly full every glyph is forgotten (the backend rewrites cells after a
    // barrier that orders the copies after every earlier frame's reads). True when it recycled.
    bool recycle_if_nearly_full();
    // Forget everything (the backend's atlas image was destroyed).
    void reset();

private:
    int glyph_slot(std::uint32_t cp, std::vector<std::uint32_t>* uploads);
    std::unordered_map<std::uint32_t, int> glyphs_;   // code point -> cell (-1: empty glyph, no quad)
    int next_cell_ = 1;
};

}  // namespace ngb::present
