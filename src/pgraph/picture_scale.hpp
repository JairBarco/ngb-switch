// SPDX-License-Identifier: GPL-3.0-or-later
// How a compositor scales the renderer's frame into its picture rectangle, the same for every backend (VkCompositor,
// the deko3d compositor): Filter::Fsr only on an upscale (no axis larger than the picture, one smaller), and a frame
// already at the picture's size copied texel for texel (a nearest blit) whatever the filter, so Linear never blurs or
// shifts an unscaled frame (the Maxwell 2D engine's linear filter is not exact at 1:1 everywhere). No graphics API here.
#pragma once
#include "compositor.hpp"

namespace ngb::pgraph::picture_scale {

inline bool upscale(int src_w, int src_h, int pic_w, int pic_h) {
    return src_w <= pic_w && src_h <= pic_h && (src_w < pic_w || src_h < pic_h);
}
// The blit's filter (Fsr when it does not apply, or is not available, falls back to this): linear unless Nearest was
// asked for or the frame is the picture's size.
inline bool linear_blit(Compositor::Filter f, int src_w, int src_h, int pic_w, int pic_h) {
    return f != Compositor::Filter::Nearest && !(src_w == pic_w && src_h == pic_h);
}

}  // namespace ngb::pgraph::picture_scale
