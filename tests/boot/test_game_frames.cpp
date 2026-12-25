// SPDX-License-Identifier: GPL-3.0-or-later
// GameFrames (src/switch/boot/game_frames.hpp): the game NRO's renderer hookup on the CPU reference renderer, fed the
// synthetic Kelvin streams through the PGRAPH tap as the NV2A puller would. The frame the presenter takes must equal
// the CPU renderer's own output for the same stream. Synthetic methods only; no GPU, no game data.
#include <atomic>

#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/devices/nv2a.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/gpu_backend.hpp"
#include "../../src/pgraph/pgraph_tap.hpp"
#include "../../src/switch/boot/game_frames.hpp"

#include <vector>

using ngb::boot::GameFrames;

namespace {
void feed(GameFrames& gf, const ngbt_nv::Stream& s) {
    for (const auto& mp : s.m) gf.tap()->method(ngb::dev::Nv2aMethod{0, 0x97, mp.first, mp.second, false});
}
}  // namespace

TEST(cpu_frames_match_the_reference) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;  // the flip returns once the render thread has drawn it
    CHECK(gf.start_cpu(o));
    CHECK(gf.kind() == GameFrames::Kind::Cpu);
    ngb::overlay::Image out;
    CHECK(!gf.take(out));
    ngbt_nv::Stream s = ngbt_nv::scene_clear();
    feed(gf, s);
    CHECK(gf.flips() == 1u);
    CHECK(gf.take(out));
    CHECK(!gf.take(out));  // taken once
    ngb::gfx::NvCpuRenderer ref;
    ngb::gfx::Image want;
    ngbt_nv::Stream s2 = ngbt_nv::scene_clear();
    CHECK(ngbt_nv::run(s2, ref, &want));
    CHECK_EQ(out.w, want.w);
    CHECK_EQ(out.h, want.h);
    bool same = out.rgba.size() == want.rgba.size();
    for (std::size_t i = 0; same && i < want.rgba.size(); ++i)
        same = (i % 4 == 3) ? out.rgba[i] == 255 : out.rgba[i] == want.rgba[i];
    CHECK(same);
    CHECK(gf.summary().find("renderer=cpu present=readback flips=1 taken=1") != std::string::npos);
    gf.stop();
    gf.stop();
}

// Self-test hook: on_flip is called once per presented flip with a counter from 1 and a reader of that frame; without it nothing
// is called and the frame is the same.
TEST(on_flip_reports_each_flip_and_reads_the_frame_on_request) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    std::vector<std::uint64_t> seen;
    int read_w = 0, read_h = 0;
    std::size_t read_bytes = 0;
    o.on_flip = [&](std::uint64_t flip, const GameFrames::Options::FrameReader& rd) {
        seen.push_back(flip);
        if (flip == 2) {   // only the checkpoint flip reads the frame back
            std::vector<std::uint8_t> rgba;
            if (rd(&rgba, &read_w, &read_h)) read_bytes = rgba.size();
        }
    };
    CHECK(gf.start_cpu(o));
    ngbt_nv::Stream s = ngbt_nv::scene_clear();
    feed(gf, s);
    ngbt_nv::Stream s2 = ngbt_nv::scene_clear();
    feed(gf, s2);
    gf.stop();
    CHECK(seen == (std::vector<std::uint64_t>{1, 2}));
    CHECK(read_w > 0 && read_h > 0 && read_bytes == static_cast<std::size_t>(read_w) * read_h * 4);
}

// Lab "Capture next frame" (src/pgraph/frame_capture.hpp): armed, the frame after the next flip is written with the
// Kelvin state at its start, its methods, RAMIN and guest RAM; it replays to the image the stream draws. Synthetic
// stream and RAM only.
TEST(capture_next_frame_writes_a_replayable_file) {
    std::vector<std::uint8_t> ram(1u << 20);
    for (std::size_t i = 0; i < ram.size(); ++i) ram[i] = static_cast<std::uint8_t>(i * 7);
    ngb::dev::Nv2a nv;
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    CHECK(!gf.arm_capture("unused.ngbcap", ""));   // not started
    CHECK(gf.start_cpu(o));
    gf.tap()->attach(nv);
    nv.set_ram(ngb::dev::RamView{&ram, [](void* u, std::uint32_t phys, std::uint32_t len) -> std::uint8_t* {
                   auto* v = static_cast<std::vector<std::uint8_t>*>(u);
                   return phys + static_cast<std::uint64_t>(len) <= v->size() ? v->data() + phys : nullptr;
               }},
               static_cast<std::uint32_t>(ram.size()));
    const std::string path = "capture-test.ngbcap";   // the test directory; removed below
    gf.set_capture_context([] { return std::string("context clocks=test\n"); });
    CHECK(gf.arm_capture(path, "test"));
    CHECK(!gf.arm_capture(path, "test"));   // one pending capture at a time
    feed(gf, ngbt_nv::scene_clear());       // its flip starts the capture
    CHECK_EQ(gf.captures_finished(), 0u);
    feed(gf, ngbt_nv::scene_triangle());    // the captured frame
    CHECK_EQ(gf.captures_finished(), 1u);
    CHECK(gf.capture_result().find("path=" + path) == 0);
    feed(gf, ngbt_nv::scene_clear());       // idle again: nothing more is written
    CHECK_EQ(gf.captures_finished(), 1u);
    gf.stop();
    std::vector<std::uint8_t> bytes;
    CHECK(ngb::gfx::read_file_bytes(path, &bytes));
    ngb::gfx::NvCapture c;
    std::string err;
    CHECK(ngb::gfx::nv_capture_read(bytes.data(), bytes.size(), &c, &err));
    std::remove(path.c_str());
    // R5: the captured frame's own reference image and its settings/clock record, next to the capture.
    std::vector<std::uint8_t> png, txt;
    CHECK(ngb::gfx::read_file_bytes(path + ".ref.png", &png) && png.size() > 8 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
    CHECK(ngb::gfx::read_file_bytes(path + ".settings.txt", &txt));
    const std::string rec(txt.begin(), txt.end());
    CHECK(rec.find("capture=" + path) != std::string::npos && rec.find("meta=test") != std::string::npos &&
          rec.find("renderer=cpu") != std::string::npos && rec.find("quality scale=") != std::string::npos &&
          rec.find("ref=png") != std::string::npos && rec.find("wall=") != std::string::npos &&
          rec.find("context clocks=test") != std::string::npos);
    std::remove((path + ".ref.png").c_str());
    std::remove((path + ".settings.txt").c_str());
    CHECK(c.meta == "test");
    CHECK(c.ram == ram);
    CHECK_EQ(c.ramin.size(), 0x100000u);
    ngbt_nv::Stream tri = ngbt_nv::scene_triangle();
    CHECK_EQ(c.methods.size(), tri.m.size());
    ngb::gfx::NvCpuRenderer r1, r2;
    ngb::gfx::Image want, got;
    CHECK(ngbt_nv::run(tri, r1, &want));
    CHECK_EQ(ngb::gfx::nv_capture_replay(c, r2, 1, ngb::gfx::Kelvin::ShadowPolicy::Legacy,
                                         [&](const ngb::gfx::NvSurface& s) { r2.read(s, &got); }),
             1u);
    CHECK(got.w == want.w && got.rgba == want.rgba);
}

TEST(split_frames_match_the_reference) {
    // rc8 render split (Options::split): Kelvin on the render thread, the CPU renderer on the record thread.
    // Scenes without guest RAM (the tap has no NV2A model attached here): a clear and an inline-array triangle.
    for (const ngbt_nv::Stream& scene : {ngbt_nv::scene_clear(), ngbt_nv::scene_triangle()}) {
        GameFrames gf;
        GameFrames::Options o;
        o.flip_wait_ms = 2000;
        o.split = true;
        std::atomic<int> record_started{0};
        o.on_record_thread = [&record_started] { record_started.fetch_add(1); };
        CHECK(gf.start_cpu(o));
        ngbt_nv::Stream s = scene;
        feed(gf, s);
        CHECK(gf.split_line().find("SPLIT on=1 mode=split fallback=0 reason=none ahead_max=") == 0);
        CHECK(gf.split_line().find(" transitions=0 restarts=0 last_reason=none inline_ms=0 bad_windows=0") != std::string::npos);
        gf.stop();   // drains the record thread: the flip is presented
        CHECK_EQ(record_started.load(), 1);
        ngb::overlay::Image out;
        CHECK(gf.take(out));
        ngb::gfx::NvCpuRenderer ref;
        ngb::gfx::Image want;
        ngbt_nv::Stream s2 = scene;
        CHECK(ngbt_nv::run(s2, ref, &want));
        bool same = out.w == want.w && out.h == want.h && out.rgba.size() == want.rgba.size();
        for (std::size_t i = 0; same && i < want.rgba.size(); ++i)
            same = (i % 4 == 3) ? out.rgba[i] == 255 : out.rgba[i] == want.rgba[i];
        CHECK_MSG(same, scene.name);
    }
    GameFrames off;
    CHECK(off.start_cpu(GameFrames::Options()));
    CHECK(off.split_line() == "SPLIT on=0 mode=off reason=env");
    off.stop();
}

TEST(install_hands_the_tap_to_the_nv2a_model) {
    GameFrames gf;
    CHECK(gf.start_cpu(GameFrames::Options()));
    CHECK(!gf.start_cpu(GameFrames::Options()));  // once
    CHECK(ngb::dev::method_tap() == nullptr);
    gf.install();
    CHECK(ngb::dev::method_tap() == gf.tap());
    gf.stop();
    CHECK(ngb::dev::method_tap() == nullptr);
}

TEST(vulkan_needs_the_build_flag) {
    GameFrames gf;
    std::string err;
    if (!GameFrames::vulkan_built()) {
        CHECK(!gf.start_vulkan(nullptr, GameFrames::Options(), &err));
        CHECK(err.find("NGB_SPV_DIR") != std::string::npos);
    }
    CHECK(gf.kind() == GameFrames::Kind::Off);
    CHECK(std::string(GameFrames::kind_name(GameFrames::Kind::Vulkan)) == "vulkan");
}

namespace {
// A GPU renderer stand-in whose device is "lost" after `budget` calls: every later call is a no-op, as on Vulkan.
struct LosingRenderer final : ngb::gfx::NvRenderer {
    ngb::gfx::NvCpuRenderer inner;
    int budget;
    explicit LosingRenderer(int b) : budget(b) {}
    bool alive() { return budget-- > 0; }
    void clear(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, const ngb::gfx::Vec4& c, unsigned m) override {
        if (alive()) inner.clear(s, r, c, m);
    }
    void clear_zs(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        if (alive()) inner.clear_zs(s, r, d, z, st, v);
    }
    void draw(const ngb::gfx::NvSurface& s, const ngb::gfx::NvDrawState& st, const std::vector<ngb::gfx::NvVertex>& t) override {
        if (alive()) inner.draw(s, st, t);
    }
    bool read(const ngb::gfx::NvSurface& s, ngb::gfx::Image* out) override { return budget > 0 && inner.read(s, out); }
    bool fatal() const override { return budget <= 0; }
};
}  // namespace

// R-06: a GPU renderer that loses its device mid-run is replaced by the CPU renderer; frames keep coming and match it.
TEST(fatal_gpu_renderer_falls_back_to_cpu) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    CHECK(gf.start_custom(std::unique_ptr<ngb::gfx::NvRenderer>(new LosingRenderer(1)), GameFrames::Kind::Vulkan, o));
    CHECK(gf.kind() == GameFrames::Kind::Vulkan);
    CHECK(!gf.gpu_lost());
    ngbt_nv::Stream s = ngbt_nv::scene_triangle();
    feed(gf, s);   // the clear uses the budget; the draw finds the device lost
    CHECK(gf.gpu_lost());
    CHECK(gf.kind() == GameFrames::Kind::Cpu);
    gf.release_lost_gpu();
    ngbt_nv::Stream s2 = ngbt_nv::scene_triangle();
    feed(gf, s2);  // a full frame on the CPU renderer
    ngb::overlay::Image out;
    CHECK(gf.take(out));
    ngb::gfx::NvCpuRenderer ref;
    ngb::gfx::Image want;
    ngbt_nv::Stream s3 = ngbt_nv::scene_triangle();
    CHECK(ngbt_nv::run(s3, ref, &want));
    bool same = out.w == want.w && out.rgba.size() == want.rgba.size();
    for (std::size_t i = 0; same && i < want.rgba.size(); ++i)
        same = (i % 4 == 3) || out.rgba[i] == want.rgba[i];
    CHECK(same);
    CHECK(gf.summary().find("renderer=cpu") != std::string::npos);
    gf.stop();
}

namespace {
// A GPU backend as GameFrames sees one that is not the Vulkan renderer (deko3d): the CPU reference renderer behind the
// pgraph::GpuBackend interface, without pipelines to cache and without a zero-copy snapshot.
struct FakeNativeBackend final : ngb::pgraph::GpuBackend {
    ngb::gfx::NvCpuRenderer cpu;
    std::string none, name = "fake";
    ngb::pgraph::GpuWorkCounters counters;
    ngb::pgraph::GpuPassTable table;
    bool lost = false;
    void clear(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, const ngb::gfx::Vec4& c, unsigned m) override { cpu.clear(s, r, c, m); }
    void clear_zs(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, bool d, float dv, bool st, std::uint8_t sv) override {
        cpu.clear_zs(s, r, d, dv, st, sv);
    }
    void draw(const ngb::gfx::NvSurface& s, const ngb::gfx::NvDrawState& st, const std::vector<ngb::gfx::NvVertex>& t) override {
        ++counters.draws;
        cpu.draw(s, st, t);
    }
    bool read(const ngb::gfx::NvSurface& s, ngb::gfx::Image* out) override { return cpu.read(s, out); }
    bool fatal() const override { return lost; }
    ngb::pgraph::GpuBackendKind kind() const override { return ngb::pgraph::GpuBackendKind::Deko3d; }
    const std::string& error() const override { return name; }
    const std::string& device_name() const override { return name; }
    const std::string& bc_status() const override { return name; }
    void set_async_uber(bool) override {}
    void set_pipeline_seeds(std::vector<std::string>) override {}
    const char* pipeline_seed_status() const override { return "none"; }
    void set_prewarm_also_samples(std::vector<int>) override {}
    bool open_pipeline_cache(ngb::gfx::FileSystem&, const std::string&) override { return true; }
    bool save_pipeline_cache() override { return true; }
    std::size_t add_prewarm_recipes(ngb::gfx::FileSystem&, const std::string&) override { return 0; }
    void wait_pipelines() override {}
    std::size_t begin_prewarm_phase(unsigned, void (*)()) override { return 0; }
    ngb::pgraph::GpuPrewarmPhase prewarm_phase() override { return {}; }
    void end_prewarm_phase(bool) override {}
    ngb::pgraph::GpuPipelineStats pipeline_stats() const override { return {}; }
    ngb::pgraph::GpuPipelineStats pipeline_stats_published() const override { return {}; }
    ngb::pgraph::StageModuleCounts stage_module_counts() const override { return {}; }
    void set_target_budget(std::uint64_t) override {}
    void set_texture_budget(std::uint64_t) override {}
    std::uint64_t texture_budget() const override { return 0; }
    std::uint64_t texture_bytes() const override { return 0; }
    std::uint64_t ring_bytes() const override { return 0; }
    std::uint64_t target_bytes() const override { return 0; }
    ngb::pgraph::GpuMemoryBlocks memory_blocks() const override { return {4096, 8192, true}; }
    const ngb::pgraph::GpuWorkCounters& work() const override { return counters; }
    bool gpu_pass_profiling() const override { return false; }
    ngb::pgraph::GpuPassTable& gpu_pass_table() override { return table; }
    const std::string& gpu_timestamp_status() const override { return none; }
    bool snapshot_frame(const ngb::gfx::NvSurface&, ngb::pgraph::GpuFrameHandle*, std::uint64_t) override { return false; }
    bool snapshots() const override { return false; }
};
}  // namespace

// NGB_GFX_BACKEND=deko3d: a backend the caller opened renders through the same hookup; without a zero-copy presenter
// its frames come through read(), and they are the reference renderer's.
TEST(native_backend_renders_through_the_interface) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    std::string err;
    CHECK(!gf.start_gpu(nullptr, o, &err));
    CHECK(err == "no backend");
    CHECK(std::string(gf.gpu_backend_name()) == "none");
    std::uint64_t got_cmd = 0, got_data = 0, ring_calls = 0;
    o.memory_sample = [&](std::uint64_t, std::uint64_t, std::uint64_t) { ++ring_calls; };
    o.memory_blocks_sample = [&](std::uint64_t cmd, std::uint64_t data) { got_cmd = cmd; got_data = data; };
    CHECK(gf.start_gpu(std::unique_ptr<ngb::pgraph::GpuBackend>(new FakeNativeBackend), o, &err));
    CHECK(!gf.start_gpu(std::unique_ptr<ngb::pgraph::GpuBackend>(new FakeNativeBackend), o, &err));   // once
    CHECK(err == "already started");
    CHECK(gf.kind() == GameFrames::Kind::Vulkan);   // "the GPU renderer"
    CHECK(std::string(gf.gpu_backend_name()) == "deko3d");
    CHECK(!gf.gpu_present());   // no presenter asked for snapshots
    CHECK(gf.begin_prewarm_phase(2, nullptr) == 0u);   // nothing to compile
    CHECK(!gf.prewarm_phase().active);
    gf.end_prewarm_phase(false);
    ngbt_nv::Stream s = ngbt_nv::scene_triangle();
    feed(gf, s);
    ngb::overlay::Image out;
    CHECK(gf.take(out));
    ngb::gfx::NvCpuRenderer ref;
    ngb::gfx::Image want;
    ngbt_nv::Stream s2 = ngbt_nv::scene_triangle();
    CHECK(ngbt_nv::run(s2, ref, &want));
    bool same = out.w == want.w && out.rgba.size() == want.rgba.size();
    for (std::size_t i = 0; same && i < want.rgba.size(); ++i) same = (i % 4 == 3) || out.rgba[i] == want.rgba[i];
    CHECK(same);
    gf.stop();
    CHECK(ring_calls >= 1 && got_cmd == 4096 && got_data == 8192);   // the backend's own blocks reach the ledger hook after each flip
}

// Zero-copy path: each flip is a snapshot; the image the presenter holds is passed as "avoid" until a newer one is taken.
TEST(gpu_path_hands_out_snapshots_and_protects_the_held_image) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    CHECK(gf.start_custom(std::unique_ptr<ngb::gfx::NvRenderer>(new ngb::gfx::NvCpuRenderer), GameFrames::Kind::Vulkan, o));
    std::vector<std::uint64_t> avoided;
    std::uint64_t next = 100;
    gf.set_snapshot_fn([&](const ngb::gfx::NvSurface& s, std::uint64_t avoid, ngb::boot::GpuFrameRef* f) {
        avoided.push_back(avoid);
        f->image = next++;
        f->w = s.w;
        f->h = s.h;
        return true;
    });
    CHECK(gf.gpu_present());
    ngb::boot::GpuFrameRef f;
    CHECK(!gf.take_gpu(&f));
    ngbt_nv::Stream s = ngbt_nv::scene_clear();
    feed(gf, s);
    CHECK(gf.gpu_fresh() && gf.gpu_fresh());     // the grace window's peek takes nothing
    CHECK(gf.take_gpu(&f) && f.image == 100u && f.w == ngbt_nv::kW);
    CHECK(!gf.take_gpu(&f) && !gf.gpu_fresh());  // taken once
    ngb::overlay::Image cpu;
    CHECK(!gf.take(cpu));                        // no readback on the GPU path
    ngbt_nv::Stream s2 = ngbt_nv::scene_clear();
    feed(gf, s2);
    CHECK(avoided.size() == 2u && avoided[0] == 0u && avoided[1] == 100u);   // the held image is protected
    CHECK(gf.summary().find("present=gpu") != std::string::npos);
    gf.set_gpu_present(false);                   // the presenter's GPU path failed: back to readback
    ngbt_nv::Stream s3 = ngbt_nv::scene_clear();
    feed(gf, s3);
    CHECK(gf.take(cpu) && cpu.w == ngbt_nv::kW);
    gf.stop();
}

// A fresh snapshot the presenter has not taken is the image the next snapshot rewrites: it is withdrawn before the
// renderer writes it, so a take_gpu() racing with the snapshot never hands out an image being rewritten.
TEST(gpu_path_withdraws_the_fresh_image_while_it_is_rewritten) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    CHECK(gf.start_custom(std::unique_ptr<ngb::gfx::NvRenderer>(new ngb::gfx::NvCpuRenderer), GameFrames::Kind::Vulkan, o));
    std::uint64_t next = 100;
    int racing_takes = 0;
    gf.set_snapshot_fn([&](const ngb::gfx::NvSurface& s, std::uint64_t, ngb::boot::GpuFrameRef* f) {
        ngb::boot::GpuFrameRef raced;
        if (gf.take_gpu(&raced)) ++racing_takes;   // the presenter's take in the middle of a snapshot
        f->image = next++;
        f->w = s.w;
        f->h = s.h;
        return true;
    });
    ngbt_nv::Stream s = ngbt_nv::scene_clear(), s2 = ngbt_nv::scene_clear();
    feed(gf, s);    // 100 fresh, not taken
    feed(gf, s2);   // rewrites it: the take inside the snapshot must not get 100
    CHECK_EQ(racing_takes, 0);
    ngb::boot::GpuFrameRef f;
    CHECK(gf.take_gpu(&f) && f.image == 101u);
    gf.stop();
}

// Options::on_render_thread (core pinning) runs once, on the render thread, before the first batch is decoded.
TEST(on_render_thread_runs_once_before_decoding) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    std::atomic<int> calls{0};
    o.on_render_thread = [&calls] { calls.fetch_add(1); };
    CHECK(gf.start_cpu(o));
    ngbt_nv::Stream s = ngbt_nv::scene_clear(), s2 = ngbt_nv::scene_clear();
    feed(gf, s);
    feed(gf, s2);
    CHECK_EQ(calls.load(), 1);
    gf.stop();
}

namespace {
struct QualityProbe final : ngb::gfx::NvRenderer {
    ngb::gfx::NvCpuRenderer inner;
    std::vector<double> scales;   // scale in force at each draw/clear call
    ngb::gfx::NvQuality q;
    void set_quality(const ngb::gfx::NvQuality& n) override { q = n; }
    void clear(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, const ngb::gfx::Vec4& c, unsigned m) override {
        scales.push_back(q.scale);
        inner.clear(s, r, c, m);
    }
    void clear_zs(const ngb::gfx::NvSurface& s, const ngb::gfx::IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        inner.clear_zs(s, r, d, z, st, v);
    }
    void draw(const ngb::gfx::NvSurface& s, const ngb::gfx::NvDrawState& st, const std::vector<ngb::gfx::NvVertex>& t) override {
        scales.push_back(q.scale);
        inner.draw(s, st, t);
    }
    bool read(const ngb::gfx::NvSurface& s, ngb::gfx::Image* out) override { return inner.read(s, out); }
};
}  // namespace

// F2: a quality change reaches the renderer at the next flip, never in the middle of a frame.
TEST(quality_applies_at_the_next_flip) {
    GameFrames gf;
    GameFrames::Options o;
    o.flip_wait_ms = 2000;
    auto* probe = new QualityProbe;
    CHECK(gf.start_custom(std::unique_ptr<ngb::gfx::NvRenderer>(probe), GameFrames::Kind::Cpu, o));
    ngb::gfx::NvQuality q;
    q.scale = 2.25;
    q.anisotropy = 8;
    gf.set_quality(q);   // between frames: the frame being decoded keeps its scale
    ngbt_nv::Stream s = ngbt_nv::scene_triangle(), s2 = ngbt_nv::scene_triangle();
    feed(gf, s);
    const std::size_t first = probe->scales.size();
    feed(gf, s2);
    const std::vector<double> scales = probe->scales;   // the flips waited for the render thread
    gf.stop();                                          // releases the probe
    CHECK(first > 0u && scales.size() > first);
    bool frame1 = true, frame2 = true;
    for (std::size_t i = 0; i < first; ++i) frame1 = frame1 && scales[i] == 1.0;
    for (std::size_t i = first; i < scales.size(); ++i) frame2 = frame2 && scales[i] == 2.25;
    CHECK(frame1 && frame2);
}

TEST(render_phases_line_is_per_flip_deltas) {
    // ADR 0041: the diag line divides the change since the previous block by the flips in between.
    using P = GameFrames::RenderPhases;
    P prev, now;
    CHECK(GameFrames::format_render_phases(now, prev) == "RENDER_PHASES none");
    prev.valid = now.valid = true;
    prev.flips = 10;
    now.flips = 20;
    now.busy_us = 80000;           // 8 ms per flip
    now.draw_ns = 50000000;        // 5 ms
    now.fence_ns = 10000000;       // 1 ms
    now.draws = 2000;              // 200 per flip
    now.submits = 80;              // 8 per flip
    now.vertex_bytes = 10 * 1024 * 300;
    now.vp_gpu_draws = 250;        // GFX-12: 25 per flip
    now.vp_cpu_vertices = 7010;
    now.gpu_us = 25000;            // 2.5 ms
    now.upload_ns = 3000000;       // rc11 P3: 0.3 ms per flip
    now.upload_bytes = 10 * 1024 * 64;
    now.staging_flushes = 5;
    const std::string l = GameFrames::format_render_phases(now, prev);
    CHECK(l.find("flips=10 ") != std::string::npos);
    CHECK(l.find("busy_ms=8.00 ") != std::string::npos);
    CHECK(l.find("draw_ms=5.00 ") != std::string::npos);
    CHECK(l.find("fence_ms=1.00 ") != std::string::npos);
    CHECK(l.find("draws=200 ") != std::string::npos);
    CHECK(l.find("submits=8.0 ") != std::string::npos);
    CHECK(l.find("vertex_kb=300 ") != std::string::npos);
    CHECK(l.find("vp_gpu_draws=25.0 vp_cpu_verts=701 gpu_ms=2.50") != std::string::npos);
    CHECK(l.find("upload_ms=0.300 upload_kb=64 staging_flushes=0.50 upload_deferred=0.0") != std::string::npos);
    CHECK(GameFrames::format_render_phases(prev, prev) == "RENDER_PHASES none");   // no flip in between
}

int main() { return ngbt::run_all("game_frames"); }
