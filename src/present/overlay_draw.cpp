// SPDX-License-Identifier: GPL-3.0-or-later
#include "overlay_draw.hpp"

#include <cstring>
#include <string>

namespace ngb::present {

std::uint32_t overlay_pack_color(overlay::Color c) {
    return static_cast<std::uint32_t>(c.r) | static_cast<std::uint32_t>(c.g) << 8 | static_cast<std::uint32_t>(c.b) << 16 |
           static_cast<std::uint32_t>(c.a) << 24;
}

void overlay_fill_cell(std::uint32_t upload, std::uint8_t* px) {
    const int cell = static_cast<int>(upload >> 21);
    std::uint8_t rows[overlay::kGlyphH];
    if (cell == 0) std::memset(rows, 0xFF, sizeof rows);
    else overlay::glyph_rows(upload & 0x1FFFFFu, rows);
    for (int y = 0; y < overlay::kGlyphH; ++y)
        for (int x = 0; x < overlay::kGlyphW; ++x) px[y * overlay::kGlyphW + x] = (rows[y] & (0x80 >> x)) ? 255 : 0;
}

void OverlayBatch::reset() {
    glyphs_.clear();
    next_cell_ = 1;
}

bool OverlayBatch::recycle_if_nearly_full() {
    if (next_cell_ <= kOverlayAtlasCells - 256) return false;
    reset();
    return true;
}

// Atlas cell of a code point; queues its upload the first time. -1 when the glyph is empty (a space) or the atlas
// has no free cell this frame.
int OverlayBatch::glyph_slot(std::uint32_t cp, std::vector<std::uint32_t>* uploads) {
    auto it = glyphs_.find(cp);
    if (it != glyphs_.end()) return it->second;
    std::uint8_t rows[overlay::kGlyphH];
    overlay::glyph_rows(cp, rows);
    bool any = false;
    for (std::uint8_t r : rows) any = any || r != 0;
    if (!any) {
        glyphs_.emplace(cp, -1);
        return -1;
    }
    if (next_cell_ >= kOverlayAtlasCells) return -1;
    const int cell = next_cell_++;
    glyphs_.emplace(cp, cell);
    uploads->push_back(static_cast<std::uint32_t>(cell) << 21 | (cp & 0x1FFFFFu));
    return cell;
}

void OverlayBatch::build(const overlay::DrawList& dl, std::vector<OverlayVertex>* v, std::vector<std::uint32_t>* uploads) {
    auto quad = [&](float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, std::uint32_t c) {
        const OverlayVertex a{x0, y0, u0, v0, c}, b{x1, y0, u1, v0, c}, cc{x1, y1, u1, v1, c}, d{x0, y1, u0, v1, c};
        v->insert(v->end(), {a, b, cc, a, cc, d});
    };
    std::string tmp;
    for (const overlay::DrawCmd& c : dl.cmds) {
        const std::uint32_t col = overlay_pack_color(c.color);
        if (c.color.a == 0) continue;
        if (c.type == overlay::CmdType::Rect) {
            if (c.w <= 0 || c.h <= 0) continue;
            quad(float(c.x), float(c.y), float(c.x + c.w), float(c.y + c.h), 0.5f, 0.5f, 0.5f, 0.5f, col);   // solid cell 0
            continue;
        }
        const std::string& s = dl.string_of(c, &tmp);
        const char* p = s.c_str();
        const char* end = p + s.size();
        int pen = c.x;
        const int gw = overlay::kGlyphW * c.scale, gh = overlay::kGlyphH * c.scale;
        while (p < end) {
            const std::uint32_t cp = overlay::next_codepoint(&p, end);
            const int cell = glyph_slot(cp, uploads);
            if (cell > 0) {
                const float u0 = float((cell % kOverlayAtlasCols) * overlay::kGlyphW), v0 = float((cell / kOverlayAtlasCols) * overlay::kGlyphH);
                quad(float(pen), float(c.y), float(pen + gw), float(c.y + gh), u0, v0, u0 + overlay::kGlyphW, v0 + overlay::kGlyphH, col);
            }
            pen += gw;
        }
    }
}

}  // namespace ngb::present
