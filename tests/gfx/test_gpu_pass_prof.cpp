// SPDX-License-Identifier: GPL-3.0-or-later
// src/pgraph/gpu_pass_prof.hpp: the per-pass GPU time bookkeeping (NGB_PGRAPH_GPU_PASSES=1). No Vulkan.
#include "../../src/pgraph/gpu_pass_prof.hpp"
#include "../../src/pgraph/stage_modules.hpp"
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

TEST(timestamp_delta_wraps_at_the_valid_bits) {
    CHECK_EQ(gpu_ts_delta(10, 25, 64), 15u);
    CHECK_EQ(gpu_ts_delta(25, 10, 64), 0u);   // full counter: backwards is zero
    CHECK_EQ(gpu_ts_delta(25, 10, 0), 0u);
    CHECK_EQ(gpu_ts_delta(0xfff0, 0x10, 16), 0x20u);   // 16 valid bits: wrapped
    CHECK_EQ(gpu_ts_delta(0x1fff0, 0x20010, 16), 0x20u);   // bits above the valid ones ignored
}

TEST(ms_histogram_percentiles_within_a_bin) {
    GpuMsHist h;
    CHECK(h.percentile(50) == 0.0);
    for (int i = 0; i < 90; ++i) h.add(2.0);
    for (int i = 0; i < 10; ++i) h.add(8.0);
    CHECK_EQ(h.count(), 100u);
    CHECK(h.percentile(50) > 1.85 && h.percentile(50) < 2.15);
    CHECK(h.percentile(95) > 7.4 && h.percentile(95) < 8.6);
    CHECK(GpuMsHist::bin(0.0) == 0 && GpuMsHist::bin(-1.0) == 0);
    CHECK(GpuMsHist::bin(1e9) == GpuMsHist::kBins - 1);
}

TEST(pass_table_per_class_with_percentiles_draws_and_uber_share) {
    GpuPassTable t;
    GpuSegMeta up;
    up.kind = GpuSeg::Upload;
    up.w = 64;   // transfers other than resolves are named by kind only
    for (int f = 0; f < 10; ++f) {   // a gameplay scene: one 960x720 pass and an upload per flip
        t.add(pass(960, 720, true, 100, 0, f < 5 ? 10 : 0), f < 9 ? 4.0 : 9.0);
        if (f % 2 == 0) t.add(up, 0.5);
        t.end_flip();
    }
    t.close_scene(3);
    t.add(pass(640, 480, false, 10, 0, 10), 1.0);   // a menu scene, all uber
    t.end_flip();
    t.end_flip();   // a flip whose segments were not read back yet: counted, no sample
    t.close_scene(0);
    CHECK_EQ(t.flips(3), 10u);
    CHECK_EQ(t.flips(0), 2u);
    CHECK_EQ(t.flips(GpuPassTable::kAll), 0u);
    const std::string r = t.table("v=2 ts_valid_bits=64");
    CHECK(r.rfind("v=2 ts_valid_bits=64\n", 0) == 0);
    CHECK(r.find("cls=menu flips=2 ") != std::string::npos);
    CHECK(r.find("cls=menu pass=pass:640x480 ") != std::string::npos);
    CHECK(r.find("draws=10 uber_pct=100.0") != std::string::npos);
    CHECK(r.find("cls=gameplay flips=10 ") != std::string::npos);
    CHECK(r.find("spec_pct=95.0 uber_pct=5.0") != std::string::npos);
    const std::size_t g = r.find("cls=gameplay pass=pass:960x720z ms="), u = r.find("cls=gameplay pass=upload ms=");
    CHECK(g != std::string::npos && u != std::string::npos && g < u);   // costliest first
    CHECK(r.find("in_pct=50 draws=0") != std::string::npos);            // the upload ran in half the flips
    CHECK(r.find("cls=movie") == std::string::npos);
    CHECK(GpuPassTable::name_of(GpuPassTable::key_of([] {
              GpuSegMeta m = pass(256, 256, true, 0, 0, 0);
              m.samples = 2;
              return m;
          }())) == "pass:256x256zx2");
}

TEST(pass_table_is_bounded_and_unclassified_without_profiler) {
    GpuPassTable t;
    for (int i = 0; i < 40; ++i) t.add(pass(16 + i, 16, false, 1, 0, 0), 0.1);
    t.end_flip();
    t.close_scene(99);   // out of range: the "all" class
    CHECK_EQ(t.flips(GpuPassTable::kAll), 1u);
    const std::string r = t.table("h", 100);
    std::size_t rows = 0;
    for (std::size_t at = r.find("pass="); at != std::string::npos; at = r.find("pass=", at + 1)) ++rows;
    CHECK_EQ(rows, GpuPassTable::kMaxPasses + 1);   // the first kMaxPasses names, then "other"
    CHECK(r.find("pass=other ") != std::string::npos);
    CHECK(r.find("cls=all flips=1 ") != std::string::npos);
}

TEST(stage_modules_count_distinct_stages_per_class) {
    StageModules m;
    m.note(1, 10);
    m.note(1, 11);   // same vertex stage, new fragment stage
    m.note(1, 10);   // a pipeline differing only in fixed state
    StageModuleCounts c = m.counts();
    CHECK_EQ(c.pipelines, 3u);
    CHECK_EQ(c.vs, 1u);
    CHECK_EQ(c.fs, 2u);
    StageModulesByClass by;
    CHECK(by.format() == "none");
    by.close_scene(2, c);   // loading
    m.note(2, 11);
    by.close_scene(3, m.counts());   // gameplay: one pipeline, one new vertex stage
    by.close_scene(-1, m.counts());  // unclassified: nothing attributed
    CHECK(by.format() == "loading:3/1/2,gameplay:1/1/0");
}

TEST_MAIN("gpu_pass_prof")
