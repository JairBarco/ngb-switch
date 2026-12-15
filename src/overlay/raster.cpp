// SPDX-License-Identifier: GPL-3.0-or-later
#include "raster.hpp"

#include <algorithm>
#include <cstdlib>

namespace ngb::overlay {

Image::Image(int w_, int h_, Color fill) : w(w_), h(h_), rgba(static_cast<std::size_t>(w_) * h_ * 4) {
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) set(x, y, fill);
}

Color Image::at(int x, int y) const {
    const std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * w + x) * 4];
    return Color{p[0], p[1], p[2], p[3]};
}

void Image::set(int x, int y, Color c) {
    std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * w + x) * 4];
    p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = c.a;
}

void blend_pixel(Image& img, int x, int y, Color c) {
    if (x < 0 || y < 0 || x >= img.w || y >= img.h) return;
    if (c.a == 255) { img.set(x, y, c); return; }
    std::uint8_t* p = &img.rgba[(static_cast<std::size_t>(y) * img.w + x) * 4];
    const unsigned a = c.a;
    p[0] = static_cast<std::uint8_t>((c.r * a + p[0] * (255 - a) + 127) / 255);
    p[1] = static_cast<std::uint8_t>((c.g * a + p[1] * (255 - a) + 127) / 255);
    p[2] = static_cast<std::uint8_t>((c.b * a + p[2] * (255 - a) + 127) / 255);
    p[3] = static_cast<std::uint8_t>(std::min(255u, a + p[3] * (255 - a) / 255));
}

static void fill_rect(Image& img, int x, int y, int w, int h, Color c) {
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(img.w, x + w), y1 = std::min(img.h, y + h);
    for (int yy = y0; yy < y1; ++yy)
        for (int xx = x0; xx < x1; ++xx) blend_pixel(img, xx, yy, c);
}

void render(const DrawList& dl, Image& img) {
    std::string tmp;
    for (const DrawCmd& c : dl.cmds) {
        if (c.type == CmdType::Rect) {
            fill_rect(img, c.x, c.y, c.w, c.h, c.color);
            continue;
        }
        const std::string& s = dl.string_of(c, &tmp);
        const char* p = s.c_str();
        const char* end = p + s.size();
        int pen = c.x;
        while (p < end) {
            std::uint32_t cp = next_codepoint(&p, end);
            std::uint8_t rows[kGlyphH];
            glyph_rows(cp, rows);
            for (int gy = 0; gy < kGlyphH; ++gy) {
                if (!rows[gy]) continue;
                for (int gx = 0; gx < kGlyphW; ++gx) {
                    if (rows[gy] & (0x80 >> gx))
                        fill_rect(img, pen + gx * c.scale, c.y + gy * c.scale, c.scale, c.scale, c.color);
                }
            }
            pen += kGlyphW * c.scale;
        }
    }
}

void fill_test_backdrop(Image& img) {
    for (int y = 0; y < img.h; ++y) {
        for (int x = 0; x < img.w; ++x) {
            int t = img.h > 1 ? y * 255 / (img.h - 1) : 0;
            int r = 40 + t / 4, g = 70 + t / 3, b = 120 - t / 4;
            if ((x % 64) == 0 || (y % 64) == 0) { r += 12; g += 12; b += 12; }
            img.set(x, y, Color{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g), static_cast<std::uint8_t>(b), 255});
        }
    }
}

long diff_pixels(const Image& a, const Image& b, int tol) {
    if (a.w != b.w || a.h != b.h) return static_cast<long>(std::max(a.w, b.w)) * std::max(a.h, b.h);
    long n = 0;
    for (std::size_t i = 0; i < a.rgba.size(); i += 4) {
        bool d = false;
        for (int k = 0; k < 4; ++k)
            if (std::abs(static_cast<int>(a.rgba[i + k]) - static_cast<int>(b.rgba[i + k])) > tol) d = true;
        if (d) ++n;
    }
    return n;
}

}  // namespace ngb::overlay
