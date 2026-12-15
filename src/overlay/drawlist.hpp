// SPDX-License-Identifier: GPL-3.0-or-later
// Renderer-agnostic draw list: filled rectangles and bitmap-font text, in pixels of the target surface, painter's
// order. A backend (the Switch presenter, the software rasteriser in raster.hpp) replays it. No clipping commands on
// purpose: the view only emits what fits.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "font.hpp"

namespace ngb::overlay {

struct Color {
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
    bool operator==(const Color& o) const { return r == o.r && g == o.g && b == o.b && a == o.a; }
};
constexpr Color rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255) { return Color{r, g, b, a}; }

enum class CmdType : std::uint8_t { Rect, Text };

struct DrawCmd {
    CmdType type = CmdType::Rect;
    int x = 0, y = 0;
    int w = 0, h = 0;          // Rect size
    int scale = 1;             // Text: integer pixel multiplier of the 8x16 cell
    Color color;
    std::uint32_t str_off = 0;  // Text: offset and byte length into DrawList::text_pool
    std::uint32_t str_len = 0;
};

class DrawList {
public:
    void clear() { cmds.clear(); text_pool.clear(); }
    void rect(int x, int y, int w, int h, Color c);
    void frame(int x, int y, int w, int h, int thickness, Color c);  // outline, drawn inside the box
    void text(int x, int y, int scale, Color c, const std::string& utf8);
    const std::string& string_of(const DrawCmd& c, std::string* tmp) const;  // copies into *tmp, returns it

    std::vector<DrawCmd> cmds;
    std::string text_pool;
};

inline int text_width(int chars, int scale) { return chars * kGlyphW * scale; }
inline int text_width(const std::string& utf8, int scale) { return utf8_length(utf8.c_str()) * kGlyphW * scale; }
inline int text_height(int scale) { return kGlyphH * scale; }

// Shortens to at most max_chars code points, ending in "..." when cut.
std::string fit_text(const std::string& utf8, int max_chars);

}  // namespace ngb::overlay
