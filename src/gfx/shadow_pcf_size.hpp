// SPDX-License-Identifier: GPL-3.0-or-later
// G5a (RC13 plan-gfx): the shadow PCF per draw by screen size, opt-in. NGB_PGRAPH_SHADOW_PCF_MIN_PX=<px> (unset or 0:
// off, the default): a draw with a shadow-map stage whose estimated screen box covers fewer than <px> surface pixels
// (a small or far receiver) samples its shadow maps with one compare, as Shadows Low does; larger and near draws keep
// the 2x2 PCF, where its softening shows. The choice travels in NvTexStage::pcf_small to the shared seam
// pgraph::stage::shadow_pcf, so both GPU backends follow it with no shader change. Kelvin estimates the box: every
// transformed vertex of a CPU draw, or the CPU transform of up to kShadowPcfSizeSamples vertices spread over a GPU
// draw. Changes the image when set (founder's OK before any default); off, nothing is computed.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>

namespace ngb::gfx {

constexpr unsigned kShadowPcfSizeSamples = 32;
constexpr double kShadowPcfMinPxSuggested = 4096;   // 64 x 64 guest pixels, a console A/B value [estimate]

// NGB_PGRAPH_SHADOW_PCF_MIN_PX, or 0 (off) when unset, invalid, or not in (0, 1e8].
inline double shadow_pcf_min_px_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_MIN_PX");
    if (!e || !*e) return 0;
    char* end = nullptr;
    const double v = std::strtod(e, &end);
    if (end == e || *end != '\0' || !std::isfinite(v) || v <= 0 || v > 1e8) return 0;
    return v;
}

// The screen box of a draw's vertices (Vulkan clip space as Kelvin hands it over), in surface pixels, clipped to the
// surface. A vertex at or behind the eye (w <= 0, or not finite) makes the draw "near": it never counts as small.
class ScreenBox {
public:
    ScreenBox(int surf_w, int surf_h) : w_(surf_w), h_(surf_h) {}
    void add(const float* pos) {
        const float w = pos[3];
        if (!(w > 0) || !std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(w)) {
            near_ = true;
            return;
        }
        const double x = (double(pos[0]) / w + 1.0) * 0.5 * w_, y = (double(pos[1]) / w + 1.0) * 0.5 * h_;
        x0_ = std::min(x0_, x);
        x1_ = std::max(x1_, x);
        y0_ = std::min(y0_, y);
        y1_ = std::max(y1_, y);
        ++n_;
    }
    bool near() const { return near_; }
    // Pixels of the box inside the surface (0 with no vertex or a box wholly off-surface).
    double area() const {
        if (!n_) return 0;
        const double ax = std::max(0.0, std::min(x1_, double(w_)) - std::max(x0_, 0.0));
        const double ay = std::max(0.0, std::min(y1_, double(h_)) - std::max(y0_, 0.0));
        return ax * ay;
    }
    // Small: not near, and the box covers fewer than min_px pixels (min_px <= 0: never small).
    bool small(double min_px) const { return min_px > 0 && !near_ && area() < min_px; }

private:
    int w_, h_;
    double x0_ = 1e300, x1_ = -1e300, y0_ = 1e300, y1_ = -1e300;
    unsigned n_ = 0;
    bool near_ = false;
};

// The `k`-th of `samples` vertex positions spread evenly over 0..n-1 (first and last included).
inline std::size_t sample_at(std::size_t k, std::size_t samples, std::size_t n) {
    if (samples <= 1 || n <= 1) return 0;
    return static_cast<std::size_t>((static_cast<unsigned long long>(k) * (n - 1)) / (samples - 1));
}

}  // namespace ngb::gfx
