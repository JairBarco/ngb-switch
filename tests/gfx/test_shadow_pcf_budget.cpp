// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/shadow_pcf_budget.hpp: off by default; sheds the PCF after a frame over the budget; hysteresis at 3/4.
#include "../../src/gfx/shadow_pcf_budget.hpp"

#include "test_util.hpp"

using ngb::gfx::ShadowPcfBudget;

namespace {
void frame(ShadowPcfBudget& b, unsigned draws) {
    for (unsigned i = 0; i < draws; ++i) b.draw();
    b.end_frame();
}
}  // namespace

TEST(off_by_default_never_sheds) {
    ShadowPcfBudget b;
    CHECK_EQ(b.budget(), 0u);
    frame(b, 100000);
    CHECK(b.pcf());
    CHECK_EQ(b.shed_frames(), 0u);
}

TEST(sheds_the_frame_after_one_over_the_budget) {
    ShadowPcfBudget b;
    b.set_budget(40);
    frame(b, 40);   // at the budget: kept
    CHECK(b.pcf());
    frame(b, 41);   // over: the next frame sheds
    CHECK(!b.pcf());
    CHECK_EQ(b.shed_frames(), 1u);
}

TEST(comes_back_only_under_three_quarters) {
    ShadowPcfBudget b;
    b.set_budget(40);
    frame(b, 60);
    CHECK(!b.pcf());
    frame(b, 35);   // under the budget but over 30: still shed
    CHECK(!b.pcf());
    frame(b, 30);   // 3/4 of the budget: back
    CHECK(b.pcf());
    CHECK_EQ(b.shed_frames(), 2u);
}

TEST(turning_it_off_restores_pcf) {
    ShadowPcfBudget b;
    b.set_budget(10);
    frame(b, 50);
    CHECK(!b.pcf());
    b.set_budget(0);
    frame(b, 50);
    CHECK(b.pcf());
}

TEST_MAIN("shadow_pcf_budget")
