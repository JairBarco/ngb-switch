// SPDX-License-Identifier: GPL-3.0-or-later
// Self-profiler: histogram math, scene windowing and markers, key aggregation, output format, size bounds and a
// synthetic sampling run through the real sampler thread (synthetic pcs only, no game data).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>

#include "check.hpp"
#include "prof_sampler.hpp"
#include "profiler.hpp"

using namespace ngb::prof;

namespace {
std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream in(s);
    for (std::string l; std::getline(in, l);) v.push_back(l);
    return v;
}
unsigned count_prefix(const std::vector<std::string>& v, const char* p) {
    unsigned n = 0;
    for (const auto& l : v) n += l.rfind(p, 0) == 0;
    return n;
}
}  // namespace

TEST(ms_histogram_percentiles) {
    MsHistogram h;
    CHECK(h.percentile(50) == 0 && h.count() == 0);
    for (int i = 0; i < 95; ++i) h.add(10.0);
    for (int i = 0; i < 5; ++i) h.add(80.0);   // overflow bin
    CHECK(h.count() == 100);
    CHECK(h.percentile(50) >= 10.0 && h.percentile(50) <= 10.25 + 1e-9);
    CHECK(h.percentile(95) <= 10.25 + 1e-9);
    CHECK(h.percentile(99) == 80.0);   // never above the largest sample
    CHECK(h.percentile(100) == 80.0);
    h.add(-1);
    h.add(0.0 / 0.0);
    CHECK(h.count() == 100);   // bad values ignored
}

TEST(key_counts_top_and_full_table) {
    KeyCounts k(4);   // 16 slots, 14 usable
    for (int i = 0; i < 5; ++i) k.add(100);
    for (int i = 0; i < 5; ++i) k.add(50);
    k.add(7);
    auto t = k.top(2);
    CHECK(t.size() == 2 && t[0].first == 50 && t[0].second == 5 && t[1].first == 100);   // tie: lower key first
    for (std::uint32_t i = 0; i < 100; ++i) k.add(1000 + i);
    CHECK(k.distinct() <= 15 && k.lost() > 0);   // bounded, loss counted
    k.reset();
    CHECK(k.distinct() == 0 && k.lost() == 0);
}

TEST(scene_windowing_and_top_functions) {
    Config c;
    c.scene_ms = 10000;
    c.top_n = 3;
    Profiler p(c);
    // 25 s of samples every 10 ms: scenes at 0-10 s, 10-20 s and a partial 20-25 s.
    for (std::uint64_t t = 0; t < 25000; t += 10) {
        const std::uint32_t pc = t < 10000 ? 0x1000 + (t % 30 == 0 ? 0x400 : 0) : 0x9000;
        p.sample(t, pc + 4, kLifted, kParse);
    }
    p.finish(25000);
    const std::string o = p.take_output();
    const auto l = lines(o);
    CHECK(count_prefix(l, "PROF_CFG v=1 hz=500 ") == 1);
    CHECK(count_prefix(l, "PROF s=1 t=0 ms=10000 samples=1000") == 1);
    CHECK(count_prefix(l, "PROF s=2 t=10 ms=10000 samples=1000") == 1);
    CHECK(count_prefix(l, "PROF s=3 t=20 ms=5000 samples=500") == 1);
    CHECK(count_prefix(l, "PROF s=T t=0 ms=25000 samples=2500") == 1);
    CHECK(o.find("HOT s=1 r=1 id=0x1000 n=666") != std::string::npos);   // 64-byte buckets: 0x1004 -> 0x1000
    CHECK(o.find("HOT s=1 r=2 id=0x1400 n=334") != std::string::npos);
    CHECK(o.find("HOT s=2 r=1 id=0x9000 n=1000") != std::string::npos);
    CHECK(o.find("guest=lifted:1000 render=parse:1000") != std::string::npos);
    CHECK(count_prefix(l, "PROF_END scenes=3 dropped=0") == 1);
    CHECK(count_prefix(l, "HOT s=1 ") == 2);   // only two distinct keys
}

TEST(record_thread_zones_only_with_the_render_split) {
    Config c;
    c.scene_ms = 10000;
    Profiler p(c);
    for (std::uint64_t t = 0; t < 100; ++t) p.sample(t, 0x1000, kLifted, kParse);   // split off: no record= field
    for (std::uint64_t t = 10000; t < 10100; ++t) p.sample(t, 0x1000, kLifted, kParse, t % 4 ? kRecord : kRenderIdle);
    p.finish(10100);
    const std::string o = p.take_output();
    const auto l = lines(o);
    bool first_plain = false, second_split = false;
    for (const auto& x : l) {
        if (x.rfind("PROF s=1 ", 0) == 0) first_plain = x.find(" record=") == std::string::npos;
        if (x.rfind("PROF s=2 ", 0) == 0) second_split = x.find(" render=parse:100 record=idle:25,record:75") != std::string::npos;
    }
    CHECK(first_plain);
    CHECK(second_split);
}

TEST(symbols_merge_pcs_into_functions) {
    Config c;
    Profiler p(c);
    p.set_symbols({0x2000, 0x1000, 0x3000}, 0x4000);
    p.sample(0, 0x1010, kLifted, kRenderIdle);
    p.sample(1, 0x1ff0, kLifted, kRenderIdle);
    p.sample(2, 0x2abc, kShim, kRenderIdle);
    p.sample(3, 0x5000, kLifted, kRenderIdle);   // outside the table: 64-byte bucket
    p.sample(4, 0, kGuestIdle, kRenderIdle);     // no pc
    p.finish(5);
    const std::string o = p.take_output();
    CHECK(o.find("PROF_KEY key=fn") != std::string::npos);
    CHECK(o.find("HOT s=1 r=1 id=0x1000 n=2") != std::string::npos);
    CHECK(o.find("id=0x2000 n=1") != std::string::npos);
    CHECK(o.find("id=0x5000 n=1") != std::string::npos);
    CHECK(o.find("nopc=1") != std::string::npos);
    CHECK(o.find("guest=lifted:3,shim:1,idle:1") != std::string::npos);
}

TEST(markers_split_scenes_and_label_them) {
    Profiler p;
    p.sample(0, 0x100, kLifted, kParse);
    p.sample(3000, 0x100, kLifted, kParse);
    p.marker(4000, "level 2/boss!");   // sanitised
    p.sample(4500, 0x200, kLifted, kParse);
    p.finish(6000);
    const std::string o = p.take_output();
    CHECK(o.find("PROF s=1 t=0 ms=4000 samples=2") != std::string::npos);
    CHECK(o.find("PROF s=2 t=4 ms=2000 samples=1 nopc=0 label=level_2_boss_") != std::string::npos);
}

TEST(frame_breakdown_percentiles_and_worst) {
    Profiler p;
    for (int i = 0; i < 100; ++i) {
        FrameTimes f;
        f.frame = i < 95 ? 33.3 : 100.0;
        f.guest_cpu = 10;
        f.render = 5;
        f.vblank_wait = 2;
        p.frame(static_cast<std::uint64_t>(i) * 33, f);
    }
    for (int i = 0; i < 10; ++i) p.guest_flip(static_cast<std::uint64_t>(i) * 330, 66.6);   // the game flips every other frame
    p.finish(3400);
    const std::string o = p.take_output();
    CHECK(o.find("frames=100 frame=33.5/33.5/100.0 gframe=66.6/66.6/66.6") != std::string::npos);
    CHECK(o.find("guest_cpu=10.0/10.0/10.0") != std::string::npos);
    CHECK(o.find("vblank=2.0/2.0/2.0") != std::string::npos);
    const auto l = lines(o);
    CHECK(count_prefix(l, "WORST s=1 ") == 8);
    CHECK(o.find("WORST s=1 r=1 frame=100.0") != std::string::npos);
}

TEST(output_is_bounded_for_a_long_run) {
    Config c;
    c.max_bytes = 16384;
    c.scene_ms = 1000;
    Profiler p(c);
    std::size_t taken = 0;
    unsigned x = 12345;
    for (std::uint64_t t = 0; t < 3600ull * 1000; t += 2) {   // one hour, 500 Hz
        x = x * 1664525u + 1013904223u;
        p.sample(t, 0x1000 + (x >> 8) % 20000 * 4, static_cast<std::uint8_t>(x % kGuestStates), static_cast<std::uint8_t>(x % kRenderPhases));
        if (t % 16 == 0) {
            FrameTimes f;
            f.frame = 16 + x % 40;
            p.frame(t, f);
        }
        if (t % 5000 == 0) taken += p.take_output().size();
    }
    p.finish(3600ull * 1000);
    const std::string last = p.take_output();
    taken += last.size();
    CHECK(taken <= c.max_bytes);
    CHECK(p.emitted_bytes() <= c.max_bytes);
    CHECK(p.scenes_dropped() > 0);                       // the cap was hit and counted
    CHECK(last.find("PROF s=T ") != std::string::npos);  // the run total always fits
    CHECK(last.find("PROF_END ") != std::string::npos);
    CHECK(last.find("HOT s=T r=30 ") != std::string::npos);
}

TEST(frame_cause_names_the_dominant_phase) {
    FrameTimes f;
    f.frame = 80;
    f.render = 40;
    f.gpu_wait = 10;
    CHECK(std::strcmp(frame_cause(f), "render") == 0);
    f.render = 5;
    f.gpu_wait = 60;
    CHECK(std::strcmp(frame_cause(f), "gpu_wait") == 0);
    FrameTimes g;
    g.frame = 400;   // a compile or I/O wait no phase saw
    g.guest_cpu = 10;
    CHECK(std::strcmp(frame_cause(g), "unattributed") == 0);
}

// Scenes are classed from their own counters; PROF_CLASS sums game frames per class at the end of the run, and the
// frame breakdown survives in a scene written at the lowest level.
TEST(scene_classes_and_per_class_percentiles) {
    Config c;
    c.scene_ms = 1000;
    Profiler p(c);
    std::uint64_t t = 0;
    auto scene = [&](std::uint8_t guest, std::uint8_t render, double gframe, double worst_render) {
        const std::uint64_t t0 = t;
        for (; t < t0 + 1000; t += 2) p.sample(t, 0x1000, guest, render);
        for (std::uint64_t k = t0; k < t0 + 1000; k += static_cast<std::uint64_t>(gframe)) {
            p.guest_flip(k, gframe);
            FrameTimes f;
            f.frame = gframe;
            f.render = worst_render * 0.5;
            p.frame(k, f);
        }
        FrameTimes w;
        w.frame = 90;
        w.render = worst_render;
        p.frame(t0 + 500, w);
    };
    CHECK(g_prof_active.load());
    scene(kWaitVblank, kRenderIdle, 16.7, 1);   // menu
    scene(kWaitFlip, kParse, 33.3, 60);         // gameplay: render bound
    // rc11: the scene just closed (the menu one, when the gameplay scene began) is published for per-flip consumers
    CHECK(g_scene_closed.load() == ((1u << 4) | static_cast<unsigned>(kClsMenu)));
    scene(kWaitFlip, kParse, 50.0, 70);         // gameplay, missing 30 fps
    scene(kShim, kRenderIdle, 16.7, 1);         // movie (the kernels run in the shim zone)
    scene(kWaitObject, kRenderIdle, 300, 1);    // loading
    p.finish(t);
    const std::string o = p.take_output();
    CHECK(o.find("PROF s=1 t=0 ms=1000") != std::string::npos);
    CHECK(o.find(" cls=menu ") != std::string::npos);
    CHECK(o.find(" cls=gameplay ") != std::string::npos);
    CHECK(o.find(" cls=movie ") != std::string::npos);
    CHECK(o.find(" cls=loading ") != std::string::npos);
    CHECK(o.find("PROF_CLASS cls=gameplay scenes=2 ") != std::string::npos);
    CHECK(o.find("PROF_CLASS cls=menu scenes=1 ") != std::string::npos);
    CHECK(o.find("over30=20 ") != std::string::npos);   // the 50 ms scene: 20 game frames over budget
    CHECK(o.find("worst=90.0 why=render s=2") != std::string::npos);   // the first scene with the slowest frame
    CHECK(o.find("WORST s=2 r=1 frame=90.0") != std::string::npos);
    CHECK(o.find("why=render") != std::string::npos);
}

TEST(render_thread_pcs_per_scene_class_and_run) {
    Config c;
    c.scene_ms = 1000;
    Profiler p(c);
    for (std::uint64_t t = 0; t < 1000; t += 2) {
        p.sample(t, 0x1000, kWaitFlip, kParse);
        p.render_sample(t, t % 8 ? 0x8040 : 0x9000);   // 3/4 in one bucket
        p.render_sample(t, 0);                         // no pc: not counted
    }
    for (std::uint64_t k = 0; k < 1000; k += 33) p.guest_flip(k, 33.3);
    p.finish(1000);
    const std::string o = p.take_output();
    CHECK(o.find("HOTR s=1 r=1 id=0x8040 n=375 of=500") != std::string::npos);
    CHECK(o.find("HOTR s=gameplay r=1 id=0x8040 n=375 of=500") != std::string::npos);
    CHECK(o.find("HOTR s=T r=2 id=0x9000 n=125 of=500") != std::string::npos);
    Profiler q;   // without render samples nothing is written
    q.sample(0, 0x1000, kLifted, kRenderIdle);
    q.finish(10);
    CHECK(q.take_output().find("HOTR") == std::string::npos);
}

TEST(config_is_clamped_and_default_budget_is_64k) {
    Config c;
    CHECK(c.max_bytes == 65536 && c.top_n == 30 && c.scene_ms == 10000);
    c.hz = 1;
    c.top_n = 999;
    c.max_bytes = 10;
    c.scene_ms = 5;
    const Config k = Config::clamped(c);
    CHECK(k.hz == 20 && k.top_n == 40 && k.max_bytes == 8192 && k.scene_ms == 1000);
}

TEST(synthetic_sampling_thread) {
    Config c;
    c.hz = 1000;
    c.scene_ms = 1000;
    c.source = "synthetic";
    Profiler p(c);
    std::atomic<std::uint32_t> pc{0x4000};
    g_guest = kLifted;
    g_render = kRecord;
    Sampler s(p, [&] { return pc.load(); });
    CHECK(s.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    pc = 0x8000;
    g_guest = kWaitFlip;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    s.stop();
    p.finish(s.now_ms());
    const SamplerStats st = s.stats();
    CHECK(st.ticks >= 50 && st.ticks <= 400);   // ~1 kHz for 0.3 s, generous for a loaded CI host
    const std::string o = p.take_output();
    CHECK(o.find("src=synthetic") != std::string::npos);
    CHECK(o.find("id=0x4000") != std::string::npos && o.find("id=0x8000") != std::string::npos);
    CHECK(o.find("flip:") != std::string::npos && o.find("lifted:") != std::string::npos);
    CHECK(o.find("record:") != std::string::npos);
    CHECK(s.cost_line().rfind("PROF_COST hz=1000 ticks=", 0) == 0);
    g_guest = kLifted;
    g_render = kRenderIdle;
}

// rc11 stall trace: the new zones have names, the raw trace has one line per tick, and the CPU-speed model holds only
// threads that were doing CPU work, for (factor - 1) times what they ran.
TEST(raw_trace_and_cpu_model) {
    CHECK(std::strcmp(guest_name(kIo), "io") == 0 && std::strcmp(guest_name(kZpack), "zpack") == 0);
    CHECK(std::strcmp(render_name(kTexDecode), "texdecode") == 0 && std::strcmp(render_name(kPipeWait), "pipewait") == 0 &&
          std::strcmp(render_name(kDrain), "drain") == 0);
    Config c;
    c.hz = 1000;
    c.scene_ms = 1000;
    Profiler p(c);
    std::FILE* raw = std::tmpfile();
    CHECK(raw != nullptr);
    std::atomic<unsigned> holds{0}, bad_mask{0};
    std::atomic<long long> held_ns{0};
    g_guest = kWaitVblank;
    g_render = kRenderIdle;
    g_record = kRenderIdle;
    Sampler s(p, [] { return std::uint32_t{0x4000}; });
    s.set_raw(raw);
    s.set_cpu_model(3, [&](unsigned mask, std::int64_t ns) {
        ++holds;
        if (mask != 5u) ++bad_mask;
        held_ns += ns;
    });
    CHECK(s.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(holds.load() == 0);   // everything waits or is idle: nothing to slow down
    g_guest = kLifted;
    g_record = kRecord;
    { AuxScope aux(kAuxCompile); std::this_thread::sleep_for(std::chrono::milliseconds(120)); }
    s.stop();
    g_guest = kLifted;
    g_record = kRenderIdle;
    CHECK(holds.load() >= 20 && bad_mask.load() == 0);   // guest (bit 0) and record thread (bit 2)
    CHECK(held_ns.load() / static_cast<long long>(holds.load()) >= 1000000 &&
          held_ns.load() / static_cast<long long>(holds.load()) <= 4000000);   // 2 x (one to two periods)
    std::rewind(raw);
    unsigned n = 0, lifted = 0, compiling = 0;
    char line[160];
    while (std::fgets(line, sizeof line, raw)) {
        long long t;
        unsigned g, r, rec, io, pre, comp, urg, gf, pr, pc;
        if (std::sscanf(line, "%lld %u %u %u %u %u %u %u %u %u %x", &t, &g, &r, &rec, &io, &pre, &comp, &urg, &gf, &pr, &pc) != 11) continue;
        ++n;
        lifted += g == kLifted && rec == kRecord && pc == 0x4000;
        compiling += comp == 1;
    }
    std::fclose(raw);
    CHECK(n == s.stats().ticks && lifted >= 20 && compiling >= 20 && compiling <= lifted);
}

#if defined(__APPLE__)
namespace {
__attribute__((noinline)) std::uint64_t burn(std::atomic<bool>& stop) {
    std::uint64_t x = 1;
    while (!stop.load(std::memory_order_relaxed)) x = x * 6364136223846793005ull + 1442695040888963407ull;
    return x;
}
}  // namespace
TEST(host_pc_source_reads_a_running_thread) {
    std::atomic<bool> stop{false};
    std::thread worker([&] { volatile std::uint64_t r = burn(stop); (void)r; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    PcSource src = make_host_pc_source(worker.native_handle());
    CHECK(static_cast<bool>(src));
    unsigned hits = 0;
    for (int i = 0; i < 50; ++i) {
        hits += src() != 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop = true;
    worker.join();
    CHECK(hits >= 40);   // a user-space thread is almost always inside the executable
}
#endif
