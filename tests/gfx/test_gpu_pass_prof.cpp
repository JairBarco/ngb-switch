// SPDX-License-Identifier: GPL-3.0-or-later
// src/pgraph/gpu_pass_prof.hpp: the per-pass GPU time bookkeeping (NGB_PGRAPH_GPU_PASSES=1). No Vulkan.
#include "../../src/pgraph/gpu_pass_prof.hpp"
#include "test_util.hpp"

using namespace ngb::pgraph;

namespace {
GpuSegMeta pass(int w, int h, bool depth, std::uint32_t draws, std::uint32_t blended, std::uint32_t uber) {
    GpuSegMeta m;
    m.kind = GpuSeg::Pass;
    m.w = w;
    m.h = h;
    m.depth = depth;
    m.draws = draws;
    m.blended = blended;
    m.uber = uber;
    return m;
}
}  // namespace

TEST(segments_of_one_class_are_summed) {
    GpuPassStats s;
    s.add(pass(960, 720, true, 100, 20, 3), 2.0);
    s.add(pass(960, 720, true, 50, 10, 1), 1.0);
    CHECK_EQ(s.rows().size(), 1u);
    const auto& r = s.rows().begin()->second;
    CHECK_EQ(r.n, 2u);
    CHECK_EQ(r.draws, 150u);
    CHECK_EQ(r.blended, 30u);
    CHECK_EQ(r.uber, 4u);
    CHECK(r.max_ms == 2.0);
    CHECK(s.total_ms() == 3.0);
    CHECK_EQ(s.segments(), 2u);
}

TEST(classes_split_by_kind_size_and_depth) {
    GpuPassStats s;
    s.add(pass(960, 720, true, 1, 0, 0), 1.0);
    s.add(pass(960, 720, false, 1, 0, 0), 1.0);
    s.add(pass(256, 256, true, 1, 0, 0), 1.0);
    GpuSegMeta c;
    c.kind = GpuSeg::Copy;
    c.w = 960;
    c.h = 720;
    s.add(c, 0.5);
    CHECK_EQ(s.rows().size(), 4u);
}

TEST(report_is_per_flip_and_costliest_first) {
    GpuPassStats s;
    GpuSegMeta up;
    up.kind = GpuSeg::Upload;
    s.add(up, 0.25);
    s.add(pass(960, 720, true, 300, 60, 0), 8.0);
    s.note_overflow();
    const std::string r = s.report(2);
    CHECK(r.find("gpu_passes flips=2 segments=2 gpu_ms_per_flip=4.125 overflows=1") == 0);
    const std::size_t p = r.find("kind=pass size=960x720 depth=1"), u = r.find("kind=upload");
    CHECK(p != std::string::npos && u != std::string::npos && p < u);
    CHECK(r.find("draws=150.0 blended=30.0") != std::string::npos);
    CHECK(r.find("kind=readback") == std::string::npos);
    CHECK(std::string(gpu_seg_name(GpuSeg::Readback)) == "readback");
    CHECK(std::string(gpu_seg_name(GpuSeg::Other)) == "other");
}

TEST(no_flips_reports_totals) {
    GpuPassStats s;
    const std::string r = s.report(0);
    CHECK(r.find("segments=0 gpu_ms_per_flip=0.000") != std::string::npos);
}

TEST_MAIN("gpu_pass_prof")
