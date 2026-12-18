// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_frames.hpp"

#include <algorithm>
#include <vector>

#include "frame_dir.hpp"

#include "../gfx/kelvin.hpp"
#include "../overlay/png.hpp"
#include "pgraph_tap.hpp"
#include "vk_loader.hpp"
#include "../gfx/quality_map.hpp"
#include "../overlay/session.hpp"
#include "../platform/input_map.hpp"
#include "vk_compositor.hpp"
#include "vk_offscreen.hpp"
#include "vk_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ngb::pgraph {

bool FrameDumpBackend::submit(const present::Image& f) {
    const std::uint64_t k = frames++;
    ++inspected;
    bool any = false;
    for (std::size_t i = 4; i + 3 < f.rgba.size() && !any; i += 4)
        any = std::memcmp(&f.rgba[i], &f.rgba[0], 3) != 0;
    if (!any && !f.rgba.empty()) any = f.rgba[0] | f.rgba[1] | f.rgba[2];
    if (any) ++non_empty;
    if (k % every_ != 0) return true;
    char name[64];
    std::snprintf(name, sizeof name, "/frame_%06llu.png", static_cast<unsigned long long>(k));
    if (overlay::write_file(dir_ + name, overlay::encode_png(f))) ++written;
    else ++write_failures;
    return true;
}

struct HostFrames::Impl final : PgraphTap::Consumer {
    VkNvRenderer vk;
    std::unique_ptr<FrameDumpBackend> backend;
    std::unique_ptr<gfx::Kelvin> kelvin;
    std::unique_ptr<PgraphTap> tap;
    bool finished = false;
    mutable std::mutex mu;  // guards the counters read by summary() from another thread
    std::uint64_t present_failures = 0;

    std::function<bool()> draw_from;   // Options::draw_from; cleared once it returned true
    void check_draw_from() {
        if (draw_from && draw_from()) {
            draw_from = nullptr;
            kelvin->set_state_only(false);
        }
    }
    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        std::lock_guard<std::mutex> g(mu);
        check_draw_from();
        kelvin->method(cls, m, p);
    }
    void batch(const Item* it, std::size_t n) override {   // one lock per batch, not per method
        std::lock_guard<std::mutex> g(mu);
        check_draw_from();
        for (std::size_t i = 0; i < n; ++i) {
            kelvin->method(it[i].cls, it[i].method, it[i].param);
            beat();   // a slow batch (GPU-bound draws) is progress, not a stall (pgraph_tap.hpp)
        }
    }
    // Readback-free flip (ADR 0025 amendment 4): the surface is copied on the GPU and submitted without a wait; only
    // the frames written as PNG (every Nth) are read back. NGB_PGRAPH_READBACK=1 restores a readback per flip.
    bool readback_all = false;
    VkCompositor compositor;
    std::unique_ptr<VkOffscreenBackend> offscreen;
    std::unique_ptr<present::Presenter> gpu_presenter;
    overlay::DrawList overlay_dl;   // the overlay session's draw list (empty without --overlay-chord)
    std::unique_ptr<overlay::Session> session;
    unsigned chord_frame = 0;
    std::uint64_t overlay_open_frames = 0, overlay_open_written = 0, overlay_opened = 0;
    bool was_open = false;
    // Runs the settings overlay for this presented frame: the chord is held for 40 frames (past the open hold) from chord_frame.
    void step_overlay() {
        overlay_dl.clear();
        if (!session) return;
        overlay::PadFrame pf;
        const std::uint64_t k = backend->frames;
        if (k >= chord_frame && k < chord_frame + 40) pf.buttons = platform::kOverlayChord;
        session->update(16, pf);
        const bool open = session->menu().is_open();
        if (open && !was_open) ++overlay_opened;
        was_open = open;
        if (open) {
            ++overlay_open_frames;
            if (backend->wants(k)) ++overlay_open_written;
        }
        session->draw(overlay_dl);
    }
    std::uint64_t present_ns = 0, flips = 0;
    // Per-flip counters for frame-time analysis (NGB_PGRAPH_FRAME_LOG=<file>, local measurement, ADR 0028): wall
    // clock (ms since the epoch, as --timeline), then cumulative render-thread busy and CPU time, GPU time, pipelines
    // and draws. Counts and timings only.
    std::FILE* frame_log = nullptr;
    gfx::PosixFileSystem cache_fs;
    void log_frame() {
        if (!frame_log) return;
        const PgraphTap::Counters c = tap->counters();
        const auto& w = vk.work();
        const gfx::KelvinStats& k = kelvin->stats();
        const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count();
        const auto ps = vk.pipeline_stats();
        std::fprintf(frame_log, "%llu %lld %llu %llu %.3f %llu %llu %llu %.3f %llu %llu %llu %.3f\n",
                     (unsigned long long)flips, now, (unsigned long long)c.busy_us, (unsigned long long)c.busy_cpu_us,
                     w.gpu_ms, (unsigned long long)vk.pipelines(), (unsigned long long)k.draws,
                     (unsigned long long)k.draws_ff_gpu, w.pipeline_ms, (unsigned long long)ps.spec_draws,
                     (unsigned long long)ps.uber_draws, (unsigned long long)ps.spec_built, ps.spec_compile_ms);
    }
    void present(const gfx::NvSurface& s) {
        const auto t0 = std::chrono::steady_clock::now();
        ++flips;
        log_frame();
        gfx::Image img;
        bool ok;
        if (readback_all) {
            ok = vk.read(s, &img);
        } else if (gpu_presenter) {
            step_overlay();
            // The Switch path on the host (ADR 0025 amendment 6): snapshot, blit into the "swapchain" image (output
            // size, linear scaling), nothing on the CPU; the frames written as PNG are read back from that image.
            GpuFrame f;
            ok = vk.snapshot(s, &f) &&
                 gpu_presenter->present_gpu([&](const present::GpuTarget& t, present::GpuTargetState* st) {
                     return compositor.record(t, &f, overlay_dl, overlay::Color{0, 0, 0, 255},
                                              VkCompositor::Filter::Linear, st);
                 });
            if (ok && backend->wants(backend->frames)) {
                present::Image shown;
                ok = offscreen->read_last(&shown);
                img.w = shown.w;
                img.h = shown.h;
                img.rgba = std::move(shown.rgba);
            }
        } else if (backend->wants(backend->frames)) {
            ok = vk.read(s, &img);
        } else {
            GpuFrame f;
            ok = vk.snapshot(s, &f);
        }
        if (!ok) ++present_failures;
        else if (!img.rgba.empty()) {
            present::Image out;
            out.w = img.w;
            out.h = img.h;
            out.rgba = std::move(img.rgba);
            backend->submit(out);
        } else {
            backend->skip();
        }
        present_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
};

std::unique_ptr<HostFrames> HostFrames::start(const Options& o, std::string* err) {
    const char* home = std::getenv("HOME");
    if (!prepare_frame_dir(o.dir, home ? home : "", err)) return nullptr;
    auto impl = std::make_unique<Impl>();
    PFN_vkGetInstanceProcAddr gipa = load_vulkan_loader();
    if (!gipa) {
        *err = "no Vulkan loader (install: brew install molten-vk vulkan-loader)";
        return nullptr;
    }
    if (!impl->vk.open(gipa)) {
        *err = impl->vk.error();
        return nullptr;
    }
    impl->backend = std::make_unique<FrameDumpBackend>(o.dir, o.every);
    impl->tap = std::make_unique<PgraphTap>(PgraphTap::Options{20, o.flip_wait_ms});
    impl->kelvin = std::make_unique<gfx::Kelvin>(impl->vk, &impl->tap->memory());
    impl->kelvin->set_log([](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); });
    impl->readback_all = std::getenv("NGB_PGRAPH_READBACK") != nullptr;
    // ADR 0028 A/B: NGB_PGRAPH_CPU_FF=1 keeps the fixed-function transform on the CPU.
    if (std::getenv("NGB_PGRAPH_CPU_FF")) impl->vk.set_gpu_ff(false);
    // ADR 0028 option 4: NGB_PGRAPH_SPEC=off|sync|async (default async) and the pipeline cache under the user's cache
    // directory (NGB_PGRAPH_CACHE_DIR overrides; NGB_PGRAPH_CACHE_DIR=off disables it).
    if (const char* m = std::getenv("NGB_PGRAPH_SPEC"))
        impl->vk.set_spec_pipelines(!std::strcmp(m, "off") ? SpecPipelines::Off
                                    : !std::strcmp(m, "sync") ? SpecPipelines::Sync : SpecPipelines::Async);
    // Production default: no pipeline is built on the render thread. NGB_PGRAPH_SYNC_UBER=1 restores the old first-use
    // compile (A/B for docs/perf/HITCHES.md).
    impl->vk.set_async_uber(!std::getenv("NGB_PGRAPH_SYNC_UBER"));
    {
        std::string dir;
        if (const char* d = std::getenv("NGB_PGRAPH_CACHE_DIR")) dir = d;
        else if (const char* x = std::getenv("XDG_CACHE_HOME")) dir = std::string(x) + "/ngb-switch/pipelines";
#ifdef __APPLE__
        else if (home) dir = std::string(home) + "/Library/Caches/ngb-switch/pipelines";
#else
        else if (home) dir = std::string(home) + "/.cache/ngb-switch/pipelines";
#endif
        if (!dir.empty() && dir != "off") {
            impl->vk.open_pipeline_cache(impl->cache_fs, dir);
            const auto ps = impl->vk.pipeline_stats();
            std::fprintf(stderr, "[pgraph] pipeline cache %s: blob %llu bytes, %llu recipes prewarming\n", dir.c_str(),
                         (unsigned long long)ps.cache_loaded_bytes, (unsigned long long)ps.recipes_loaded);
            std::string from = o.prewarm_from;
            if (from.empty())
                if (const char* f = std::getenv("NGB_PGRAPH_PREWARM_FROM")) from = f;
            if (!from.empty()) {
                const std::size_t n = impl->vk.add_prewarm_recipes(impl->cache_fs, from);
                std::fprintf(stderr, "[pgraph] --prewarm-from: %llu recipes added to the prewarm list\n", (unsigned long long)n);
            }
        }
    }
    if (const char* f = std::getenv("NGB_PGRAPH_FRAME_LOG")) {
        impl->frame_log = std::fopen(f, "w");
        if (impl->frame_log)
            std::fprintf(impl->frame_log, "# flip wall_ms busy_us busy_cpu_us gpu_ms pipelines draws draws_ff_gpu "
                                          "pipeline_ms spec_draws uber_draws spec_built spec_compile_ms\n");
    }
    if (o.draw_from) {
        impl->draw_from = o.draw_from;
        impl->kelvin->set_state_only(true);
    }
    if (o.overlay_chord_frame) {
        overlay::SessionConfig sc;
        sc.settings_path = o.dir + "/settings.toml";   // local, next to the frames (never in the repository)
        sc.surface_w = 1280;
        sc.surface_h = 720;
        impl->session = std::make_unique<overlay::Session>(sc);
        impl->chord_frame = o.overlay_chord_frame;
    }
    // F2 on the harness (local measurement): NGB_PGRAPH_SCALE=1.5 (handheld 720p) or 2.25 (docked 1080p),
    // NGB_PGRAPH_ANISO=1..16.
    {
        gfx::NvQuality q;
        // NGB_PGRAPH_PRESET=performance|balanced|quality|enhanced (+ NGB_PGRAPH_DOCKED=1): the settings preset mapped to the
        // renderer exactly as the console build does (gfx::nv_quality_for); the knobs below then override single fields.
        if (const char* pr = std::getenv("NGB_PGRAPH_PRESET")) {
            const bool docked = std::getenv("NGB_PGRAPH_DOCKED") != nullptr;
            const std::string n = pr;
            int qi = -1;
            for (int i = 0; i < 4; ++i)
                if (n == settings::to_string(static_cast<settings::QualityPreset>(i))) qi = i;
            if (qi >= 0) {
                settings::Settings st;
                settings::GraphicsProfile& gp = docked ? st.docked : st.handheld;
                settings::apply_quality_preset(gp, static_cast<settings::QualityPreset>(qi), docked, true);
                q = gfx::nv_quality_for(settings::resolve(
                    st, docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld));
            } else {
                std::fprintf(stderr, "[pgraph] unknown NGB_PGRAPH_PRESET '%s'\n", pr);
            }
        }
        if (const char* v = std::getenv("NGB_PGRAPH_LOD")) q.lod_bias = static_cast<float>(std::atof(v));
        if (const char* v = std::getenv("NGB_PGRAPH_SCALE")) q.scale = std::atof(v);
        if (const char* v = std::getenv("NGB_PGRAPH_ANISO")) q.anisotropy = std::atoi(v);
        if (const char* v = std::getenv("NGB_PGRAPH_MSAA")) q.msaa = std::atoi(v);
        // MEM-7: texture-cache cap in MiB (default: the renderer's 256, the application plan's cap).
        if (const char* v = std::getenv("NGB_PGRAPH_TEX_BUDGET_MB"))
            impl->vk.set_texture_budget(static_cast<std::uint64_t>(std::atof(v) * 1048576.0));
        impl->vk.set_quality(q);
        if (q != gfx::NvQuality())
            std::fprintf(stderr, "[pgraph] quality scale=%.3f anisotropy=%d msaa=%d lod_bias=%.1f\n", impl->vk.quality().scale,
                         impl->vk.quality().anisotropy, impl->vk.samples(), static_cast<double>(impl->vk.quality().lod_bias));
    }
    // Zero-copy presenter at the handheld output size, like the Switch (NGB_PGRAPH_NO_GPU_PRESENT=1: snapshot only).
    if (!impl->readback_all && !std::getenv("NGB_PGRAPH_NO_GPU_PRESENT") && impl->compositor.open(impl->vk.shared())) {
        impl->offscreen = std::make_unique<VkOffscreenBackend>(impl->vk.shared(), VK_FORMAT_R8G8B8A8_UNORM);
        impl->gpu_presenter = std::make_unique<present::Presenter>(*impl->offscreen);
        if (!impl->gpu_presenter->open(present::OutputMode::Handheld)) {
            std::fprintf(stderr, "[pgraph] zero-copy presenter: %s; snapshot only\n", impl->offscreen->error().c_str());
            impl->gpu_presenter.reset();
            impl->offscreen.reset();
        }
    }
    if (const char* t = std::getenv("NGB_PGRAPH_TRACE_DRAWS")) impl->kelvin->set_trace_draws(std::atoi(t));  // local triage
    Impl* raw = impl.get();
    impl->kelvin->set_present([raw](const gfx::NvSurface& s) { raw->present(s); });
    impl->tap->start(impl.get());
    dev::set_method_tap(impl->tap.get());
    std::fprintf(stderr, "[pgraph] renderer on %s, frames every %u to the frame directory\n", impl->vk.device_name().c_str(), o.every);
    return std::unique_ptr<HostFrames>(new HostFrames(std::move(impl)));
}

HostFrames::HostFrames(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

HostFrames::~HostFrames() {
    dev::set_method_tap(nullptr);
    if (impl_ && impl_->tap) impl_->tap->stop();
    if (impl_ && impl_->frame_log) std::fclose(impl_->frame_log);
}

void HostFrames::finish() {
    if (!impl_ || impl_->finished) return;
    impl_->finished = true;
    if (impl_->tap) impl_->tap->stop();
    impl_->vk.wait_pipelines();
    impl_->vk.save_pipeline_cache();
}

std::string HostFrames::summary() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    const gfx::KelvinStats& k = impl_->kelvin->stats();
    const PgraphTap::Counters c = impl_->tap->counters();
    const FrameDumpBackend& b = *impl_->backend;
    char s[512];
    std::snprintf(s, sizeof s,
                  "pgraph: frames=%llu written=%llu non_empty=%llu/%llu draws=%llu triangles=%llu clears=%llu "
                  "unimplemented=%llu distinct_unimplemented=%zu unsupported_features=%llu texture_failures=%llu "
                  "vertex_fetch_failures=%llu ring_pushed=%llu dropped=%llu flip_timeouts=%llu vk_submits=%llu "
                  "pipelines=%llu textures=%llu",
                  (unsigned long long)b.frames, (unsigned long long)b.written, (unsigned long long)b.non_empty,
                  (unsigned long long)b.inspected,
                  (unsigned long long)k.draws, (unsigned long long)k.triangles, (unsigned long long)k.clears,
                  (unsigned long long)k.unimplemented, impl_->kelvin->unimplemented().size(),
                  (unsigned long long)k.unsupported_features, (unsigned long long)k.texture_failures,
                  (unsigned long long)k.vertex_fetch_failures, (unsigned long long)c.pushed,
                  (unsigned long long)c.dropped, (unsigned long long)c.flip_timeouts,
                  (unsigned long long)impl_->vk.submits(), (unsigned long long)impl_->vk.pipelines(),
                  (unsigned long long)impl_->vk.textures());
    // The most executed methods without a handler (class << 16 | method, count): local triage of what to add next.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> top;
    for (const auto& u : impl_->kelvin->unimplemented()) top.emplace_back(u.second, u.first);
    std::sort(top.rbegin(), top.rend());
    std::string out = s;
    char t[640];
    std::snprintf(t, sizeof t, "\npgraph: render_thread_ms transform=%.1f state=%.1f renderer=%.1f vertices=%llu",
                  k.transform_ns / 1e6, k.state_ns / 1e6, k.renderer_ns / 1e6, (unsigned long long)k.vertices);
    out += t;
    // Where the producer (guest thread in sync mode, pusher thread in async) waited for the render thread.
    std::snprintf(t, sizeof t, "\npgraph: waits flip_waits=%llu flip_wait_ms=%.1f full_waits=%llu full_wait_ms=%.1f busy_ms=%.1f busy_cpu_ms=%.1f",
                  (unsigned long long)c.flip_waits, c.flip_wait_us / 1e3, (unsigned long long)c.full_waits, c.full_wait_us / 1e3,
                  c.busy_us / 1e3, c.busy_cpu_us / 1e3);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: tex_hash bytes=%llu calls=%llu dup_bytes=%llu ms=%.1f flips=%llu",
                  (unsigned long long)k.tex_hash_bytes, (unsigned long long)k.tex_hash_calls,
                  (unsigned long long)k.tex_hash_dup_bytes, k.tex_hash_ns / 1e6, (unsigned long long)k.flips);
    out += t;
    std::snprintf(t, sizeof t,
                  "\npgraph: render_thread busy_ms=%.1f cpu_ms=%.1f batches=%llu present_ms=%.1f flips=%llu full_waits=%llu "
                  "full_wait_ms=%.1f%s",
                  c.busy_us / 1e3, c.busy_cpu_us / 1e3, (unsigned long long)c.batches, impl_->present_ns / 1e6,
                  (unsigned long long)impl_->flips, (unsigned long long)c.full_waits, c.full_wait_us / 1e3,
                  impl_->readback_all ? " readback=every-flip" : impl_->gpu_presenter ? " present=zero-copy" : " present=snapshot");
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: tap batch_max_ms=%.1f slow_batches=%llu first_drop_batch=%llu",
                  c.batch_max_us / 1e3, (unsigned long long)c.slow_batches, (unsigned long long)c.first_drop_batch);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: overlay chord_frame=%u opened=%llu open_frames=%llu open_written=%llu",
                  impl_->chord_frame, (unsigned long long)impl_->overlay_opened,
                  (unsigned long long)impl_->overlay_open_frames, (unsigned long long)impl_->overlay_open_written);
    out += t;
    std::snprintf(t, sizeof t,
                  "\npgraph: draw_kinds vp=%llu ff=%llu ff_lit=%llu fog=%llu fog_final=%llu fogged_out=%llu bad_attr=%llu "
                  "fog_mode=%llu/%llu/%llu/%llu/%llu/%llu/%llu fog_gen=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu",
                  (unsigned long long)k.draws_vp, (unsigned long long)k.draws_ff, (unsigned long long)k.draws_ff_lit,
                  (unsigned long long)k.draws_fog, (unsigned long long)k.draws_fog_final,
                  (unsigned long long)k.draws_fogged_out, (unsigned long long)k.draws_bad_attr,
                  (unsigned long long)k.fog_mode_draws[0], (unsigned long long)k.fog_mode_draws[1],
                  (unsigned long long)k.fog_mode_draws[2], (unsigned long long)k.fog_mode_draws[3],
                  (unsigned long long)k.fog_mode_draws[4], (unsigned long long)k.fog_mode_draws[5],
                  (unsigned long long)k.fog_mode_draws[6], (unsigned long long)k.fog_gen_draws[0],
                  (unsigned long long)k.fog_gen_draws[1], (unsigned long long)k.fog_gen_draws[2],
                  (unsigned long long)k.fog_gen_draws[3], (unsigned long long)k.fog_gen_draws[4],
                  (unsigned long long)k.fog_gen_draws[5], (unsigned long long)k.fog_gen_draws[6],
                  (unsigned long long)k.fog_gen_draws[7]);
    out += t;
    {
        const gfx::VpStats& vp = impl_->kelvin->vp_stats();
        std::snprintf(t, sizeof t, "\npgraph: vp vertices=%llu instructions=%llu const_writes=%llu no_final=%llu",
                      (unsigned long long)vp.vertices, (unsigned long long)vp.instructions,
                      (unsigned long long)vp.const_writes, (unsigned long long)vp.no_final);
        out += t;
    }
    std::snprintf(t, sizeof t, "\npgraph: rtt hits=%llu cpu_writes=%llu rejects=%llu gpu_samples=%llu",
                  (unsigned long long)k.rtt_hits, (unsigned long long)k.rtt_cpu_writes, (unsigned long long)k.rtt_rejects,
                  (unsigned long long)impl_->vk.rt_samples());
    out += t;
    {
        const auto& w = impl_->vk.work();
        std::snprintf(t, sizeof t,
                      "\npgraph: gpu_work passes=%llu barriers=%llu draws=%llu vertex_mb=%.1f ring_flushes=%llu "
                      "pipeline_ms=%.1f pipeline_max_ms=%.1f fence_wait_max_ms=%.1f gpu_ms=%.1f%s ff_draws=%llu "
                      "ff_state_writes=%llu ff_attr_mb=%.1f",
                      (unsigned long long)w.passes, (unsigned long long)w.barriers, (unsigned long long)w.draws,
                      w.vertex_bytes / 1048576.0, (unsigned long long)w.ring_flushes, w.pipeline_ms, w.pipeline_max_ms,
                      w.fence_wait_max_ms, w.gpu_ms, w.gpu_timed ? "" : "(untimed)", (unsigned long long)w.ff_draws,
                      (unsigned long long)w.ff_state_writes, k.ff_gpu_attr_bytes / 1048576.0);
        out += t;
        std::snprintf(t, sizeof t, "\npgraph: memory rings_mb=%.1f ring_grows=%llu targets_mb=%.1f target_peak_mb=%.1f evicted=%llu",
                      impl_->vk.ring_bytes() / 1048576.0, (unsigned long long)w.ring_grows,
                      impl_->vk.target_bytes() / 1048576.0, w.target_peak_bytes / 1048576.0,
                      (unsigned long long)w.targets_evicted);
        out += t;
        // MEM-7: texture cache bytes against its cap, evictions, BC uploads; the renderer's device memory.
        std::snprintf(t, sizeof t,
                      " tex_mb=%.1f tex_peak_mb=%.1f tex_budget_mb=%.1f tex_count=%llu tex_evicted=%llu tex_uploads=%llu "
                      "tex_bc=%llu tex_retired_mb=%.1f device_mb=%.1f device_peak_mb=%.1f staging_shrinks=%llu",
                      impl_->vk.texture_bytes() / 1048576.0, w.tex_peak_bytes / 1048576.0,
                      impl_->vk.texture_budget() / 1048576.0, (unsigned long long)impl_->vk.textures(),
                      (unsigned long long)w.textures_evicted, (unsigned long long)w.tex_uploads,
                      (unsigned long long)w.tex_bc, impl_->vk.texture_retired_bytes() / 1048576.0,
                      impl_->vk.device_bytes() / 1048576.0, w.device_peak_bytes / 1048576.0,
                      (unsigned long long)w.staging_shrinks);
        out += t;
    }
    {
        const auto ps = impl_->vk.pipeline_stats();
        std::snprintf(t, sizeof t,
                      "\npgraph: pipelines spec_requested=%llu spec_built=%llu spec_failed=%llu prewarmed=%llu "
                      "spec_draws=%llu uber_draws=%llu compile_ms=%.1f compile_max_ms=%.1f cache_hits=%llu "
                      "cache_misses=%llu%s cache_loaded=%llu cache_saved=%llu recipes_loaded=%llu recipes_skipped=%llu "
                      "ondemand_compiles=%llu prewarm_ms=%.1f prewarm_released=%llu prewarm_max_batch=%llu "
                      "fallback_frames=%llu recipes=%s",
                      (unsigned long long)ps.spec_requested, (unsigned long long)ps.spec_built,
                      (unsigned long long)ps.spec_failed, (unsigned long long)ps.prewarmed,
                      (unsigned long long)ps.spec_draws, (unsigned long long)ps.uber_draws, ps.spec_compile_ms,
                      ps.spec_compile_max_ms, (unsigned long long)ps.cache_hits, (unsigned long long)ps.cache_misses,
                      ps.feedback ? "" : "(no feedback)", (unsigned long long)ps.cache_loaded_bytes,
                      (unsigned long long)ps.cache_saved_bytes, (unsigned long long)ps.recipes_loaded,
                      (unsigned long long)ps.recipes_skipped, (unsigned long long)ps.ondemand_compiles, ps.prewarm_ms,
                      (unsigned long long)ps.prewarm_released, (unsigned long long)ps.prewarm_max_batch,
                      (unsigned long long)ps.fallback_frames, ps.recipes_status);
        out += t;
    }
    out += "\npgraph: features=";
    {
        std::vector<std::pair<std::uint64_t, std::string>> fs;
        for (const auto& f : impl_->kelvin->features()) fs.emplace_back(f.second, f.first);
        std::sort(fs.rbegin(), fs.rend());
        for (std::size_t i = 0; i < fs.size(); ++i) out += (i ? "; " : "") + fs[i].second + "*" + std::to_string(fs[i].first);
    }
    out += "\npgraph: top_unimplemented=";
    for (std::size_t i = 0; i < top.size() && i < 12; ++i) {
        char b[48];
        std::snprintf(b, sizeof b, "%s%02x:%04x*%llu", i ? "," : "", top[i].second >> 16, top[i].second & 0xFFFF,
                      (unsigned long long)top[i].first);
        out += b;
    }
    return out;
}

}  // namespace ngb::pgraph
