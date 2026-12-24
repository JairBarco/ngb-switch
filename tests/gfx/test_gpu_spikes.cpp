// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/gpu_spikes.hpp: the GPU_SPIKES diag counts (docs/perf/GPU_SPIKES.md).
#include "../../src/gfx/gpu_spikes.hpp"

#include "test_util.hpp"

using ngb::gfx::GpuSpikes;

TEST(counts_over_33_and_50_per_class_and_block) {
    GpuSpikes g;
    GpuSpikes::Snapshot prev{};
    for (double ms : {10.0, 33.3, 34.0, 50.0, 60.0}) g.flip(ms, true);   // gameplay scene: 33.3 and 50.0 are not over
    g.close_scene(GpuSpikes::kGameplay);
    for (double ms : {40.0, 12.0}) g.flip(ms, true);                      // menu scene
    g.close_scene(GpuSpikes::kMenu);
    const GpuSpikes::Stats gp = g.stats(GpuSpikes::kGameplay), mn = g.stats(GpuSpikes::kMenu), all = g.stats(GpuSpikes::kAll);
    CHECK_EQ(gp.frames, 5u);
    CHECK_EQ(gp.over33, 3u);
    CHECK_EQ(gp.over50, 1u);
    CHECK_EQ(mn.over33, 1u);
    CHECK_EQ(mn.over50, 0u);
    CHECK_EQ(all.frames, 7u);
    CHECK_EQ(all.over33, 4u);
    const std::string l1 = g.lines("GPU_SPIKES ", prev);
    CHECK(l1.find("GPU_SPIKES cls=gameplay frames=5 over33=3 over50=1 max_ms=60.0 mean_ms=37.46 blk_frames=5 blk_over33=3 blk_over50=1\n") != std::string::npos);
    CHECK(l1.find("cls=loading") == std::string::npos);   // no frames: no line
    g.flip(70.0, true);
    g.close_scene(GpuSpikes::kGameplay);
    const std::string l2 = g.lines("", prev);
    CHECK(l2.find("cls=gameplay frames=6 over33=4 over50=2 ") != std::string::npos);
    CHECK(l2.find("blk_frames=1 blk_over33=1 blk_over50=1\n") != std::string::npos);
}

TEST(without_profiler_only_all_is_fed) {
    GpuSpikes g;
    GpuSpikes::Snapshot prev{};
    g.flip(45.0, false);
    g.flip(-1.0, false);   // a counter that went backwards is ignored
    const std::string l = g.lines("", prev);
    CHECK(l.find("cls=gameplay") == std::string::npos);
    CHECK(l.find("cls=all frames=1 over33=1 over50=0 ") == 0);
}

TEST_MAIN("gpu_spikes")
