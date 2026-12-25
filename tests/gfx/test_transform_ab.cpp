// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/transform_ab.hpp: the R4 transform A/B switches parse as documented and, unset, leave the epilogue's w
// exactly as the xemu rule (|w| >= 1e-20, infinities pulled in).
#include "../../src/gfx/transform_ab.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

using namespace ngb::gfx;

namespace {
// The epilogue before transform_ab.hpp (Kelvin::transform), the reference for the default.
float old_epilogue_w(float w) {
    if (!(std::fabs(w) >= 1e-20f)) w = w < 0 ? -1e-20f : 1e-20f;
    if (std::isinf(w)) w = w < 0 ? -3.4e38f : 3.4e38f;
    return w;
}
bool same_bits(float a, float b) { return std::memcmp(&a, &b, sizeof a) == 0; }
}  // namespace

TEST(defaults_when_unset) {
    unsetenv("NGB_PGRAPH_CPU_SKIN");
    unsetenv("NGB_PGRAPH_W_MIN");
    CHECK(!cpu_skin_from_env());
    CHECK(same_bits(w_min_from_env(), kWMinDefault));
}

TEST(cpu_skin_parse) {
    setenv("NGB_PGRAPH_CPU_SKIN", "1", 1);
    CHECK(cpu_skin_from_env());
    setenv("NGB_PGRAPH_CPU_SKIN", "0", 1);
    CHECK(!cpu_skin_from_env());
    setenv("NGB_PGRAPH_CPU_SKIN", "", 1);
    CHECK(!cpu_skin_from_env());
    unsetenv("NGB_PGRAPH_CPU_SKIN");
}

TEST(w_min_parse) {
    setenv("NGB_PGRAPH_W_MIN", "1e-3", 1);
    CHECK_EQ(w_min_from_env(), 1e-3f);
    setenv("NGB_PGRAPH_W_MIN", "1", 1);
    CHECK_EQ(w_min_from_env(), 1.0f);
    for (const char* bad : {"", "0", "-1", "2", "1e-30", "abc", "1e-3x", "nan", "inf"}) {
        setenv("NGB_PGRAPH_W_MIN", bad, 1);
        CHECK_MSG(same_bits(w_min_from_env(), kWMinDefault), bad);
    }
    unsetenv("NGB_PGRAPH_W_MIN");
}

TEST(clamp_w_default_matches_old_epilogue) {
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float denorm = std::numeric_limits<float>::denorm_min();
    for (float w : {0.0f, -0.0f, 1e-21f, -1e-21f, 1e-20f, -1e-20f, 2e-20f, 0.0058f, -0.0058f, 1.0f, 4.5f, -4.5f, 3e38f,
                    inf, -inf, nan, denorm, -denorm})
        CHECK_MSG(same_bits(clamp_w(w, kWMinDefault), old_epilogue_w(w)), "w differs from the old epilogue");
}

TEST(clamp_w_raised_floor) {
    CHECK_EQ(clamp_w(0.0058f, 1e-3f), 0.0058f);
    CHECK_EQ(clamp_w(0.0005f, 1e-3f), 1e-3f);
    CHECK_EQ(clamp_w(-0.0005f, 1e-3f), -1e-3f);
    CHECK_EQ(clamp_w(0.0f, 1e-3f), 1e-3f);
    CHECK_EQ(clamp_w(std::numeric_limits<float>::quiet_NaN(), 1e-3f), 1e-3f);
    CHECK_EQ(clamp_w(4.5f, 1e-3f), 4.5f);
}

TEST_MAIN("transform_ab")
