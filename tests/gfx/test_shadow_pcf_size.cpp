// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/shadow_pcf_size.hpp (G5a): the switch parses as documented (off unless set), the screen box is measured in
// surface pixels and clipped to the surface, near vertices are never small, and the samples cover the span.
#include "../../src/gfx/shadow_pcf_size.hpp"
#include "test_util.hpp"

#include <cstdlib>

using namespace ngb::gfx;

namespace {
// A vertex at surface pixel (x, y) with clip w (Kelvin's mapping: x_clip = (2x - sw) / sw * w).
void at(ScreenBox& b, double x, double y, float w, int sw, int sh) {
    const float p[4] = {static_cast<float>((2 * x - sw) / sw * w), static_cast<float>((2 * y - sh) / sh * w), 0.5f * w, w};
    b.add(p);
}
}  // namespace

TEST(env_off_unless_set) {
    unsetenv("NGB_PGRAPH_SHADOW_PCF_MIN_PX");
    CHECK_EQ(shadow_pcf_min_px_from_env(), 0.0);
    setenv("NGB_PGRAPH_SHADOW_PCF_MIN_PX", "4096", 1);
    CHECK_EQ(shadow_pcf_min_px_from_env(), 4096.0);
    for (const char* bad : {"", "0", "-5", "abc", "12x", "inf", "nan", "1e9"}) {
        setenv("NGB_PGRAPH_SHADOW_PCF_MIN_PX", bad, 1);
        CHECK_MSG(shadow_pcf_min_px_from_env() == 0.0, bad);
    }
    unsetenv("NGB_PGRAPH_SHADOW_PCF_MIN_PX");
}

TEST(box_in_pixels) {
    ScreenBox b(640, 480);
    at(b, 100, 100, 2.0f, 640, 480);
    at(b, 150, 120, 0.5f, 640, 480);   // perspective: the pixel position does not depend on w
    CHECK_NEAR(b.area(), 50.0 * 20.0, 0.01);
    CHECK(b.small(1001));
    CHECK(!b.small(990));
    CHECK(!b.small(0));
}

TEST(box_clipped_to_surface) {
    ScreenBox b(640, 480);
    at(b, -1000, -1000, 1.0f, 640, 480);
    at(b, 10, 10, 1.0f, 640, 480);
    CHECK_NEAR(b.area(), 100.0, 0.01);
    ScreenBox off(640, 480);
    at(off, 700, 500, 1.0f, 640, 480);
    at(off, 900, 900, 1.0f, 640, 480);
    CHECK_NEAR(off.area(), 0.0, 0.0);
    CHECK(off.small(1));                      // wholly off-surface: nothing drawn, one compare is free
    ScreenBox none(640, 480);
    CHECK_NEAR(none.area(), 0.0, 0.0);
}

TEST(near_is_never_small) {
    ScreenBox b(640, 480);
    at(b, 100, 100, 1.0f, 640, 480);
    const float behind[4] = {0.0f, 0.0f, 0.0f, -1.0f};
    b.add(behind);
    CHECK(b.near());
    CHECK(!b.small(1e8));
    ScreenBox z(640, 480);
    const float zero[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    z.add(zero);
    CHECK(!z.small(1e8));
}

TEST(samples_span_ends) {
    CHECK_EQ(sample_at(0, 32, 1000), std::size_t(0));
    CHECK_EQ(sample_at(31, 32, 1000), std::size_t(999));
    CHECK_EQ(sample_at(0, 1, 5), std::size_t(0));
    CHECK_EQ(sample_at(2, 3, 3), std::size_t(2));
    std::size_t last = 0;
    for (std::size_t k = 0; k < 32; ++k) {
        const std::size_t s = sample_at(k, 32, 40);
        CHECK(s < 40);
        CHECK(k == 0 || s >= last);
        last = s;
    }
}

TEST_MAIN("shadow_pcf_size")
