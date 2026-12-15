// SPDX-License-Identifier: GPL-3.0-or-later
// Software rasteriser backend: replays a DrawList into an RGBA8 image (straight alpha blending onto the existing
// pixels, clipped to the image). Used by tests (golden PNG comparison) and tools/ngb-menu-preview. Deterministic:
// integer maths only, so goldens are identical on every host.
#pragma once
#include <cstdint>
#include <vector>

#include "drawlist.hpp"

namespace ngb::overlay {

struct Image {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;  // w*h*4
    Image() = default;
    Image(int w_, int h_, Color fill = Color{0, 0, 0, 255});
    Color at(int x, int y) const;
    void set(int x, int y, Color c);
};

void blend_pixel(Image& img, int x, int y, Color c);
void render(const DrawList& dl, Image& img);

// Deterministic synthetic backdrop (a vertical gradient with a faint grid) that stands in for the game frame in
// previews and goldens. Contains no game content.
void fill_test_backdrop(Image& img);

// Number of pixels whose any channel differs by more than tol. Images of different size count as fully different.
long diff_pixels(const Image& a, const Image& b, int tol = 0);

}  // namespace ngb::overlay
