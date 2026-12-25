// SPDX-License-Identifier: GPL-3.0-or-later
// The backend-neutral overlay batch (src/present/overlay_draw.hpp): quads for rectangles and glyphs, the atlas cell bookkeeping, the
// recycling and the coverage bytes of a cell. Synthetic draw lists only.
#define NGB_TEST_NAME "overlay_draw"
#include "../platform/check.hpp"

#include <set>

#include "../../src/present/overlay_draw.hpp"

using namespace ngb;
using namespace ngb::present;

static overlay::DrawList sample() {
    overlay::DrawList dl;
    dl.rect(10, 20, 100, 40, overlay::rgba(1, 2, 3, 255));
    dl.text(12, 22, 2, overlay::rgba(255, 255, 255, 255), "Ab A");   // 'A' twice, a space
    return dl;
}

TEST(rectangles_and_glyphs_become_quads_and_cells_upload_once) {
    OverlayBatch b;
    std::vector<OverlayVertex> v;
    std::vector<std::uint32_t> up;
    b.build(sample(), &v, &up);
    CHECK(v.size() == 6u * 4u);   // 1 rect + 'A', 'b', 'A' (the space has no quad)
    CHECK(up.size() == 2u);       // 'A' and 'b', each once
    CHECK(v[0].x == 10.0f && v[0].y == 20.0f && v[0].u == 0.5f && v[0].rgba == overlay_pack_color(overlay::rgba(1, 2, 3, 255)));
    CHECK(v[2].x == 110.0f && v[2].y == 60.0f);   // the rect's far corner
    const OverlayVertex& g = v[6];                 // first glyph quad: pen at x 12, 8x16 at scale 2
    CHECK(g.x == 12.0f && g.y == 22.0f && v[8].x == 28.0f && v[8].y == 54.0f);
    // the same text again needs no new cells
    std::vector<OverlayVertex> v2;
    std::vector<std::uint32_t> up2;
    b.build(sample(), &v2, &up2);
    CHECK(v2.size() == v.size() && up2.empty());
    for (std::size_t i = 0; i < v.size(); ++i) CHECK(v[i].x == v2[i].x && v[i].u == v2[i].u && v[i].rgba == v2[i].rgba);
    // texel coordinates stay inside the atlas
    for (const OverlayVertex& x : v) CHECK(x.u >= 0 && x.u <= kOverlayAtlasW && x.v >= 0 && x.v <= kOverlayAtlasH);
}

TEST(transparent_and_empty_commands_make_nothing) {
    OverlayBatch b;
    overlay::DrawList dl;
    dl.rect(0, 0, 10, 10, overlay::rgba(1, 1, 1, 0));
    dl.rect(0, 0, 0, 10, overlay::rgba(1, 1, 1, 255));
    dl.text(0, 0, 1, overlay::rgba(1, 1, 1, 0), "x");
    std::vector<OverlayVertex> v;
    std::vector<std::uint32_t> up;
    b.build(dl, &v, &up);
    CHECK(v.empty() && up.empty());
}

TEST(a_full_atlas_skips_glyphs_and_recycling_gives_the_cells_back) {
    OverlayBatch b;
    std::vector<OverlayVertex> v;
    std::vector<std::uint32_t> up;
    std::set<std::uint32_t> cells;
    // fill the atlas with distinct glyphs (Latin-1 letters, CJK is not in the font: those are boxes, still cells)
    for (std::uint32_t cp = 0x21; cp < 0x21 + 1900 && !b.recycle_if_nearly_full(); ++cp) {
        overlay::DrawList dl;
        std::string s;
        // encode cp as UTF-8
        if (cp < 0x80) s += static_cast<char>(cp);
        else if (cp < 0x800) { s += static_cast<char>(0xC0 | (cp >> 6)); s += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { s += static_cast<char>(0xE0 | (cp >> 12)); s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); s += static_cast<char>(0x80 | (cp & 0x3F)); }
        dl.text(0, 0, 1, overlay::rgba(9, 9, 9, 255), s);
        b.build(dl, &v, &up);
    }
    for (std::uint32_t u : up) CHECK(cells.insert(u >> 21).second);   // never the same cell twice
    CHECK(!cells.empty() && *cells.rbegin() < static_cast<std::uint32_t>(kOverlayAtlasCells) && *cells.begin() >= 1u);
    CHECK(cells.size() == static_cast<std::size_t>(kOverlayAtlasCells - 256));   // the loop stopped when the atlas recycled itself
    b.reset();
    std::vector<std::uint32_t> up3;
    std::vector<OverlayVertex> v3;
    b.build(sample(), &v3, &up3);
    CHECK(up3.size() == 2u && (up3[0] >> 21) == 1u);   // cells start again at 1
}

TEST(cell_coverage_bytes_follow_the_font_and_cell_zero_is_solid) {
    std::uint8_t px[kOverlayCellBytes];
    overlay_fill_cell(0, px);
    bool solid = true;
    for (std::uint8_t c : px) solid = solid && c == 255;
    CHECK(solid);
    overlay_fill_cell((5u << 21) | 'A', px);
    std::uint8_t rows[overlay::kGlyphH];
    CHECK(overlay::glyph_rows('A', rows));
    bool same = true;
    for (int y = 0; y < overlay::kGlyphH; ++y)
        for (int x = 0; x < overlay::kGlyphW; ++x) same = same && px[y * overlay::kGlyphW + x] == ((rows[y] & (0x80 >> x)) ? 255 : 0);
    CHECK(same);
}
