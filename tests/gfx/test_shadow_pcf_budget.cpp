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

TEST(rc11c_with_an_overrun_threshold_a_frame_that_fits_keeps_the_pcf) {
    ShadowPcfBudget b;
    b.set_budget(ngb::gfx::kShadowPcfBudgetDraws);
    b.set_overrun_ms(ngb::gfx::kShadowPcfOverrunMs);
    auto frame = [&](unsigned draws, double gpu_ms) {
        for (unsigned i = 0; i < draws; ++i) b.draw();
        b.end_frame(gpu_ms);
    };
    // Many shadows, GPU 14 ms: nothing is shed, for as long as it lasts.
    for (int i = 0; i < 600; ++i) frame(40, 14.0);
    CHECK(b.pcf());
    CHECK_EQ(b.shed_frames(), 0u);
    // A heavy frame with few shadows: the PCF is not the cost, nothing is shed.
    frame(10, 60.0);
    CHECK(b.pcf());
    // Unknown GPU time (no timestamps) never starts a shed.
    frame(40, -1.0);
    CHECK(b.pcf());
    // Many shadows and 45 ms of GPU: shed from the next frame, and kept while the count stays up even though the GPU
    // time falls (that is the shed working; releasing on it would flicker).
    frame(40, 45.0);
    CHECK(!b.pcf());
    for (int i = 0; i < 100; ++i) frame(40, 20.0);
    CHECK(!b.pcf());
    CHECK_EQ(b.shed_frames(), 101u);
    frame(19, 20.0);   // above 3/4 of 24: still shed
    CHECK(!b.pcf());
    frame(18, 20.0);   // at 3/4: back
    CHECK(b.pcf());
    // Threshold 0 is the rc11b rule.
    b.set_overrun_ms(0);
    frame(40, 5.0);
    CHECK(!b.pcf());
}

TEST(rc12_one_heavy_frame_sheds_the_next_sixty) {
    ShadowPcfBudget b;
    b.set_budget(ngb::gfx::kShadowPcfBudgetDraws);
    b.set_overrun_ms(ngb::gfx::kShadowPcfOverrunMs);
    b.set_spike(ngb::gfx::kShadowPcfSpikeMs, ngb::gfx::kShadowPcfSpikeHold);
    auto frame = [&](unsigned draws, double gpu_ms) {
        for (unsigned i = 0; i < draws; ++i) b.draw();
        b.end_frame(gpu_ms);
    };
    for (int i = 0; i < 300; ++i) frame(10, 14.0);   // under the draw budget, in budget: untouched
    CHECK(b.pcf() && b.shed_frames() == 0);
    frame(10, 58.0);                                 // one 58 ms frame with shadows in it
    CHECK(!b.pcf());
    CHECK_EQ(b.spikes(), 1u);
    for (int i = 0; i < 59; ++i) frame(10, 14.0);
    CHECK(!b.pcf());                                 // held for 60 frames
    frame(10, 14.0);
    CHECK(b.pcf());
    CHECK_EQ(b.shed_frames(), 60u);
    // Another spike inside the hold starts it again; a heavy frame without shadow draws does nothing.
    frame(10, 40.0);
    for (int i = 0; i < 30; ++i) frame(10, 14.0);
    frame(10, 40.0);
    for (int i = 0; i < 59; ++i) frame(10, 14.0);
    CHECK(!b.pcf());
    frame(10, 14.0);
    CHECK(b.pcf());
    frame(0, 80.0);
    CHECK(b.pcf());
    frame(10, -1.0);                                 // no GPU time known
    CHECK(b.pcf());
    // Off.
    b.set_spike(0, 60);
    frame(10, 80.0);
    CHECK(b.pcf());
}

TEST_MAIN("shadow_pcf_budget")
