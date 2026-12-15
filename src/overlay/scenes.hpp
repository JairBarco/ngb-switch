// SPDX-License-Identifier: GPL-3.0-or-later
// Fixed demo scenes (synthetic settings, synthetic backdrop, no game content) used by the golden-image tests and by
// tools/ngb-menu-preview, so the images reviewed by people are exactly the images the tests compare.
#pragma once
#include <vector>

#include "raster.hpp"

namespace ngb::overlay {

struct Scene {
    const char* name;   // file stem, e.g. "graphics-docked-en"
    int w, h;
    const char* what;   // one-line description for the docs
    void (*build)(DrawList& dl);
};

const std::vector<Scene>& scenes();
// Backdrop, then the scene's draw list replayed by the software rasteriser.
Image render_scene(const Scene& s);

}  // namespace ngb::overlay
