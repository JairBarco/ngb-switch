// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-time histogram math, session naming, size-bounded rotation and CRASH line formatting (host, synthetic numbers).
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "check.hpp"
#include "diag_log.hpp"

using namespace ngb::platform;

namespace {
std::string tmpdir() {
    char t[] = "/tmp/ngb-diaglog-XXXXXX";
    return mkdtemp(t);
}
std::string slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
}  // namespace

TEST(histogram_buckets_and_mean) {
    FrameHistogram h;
    const double v[] = {16.6, 16.7, 19.9, 20.0, 24.9, 33.2, 39.0, 49.9, 50.0, 120.0};
    for (double x : v) h.add(x);
    CHECK(h.count() == 10);
    CHECK(h.bucket(0) == 1);   // 16.6
    CHECK(h.bucket(1) == 2);   // 16.7, 19.9
    CHECK(h.bucket(2) == 2);   // 20.0, 24.9
    CHECK(h.bucket(3) == 1);   // 33.2
    CHECK(h.bucket(4) == 1);   // 39.0
    CHECK(h.bucket(5) == 1);   // 49.9
    CHECK(h.bucket(6) == 2);   // 50.0, 120.0
    CHECK(h.max() == 120.0);
    CHECK(std::abs(h.mean() - 39.02) < 0.01);
}

TEST(histogram_percentiles) {
    FrameHistogram e;
    CHECK(e.percentile(95) == 0.0 && e.mean() == 0.0);
    FrameHistogram h;
    for (int i = 0; i < 100; ++i) h.add(16.0);   // all in the first bucket
    CHECK(h.percentile(95) <= 16.0 + 1e-9);      // never above the slowest frame seen
    CHECK(h.percentile(95) > 0);
    FrameHistogram m;
    for (int i = 0; i < 95; ++i) m.add(16.0);
    for (int i = 0; i < 5; ++i) m.add(100.0);
    CHECK(m.percentile(95) <= 16.7 + 1e-9);   // rank 95 is still inside the fast bucket
    CHECK(m.percentile(99) > 50.0 && m.percentile(99) <= 100.0);
    CHECK(m.percentile(100) == 100.0);
    FrameHistogram bad;
    bad.add(-3);
    bad.add(0.0 / 0.0);
    CHECK(bad.bucket(0) == 2);
}

TEST(table_pairs_and_format) {
    FrameStatsTable t;
    for (int i = 0; i < 3; ++i) t.add("Balanced", true, 16.0);
    t.add("Balanced", false, 40.0);
    t.add("Performance", false, 18.0);
    t.add("Balanced", true, 17.0);
    CHECK(t.pairs() == 3);
    CHECK(t.find("Balanced", true) && t.find("Balanced", true)->count() == 4);
    CHECK(t.find("Balanced", false)->count() == 1);
    CHECK(!t.find("Quality", true));
    const std::string s = t.format();
    CHECK(s.find("FRAMES preset=Balanced mode=docked n=4 ") != std::string::npos);
    CHECK(s.find("FRAMES preset=Performance mode=handheld n=1 ") != std::string::npos);
    CHECK(s.find("b>=50=0") != std::string::npos);
}

TEST(crash_line_format) {
    CHECK(format_crash_line("SIGABRT", "host pc", 0x7100123456, 12.34) == "CRASH SIGABRT at host pc 0x7100123456 after 12.3s");
    CHECK(format_crash_line("vulkan device lost", "", 0, 3) == "CRASH vulkan device lost at unknown pc after 3.0s");
    CHECK(format_crash_line("a\nb\tc", "guest pc", 0x1f000, 0).find('\n') == std::string::npos);
    CHECK(format_crash_line("a\nb", "guest pc", 0x1f000, 0) == "CRASH a?b at guest pc 0x1f000 after 0.0s");
}

TEST(hit_rate) {
    CHECK(format_hit_rate(0, 0) == "hits=0 misses=0 hit_rate=0.000");
    CHECK(format_hit_rate(75, 25) == "hits=75 misses=25 hit_rate=0.750");
    {
        PipelineCounters pc;
        CHECK(format_pipeline_counters(pc).rfind("PIPELINES unavailable", 0) == 0);
        pc.valid = true;
        pc.recipes_loaded = 120;
        pc.recipes_skipped = 2;
        pc.prewarmed = 118;
        pc.prewarm_ms = 2345.6;
        pc.ondemand = 4;
        pc.built = 122;
        pc.spec_draws = 900;
        pc.uber_draws = 12;
        pc.fallback_frames = 3;
        pc.uber_built = 9;
        pc.compile_ms = 321.5;
        pc.compile_max_ms = 40.25;
        pc.skipped_draws = 7;
        pc.sync_compiles = 0;
        pc.saves = 5;
        CHECK(format_pipeline_counters(pc) == "PIPELINES recipes=120 skipped=2 prewarmed=118 prewarm_ms=2345.6 ondemand=4 "
                                              "built=122 spec_draws=900 uber_draws=12 fallback_frames=3 uber_built=9 "
                                              "compile_ms=321.5 compile_max_ms=40.2 skipped_draws=7 sync_compiles=0 "
                                              "sync_ms=0.0 sync_max_ms=0.0 cache_saves=5 draw_waits=0 draw_wait_ms=0.0 "
                                              "draw_wait_max_ms=0.0 prewarm_left=0 cache_loaded=0 cache_hits=0 cache_misses=0 "
                                              "recipes_status=none draw_wait_timeouts=0 urgent_built=0 urgent_ms=0.0 stage_pipelines=0 stage_vs=0 "
                                              "stage_fs=0 stage_per_pipeline=0.00 stage_cls=none");
        pc.draw_waits = 3;
        pc.draw_wait_ms = 450.26;
        pc.draw_wait_max_ms = 300.0;
        pc.prewarm_left = 17;
        pc.cache_loaded = 186396;
        pc.cache_hits = 120;
        pc.cache_misses = 2;
        pc.recipes_status = "ok";
        pc.draw_wait_timeouts = 1;
        const std::string l = format_pipeline_counters(pc);
        CHECK(l.find(" draw_waits=3 draw_wait_ms=450.3 draw_wait_max_ms=300.0 prewarm_left=17 cache_loaded=186396 "
                     "cache_hits=120 cache_misses=2 recipes_status=ok draw_wait_timeouts=1") != std::string::npos);
        pc.stage_pipelines = 40;
        pc.stage_vs = 3;
        pc.stage_fs = 25;
        pc.stage_classes = "loading:30/2/20,gameplay:10/1/5";
        CHECK(format_pipeline_counters(pc).find(" stage_pipelines=40 stage_vs=3 stage_fs=25 stage_per_pipeline=0.70 "
                                                "stage_cls=loading:30/2/20,gameplay:10/1/5") != std::string::npos);
    }
}

TEST(audio_line) {
    CHECK(format_audio_counters(AudioCounters{}) == "AUDIO off (no audio output)");
    AudioPacer::Stats ps;
    ps.played_frames = 48000 * 100;
    ps.underruns = 5;
    ps.concealed_frames = 4800;
    ps.dropped_frames = 480;
    ps.starts = 6;
    ps.fill_sum = 2880 * 10;
    ps.fill_reads = 10;
    ps.fill_min = 960;
    ps.fill_max = 4800;
    ps.fill = 2400;
    ps.ratio_ppm = -120;
    ps.replayed_frames = 2400;
    ps.synthesized_frames = 96;
    ps.silence_frames = 2304;
    AudioCounters c = audio_counters(ps, 2880, 1792);
    c.paced = true;
    c.out_frames = 4800000;
    c.nonsilent = 4000000;
    c.vp_frames = 150000;
    c.vp_skipped = 12;
    c.clipped = 77;
    c.clipped_blocks = 9;
    CHECK(format_audio_counters(c) ==
          "AUDIO vp_pace=wall secs=100.0 underruns=5 underruns_per_s=0.05 latency_ms=97.3 fill_ms=50.0 fill_avg_ms=60.0 "
          "fill_min_ms=20.0 fill_max_ms=100.0 target_ms=60.0 drift_ppm=-120 concealed_ms=100.0 dropped_ms=10.0 starts=6 "
          "out_frames=4800000 nonsilent=4000000 vp_frames=150000 vp_skipped=12 sink_dropped=0 clipped=77 clipped_blocks=9 "
          "replayed_ms=50.0 synth_ms=2.0 silence_ms=48.0");
}

TEST(apu_rt_line) {
    CHECK(format_apu_rt(ApuRtCounters{}) == "APU_RT off (no audio output)");
    ApuRtCounters c;
    c.valid = true;
    c.vp_iters = 30000; c.vp_late_max_ns = 1500000; c.vp_lock_wait_max_ns = 250000; c.vp_chunk_max_ns = 90000;
    c.mix_blocks = 1000; c.mix_ns = 12500000; c.mix_max_block_ns = 740000; c.sink_dropped = 3;
    CHECK(format_apu_rt(c) ==
          "APU_RT vp_iters=30000 vp_late_max_us=1500 vp_lock_wait_max_us=250 vp_chunk_max_us=90 mix_block_avg_us=12.5 "
          "mix_block_max_us=740 sink_dropped=3");
}

TEST(apu_voices_line) {
    CHECK(format_apu_voices(ApuVoiceCounters{}) == "APU_VOICES off (no audio output)");
    ApuVoiceCounters c;
    c.valid = true;
    c.list2d = 1000; c.list3d = 200; c.listmp = 3; c.effect_only = 40; c.voices_on = 55; c.voices_ended = 50;
    c.max_voices = 31; c.unsupported = 1; c.adpcm_rewrites = 6;
    CHECK(format_apu_voices(c) == "APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                                  "max_voices=31 unsupported=1 adpcm_rewrites=6");
    c.feed = true;  // ADR 0043 feed tracking
    c.rings = 5; c.ring_stale = 0; c.ssl_stale = 0; c.holds = 12; c.held_frames = 300; c.holds_given_up = 0;
    CHECK(format_apu_voices(c) == "APU_VOICES list2d=1000 list3d=200 listmp=3 effect_only=40 voices_on=55 voices_ended=50 "
                                  "max_voices=31 unsupported=1 adpcm_rewrites=6 rings=5 ring_stale=0 ssl_stale=0 holds=12 "
                                  "held_ms=200 holds_given_up=0 stall_pauses=0 stall_ms=0 trap_lost_ms=0 halt_lost_ms=0 "
                                  "other_lost_ms=0 traps=0");
    c.stall_pauses = 3; c.stall_frames = 600;  // ADR 0046
    CHECK(format_apu_voices(c).find(" stall_pauses=3 stall_ms=400") != std::string::npos);
    c.lost_trapped = 1500; c.lost_halted = 3; c.traps = 7;  // rc11 lane C
    CHECK(format_apu_voices(c).find(" trap_lost_ms=1000 halt_lost_ms=2 other_lost_ms=0 traps=7") != std::string::npos);
}

TEST(session_naming_and_pruning) {
    std::vector<std::string> prune;
    CHECK(plan_session({}, 5, &prune) == "diag-001.txt" && prune.empty());
    const std::vector<std::string> ex = {"diag-001.txt", "diag-002.txt", "diag-002.old.txt", "diag-007.txt", "other.log",
                                         "diag-x.txt", "diag-.txt"};
    prune.clear();
    CHECK(plan_session(ex, 3, &prune) == "diag-008.txt");
    // keep 3 -> sessions <= 5 go
    CHECK(prune.size() == 3);
    CHECK(session_old_name("diag-003.txt") == "diag-003.old.txt");
}

TEST(rotation_is_size_bounded) {
    const std::string d = tmpdir();
    DiagLog log(1024);
    CHECK(diag_open_session(log, d + "/logs", 5) == "diag-001.txt");
    const std::string line(99, 'x');
    for (int i = 0; i < 100; ++i) {
        log.append(line);
        if (i % 7 == 0) log.flush();
    }
    log.flush();
    CHECK(log.rotations() >= 5);
    CHECK(log.file_bytes() <= 1024);
    CHECK(slurp(d + "/logs/diag-001.txt").size() <= 1024);
    CHECK(slurp(d + "/logs/diag-001.old.txt").size() <= 1024);
    CHECK(log.pending_bytes() == 0);
    log.close();
    // next session picks 002 and prunes by keep
    DiagLog l2;
    CHECK(diag_open_session(l2, d + "/logs", 1) == "diag-002.txt");
    struct stat sb;
    CHECK(::stat((d + "/logs/diag-001.txt").c_str(), &sb) != 0);
    CHECK(::stat((d + "/logs/diag-001.old.txt").c_str(), &sb) != 0);   // keep 1: only the new session stays
    std::system(("rm -rf " + d).c_str());
}

TEST(pending_buffer_is_capped) {
    const std::string d = tmpdir();
    DiagLog log(256);
    CHECK(log.open(d + "/diag-001.txt"));
    for (int i = 0; i < 100; ++i) log.append("line " + std::to_string(i));
    CHECK(log.pending_bytes() <= 256);
    log.flush();
    CHECK(slurp(d + "/diag-001.txt").find("line 99\n") != std::string::npos);
    CHECK(slurp(d + "/diag-001.txt").find("line 0\n") == std::string::npos);
    std::system(("rm -rf " + d).c_str());
}

TEST(crash_flushes_pending_and_registers) {
    const std::string d = tmpdir();
    DiagLog log;
    CHECK(log.open(d + "/diag-001.txt"));
    log.append("START ok");
    diag_crash_register(&log);
    diag_crash_at("out of memory", "host pc", 0xabc, 61.25);
    const std::string s = slurp(d + "/diag-001.txt");
    CHECK(s == "START ok\nCRASH out of memory at host pc 0xabc after 61.2s\n" ||
          s == "START ok\nCRASH out of memory at host pc 0xabc after 61.3s\n");
    CHECK(log.pending_bytes() == 0);
    diag_crash("later", "", 0);   // uses the steady clock; must just append
    CHECK(slurp(d + "/diag-001.txt").find("CRASH later at unknown pc after ") != std::string::npos);
    diag_crash_register(nullptr);
    diag_crash("ignored", "", 0);   // no target: no-op
    CHECK(slurp(d + "/diag-001.txt").find("ignored") == std::string::npos);
    std::system(("rm -rf " + d).c_str());
}

TEST(unopened_log_is_inert) {
    DiagLog log;
    log.append("x");
    CHECK(log.pending_bytes() == 0);
    CHECK(log.flush());
    log.crash("CRASH nothing");
    DiagLog bad;
    CHECK(!bad.open("/nonexistent-dir-ngb/diag-001.txt"));
}
