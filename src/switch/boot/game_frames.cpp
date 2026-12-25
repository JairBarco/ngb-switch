// SPDX-License-Identifier: GPL-3.0-or-later
#include "game_frames.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "../../devices/nv2a.hpp"
#include "../../gfx/gpu_spikes.hpp"
#include "../../gfx/image.hpp"
#include "../../gfx/kelvin.hpp"
#include "../../gfx/nv_renderer.hpp"
#include "../../gfx/pipeline_cache.hpp"
#include "../../pgraph/frame_capture.hpp"
#include "../../pgraph/gpu_backend.hpp"
#include "../../pgraph/pgraph_tap.hpp"
#include "../../pgraph/render_split.hpp"
#include "../../pgraph/stage_modules.hpp"
#include "../../platform/prof_hooks.hpp"
#if NGB_HAVE_PGRAPH_VK
#include "../../pgraph/vk_renderer.hpp"
#endif

namespace ngb::boot {

struct GameFrames::Impl final : pgraph::PgraphTap::Consumer {
    Kind kind = Kind::Off;
    std::unique_ptr<gfx::NvRenderer> renderer;
    std::unique_ptr<pgraph::RenderSplit> split;   // Options::split: Kelvin draws through it (destroyed before renderer)
    const char* split_off = "env";               // why there is no split: "env" (NGB_RENDER_SPLIT=0) or "cores"
    std::atomic<bool> split_fell_back{false};     // R-06 fall_back() stopped it: Kelvin draws inline on the CPU renderer
    std::unique_ptr<gfx::Kelvin> kelvin;
    std::unique_ptr<pgraph::PgraphTap> tap;
    bool installed = false;
    std::function<void()> on_render_thread;   // consumed on the render thread's first method()

    mutable std::mutex slot_mu;   // frame slot and counters (render thread writes, presenter reads)
    overlay::Image slot;
    bool fresh = false;
    std::uint64_t flips = 0, read_failures = 0, taken = 0;

    // No lock here: the renderer takes the shared queue lock itself, only around its queue calls (VkShared::queue_lock),
    // so decoding never waits for the presenter's vsync (R-06).
    void first_on_render_thread() {
        if (on_render_thread) { auto f = std::move(on_render_thread); on_render_thread = nullptr; f(); }
    }
    pgraph::FrameCapture capture;   // Lab "Capture next frame": idle (one relaxed load per batch) until armed
    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        first_on_render_thread();
        const Item one{m, p, cls};
        capture.before(&one, 1);
        kelvin->method(cls, m, p);
        capture.after(&one, 1, *kelvin, tap->nv2a());
        if (kind_now.load(std::memory_order_relaxed) != Kind::Cpu && renderer->fatal()) fall_back();
    }
    void batch(const Item* it, std::size_t n) override {
        first_on_render_thread();   // core pinning (Options::on_render_thread) before the first decode
        static_assert(sizeof(Item) == 3 * sizeof(std::uint32_t), "Item is three words (method_run stride)");
        capture.before(it, n);
        for (std::size_t i = 0; i < n; ++i) {
            // rc8: a run of one index or inline-array method goes to Kelvin in one call (no renderer call inside, so
            // the device check after it is the same as after each of its methods).
            if (gfx::Kelvin::may_span(it[i].cls, it[i].method)) {
                if (const std::size_t k = kelvin->method_span(&it[i].method, n - i)) {
                    i += k - 1;
                    continue;
                }
            }
            kelvin->method(it[i].cls, it[i].method, it[i].param);
            // A lost device makes every renderer call a no-op; switch before the next method so at most the rest of
            // this frame is lost (R-06).
            if (kind_now.load(std::memory_order_relaxed) != Kind::Cpu && renderer->fatal()) fall_back();
        }
        capture.after(it, n, *kelvin, tap->nv2a());
    }

    // R-06: the GPU renderer cannot continue (device lost, out of memory). Render thread only. The CPU reference
    // renderer takes over with Kelvin's decoded state; the presenter thread sees gpu_lost() and switches its backend.
    std::atomic<Kind> kind_now{Kind::Off};
    std::atomic<bool> gpu_lost{false};
    std::string lost_reason;   // written before gpu_lost is set
    void fall_back() {
        // Render split: retire every queued call (no-ops on the lost device, and the queued flips) first; Kelvin then
        // draws on the CPU renderer directly, on this thread.
        if (split) {
            split->stop();
            split_fell_back.store(true, std::memory_order_relaxed);
        }
        lost_reason = renderer_error ? renderer_error(*renderer) : std::string("fatal");
        auto cpu = std::make_unique<gfx::NvCpuRenderer>();
        kelvin->set_renderer(*cpu);
        old_renderer = std::move(renderer);   // released by stop() (the device may be torn down only after it)
        renderer = std::move(cpu);
        kind_now.store(Kind::Cpu, std::memory_order_release);
        gpu_lost.store(true, std::memory_order_release);
    }
    std::unique_ptr<gfx::NvRenderer> old_renderer;
    const char* backend_name = "vulkan";
    // `renderer` as the GPU backend: only while it is one (kind Vulkan; a GPU start put it there).
    pgraph::GpuBackend* gpu_backend() const { return static_cast<pgraph::GpuBackend*>(renderer.get()); }
    std::function<std::string(const gfx::NvRenderer&)> renderer_error;
    // Vulkan renderer memory after each flip (render thread writes, summary() reads): texture bytes, their peak,
    // evictions, textures kept as BC1-3, and the renderer's device memory peak (MEM-7).
    // What the sampler reads from the decoder, captured on the decoding thread at the flip: with the render split the
    // sample runs on the record thread, after Kelvin has moved on to the next frame.
    struct FlipSnap {
        bool cap_ref = false;   // this flip ends the captured frame (R5: write its reference image and settings)
        bool valid = false;
        gfx::KelvinStats ks;
        std::uint64_t vp_cpu_vertices = 0;
        std::string census;
    };
    std::function<void(const FlipSnap&)> sample_memory;
    std::function<void(std::uint64_t, const Options::FrameReader&)> on_flip_cb;   // Options::on_flip (self-test); render thread
    std::uint64_t flip_seq = 0;
    std::atomic<std::uint64_t> tex_bytes{0}, tex_peak{0}, tex_evicted{0}, tex_bc{0}, tex_budget{0}, device_peak{0}, tex_hits{0}, tex_uploads{0}, tex_reuploads{0}, tex_evicted_dead{0}, tex_cpu_dxt{0}, tex_bc_on{0}, shadow_pcf_shed{0};
    std::mutex census_mu;
    std::string census;   // Kelvin::unsupported_census(), copied by the render thread
    std::string gpu_passes;   // the latest GPU_PASSES table (NGB_PGRAPH_GPU_PASSES=1), under census_mu
    // rc11 R1/R3, render thread only: the last profiler scene close seen, when the table was last refreshed, its period.
    std::uint32_t scene_seen = 0;
    std::chrono::steady_clock::time_point gpu_passes_at{}, started_at = std::chrono::steady_clock::now();
    int gpu_passes_secs = 0;
    pgraph::StageModulesByClass stage_cls;
    gfx::GpuSpikes spikes;   // GPU_SPIKES: per presented frame GPU time over 33.3 / 50 ms, per scene class (render thread writes)
    double spikes_gpu_ms = 0;
    gfx::GpuSpikes::Snapshot spikes_prev{};   // the previous diag block's counts (main thread)
    std::string stage_classes = "none";   // stage_cls.format(), under census_mu
    std::atomic<std::uint64_t> st_pipes{0}, st_vs{0}, st_fs{0};
    // ADR 0041 render-thread phases (cumulative ns and counts), sampled on the render thread at each flip.
    std::atomic<std::uint64_t> ph_transform{0}, ph_state{0}, ph_tex_hash{0}, ph_renderer{0}, ph_draw{0}, ph_tex{0}, ph_pipe{0},
        ph_desc{0}, ph_fence{0}, ph_idle_waits{0}, ph_idle{0}, ph_targets{0}, ph_snap{0}, ph_submits{0}, ph_ring_flushes{0}, ph_draws{0}, ph_vertex_bytes{0}, ph_flips{0},
        ph_vp_gpu_draws{0}, ph_vp_cpu_vertices{0}, ph_gpu_us{0}, ph_upload{0}, ph_upload_bytes{0}, ph_staging_flushes{0},
        ph_upload_deferred{0}, ph_movie_frames{0}, ph_shadow_stages{0}, ph_blended{0};
    std::atomic<std::uint64_t> pc_recipes{0}, pc_skipped{0}, pc_prewarmed{0}, pc_ondemand{0}, pc_built{0}, pc_spec{0}, pc_uber{0}, pc_fallback{0}, pc_prewarm_us{0}, pc_queue{0}, pc_uber_built{0}, pc_skipdraw{0}, pc_sync{0}, pc_saves{0}, pc_compile_us{0}, pc_compile_max_us{0}, pc_sync_us{0}, pc_sync_max_us{0}, pc_wait{0}, pc_wait_us{0}, pc_wait_max_us{0}, pc_wait_timeouts{0}, pc_urgent{0}, pc_urgent_us{0}, pc_prewarm_left{0}, pc_prewarm_other{0}, pc_cache_loaded{0}, pc_cache_hits{0}, pc_cache_misses{0};
    std::atomic<const char*> pc_recipes_status{"none"};
    std::uint64_t shipped_recipes = 0;   // recipes merged from the shipped lists at start
    const char* seed_status = "none";   // rc10.1 pipeline-cache seed
    std::uint64_t cache_bytes = 0;
    std::atomic<bool> pc_valid{false};

    gfx::NvQuality quality_pending;   // under slot_mu
    bool quality_dirty = false;
    void apply_quality() {
        gfx::NvQuality q;
        {
            std::lock_guard<std::mutex> g(slot_mu);
            if (!quality_dirty) return;
            quality_dirty = false;
            q = quality_pending;
        }
        renderer->set_quality(q);
    }

    // Zero-copy path: snapshot on the GPU, no readback. `held` is the image the presenter shows (never overwritten).
    SnapshotFn snap;
    std::atomic<bool> gpu_on{false};
    GpuFrameRef gpu_slot;
    bool gpu_fresh = false;
    std::int64_t (*clock_ns)() = nullptr;
    std::uint64_t held = 0, gpu_taken = 0;

    // Once per presented frame on the thread that records (rc11 R1/R3): closes the GPU_PASSES flip, hands the flips and
    // the pipeline builds since the previous profiler scene close to that scene's class, and refreshes the table every
    // NGB_PGRAPH_GPU_PASSES_SECS (default 60, the diag block period). Without the profiler the table has one class, all.
    void scene_flip(pgraph::GpuBackend& vk) {
        const bool passes = vk.gpu_pass_profiling();
        if (passes) vk.gpu_pass_table().end_flip();
        const std::uint32_t sc = ngb::prof::g_scene_closed.load(std::memory_order_acquire);
        if (sc != scene_seen) {
            scene_seen = sc;
            const int cls = static_cast<int>(sc & 15u);
            if (passes) vk.gpu_pass_table().close_scene(cls);
            spikes.close_scene(cls);
            stage_cls.close_scene(cls, vk.stage_module_counts());
            std::string f = stage_cls.format();
            std::lock_guard<std::mutex> g(census_mu);
            stage_classes.swap(f);
        } else if (passes && !ngb::prof::g_prof_active.load(std::memory_order_relaxed)) {
            vk.gpu_pass_table().close_scene(pgraph::GpuPassTable::kAll);
        }
        if (!passes) return;
        if (!gpu_passes_secs) {
            const char* e = std::getenv("NGB_PGRAPH_GPU_PASSES_SECS");
            const int v = e ? std::atoi(e) : 0;
            gpu_passes_secs = v >= 5 && v <= 3600 ? v : 60;
            gpu_passes_at = std::chrono::steady_clock::now();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - gpu_passes_at < std::chrono::seconds(gpu_passes_secs)) return;
        gpu_passes_at = now;
        char h[200];
        std::snprintf(h, sizeof h, "v=2 %s every_s=%d up_s=%lld profiler=%d", vk.gpu_timestamp_status().c_str(),
                      gpu_passes_secs,
                      static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - started_at).count()),
                      ngb::prof::g_prof_active.load(std::memory_order_relaxed) ? 1 : 0);
        std::string r = vk.gpu_pass_table().table(h);
        std::lock_guard<std::mutex> g(census_mu);
        gpu_passes.swap(r);
    }
    // Decoding thread, from Kelvin's flip: present now, or (render split) queue the present behind the frame's draws.
    void on_flip(const gfx::NvSurface& s) {
        FlipSnap fs;
        fs.cap_ref = capture.recording();
        if (sample_memory && kelvin) {
            fs.valid = true;
            fs.ks = kelvin->stats();
            fs.vp_cpu_vertices = kelvin->vp_stats().vertices;
            fs.census = kelvin->unsupported_census();
        }
        if (split && split->poll()) split->flip([this, s, fs = std::move(fs)] { present(s, fs); });
        else present(s, fs);
    }
    // Render thread (record thread with the split): the frame's snapshot or readback, on the real renderer.
    void present(const gfx::NvSurface& s, const FlipSnap& counters) {
        if (on_flip_cb) {   // self-test only: the frame reader is built here, nothing reads until a checkpoint asks
            const Options::FrameReader rd = [this, &s](std::vector<std::uint8_t>* rgba, int* w, int* h) {
                gfx::Image img;
                if (!renderer->read(s, &img) || img.w <= 0 || img.h <= 0) return false;
                *rgba = std::move(img.rgba);
                *w = img.w;
                *h = img.h;
                return true;
            };
            on_flip_cb(++flip_seq, rd);
        }
        struct AtEnd {
            Impl* i;
            const FlipSnap& counters;
            ~AtEnd() {
                i->apply_quality();   // after this frame's snapshot or readback: the next frame uses it
                if (i->sample_memory) i->sample_memory(counters);
            }
        } at_end{this, counters};
        if (counters.cap_ref) write_capture_ref(s, counters);
        if (gpu_on.load(std::memory_order_acquire) && snap && kind_now.load(std::memory_order_relaxed) == Kind::Vulkan) {
            std::uint64_t avoid;
            {
                std::lock_guard<std::mutex> g(slot_mu);
                avoid = held;
                // The snapshot may go into any present image but the held one, including the fresh one not taken yet.
                // Withdraw that first, so the presenter cannot take an image while the renderer rewrites (or, on a
                // size change, destroys) it; until the new snapshot is published it re-shows the held one.
                gpu_fresh = false;
            }
            GpuFrameRef f;
            const bool ok = snap(s, avoid, &f);
            std::lock_guard<std::mutex> g(slot_mu);
            if (!ok) {
                ++read_failures;
                return;
            }
            gpu_slot = f;
            gpu_slot.ready_ns = clock_ns ? clock_ns() : 0;
            gpu_fresh = true;
            ++flips;
            return;
        }
        gfx::Image img;
        if (!renderer->read(s, &img) || img.w <= 0 || img.h <= 0) {
            std::lock_guard<std::mutex> g(slot_mu);
            ++read_failures;
            return;
        }
        for (std::size_t i = 3; i < img.rgba.size(); i += 4) img.rgba[i] = 255;  // the display layer is opaque
        std::lock_guard<std::mutex> g(slot_mu);
        slot.w = img.w;
        slot.h = img.h;
        slot.rgba.swap(img.rgba);
        fresh = true;
        ++flips;
    }

    // R5: the captured frame's surface (<path>.ref.png) and a settings/clock record (<path>.settings.txt), next to the
    // capture. Render thread, once per armed capture (the capture's own write already hitches this frame).
    std::mutex cap_mu;   // cap_path, cap_meta, cap_context
    std::string cap_path, cap_meta;
    std::function<std::string()> cap_context;
    void write_capture_ref(const gfx::NvSurface& s, const FlipSnap& fs) {
        std::string path, meta;
        std::function<std::string()> ctx;
        {
            std::lock_guard<std::mutex> g(cap_mu);
            path = cap_path;
            meta = cap_meta;
            ctx = cap_context;
        }
        if (path.empty()) return;
        gfx::Image img;
        const bool got = renderer->read(s, &img) && img.w > 0 && img.h > 0;
        if (got) gfx::write_file_bytes(path + ".ref.png", gfx::encode_png(img));
        gfx::NvQuality q;
        {
            std::lock_guard<std::mutex> g(slot_mu);
            q = quality_pending;
        }
        char wall[32] = "?";
        const std::time_t t = std::time(nullptr);
        std::tm tmv{};
        if (localtime_r(&t, &tmv)) std::strftime(wall, sizeof wall, "%Y-%m-%d %H:%M:%S", &tmv);
        char b[512];
        std::snprintf(b, sizeof b,
                      "capture=%s\nmeta=%s\nwall=%s\nsteady_ms=%.1f\nrenderer=%s present=%s\n"
                      "quality scale=%.3f msaa=%d anisotropy=%d lod_bias=%.2f shadow_maps=%d shadow_pcf=%d\n"
                      "surface offset=0x%x guest=%dx%d ref=%s %dx%d\nflips=%llu\n",
                      path.c_str(), meta.c_str(), wall, clock_ns ? static_cast<double>(clock_ns()) / 1e6 : 0.0,
                      GameFrames::kind_name(kind_now.load(std::memory_order_relaxed)), gpu_on.load(std::memory_order_relaxed) ? "gpu" : "readback",
                      q.scale, q.msaa, q.anisotropy, q.lod_bias, q.shadow_maps ? 1 : 0, q.shadow_pcf ? 1 : 0, s.color_offset, s.w,
                      s.h, got ? "png" : "none", img.w, img.h, static_cast<unsigned long long>(flips));
        std::string rec = b;
        if (fs.valid) {
            std::snprintf(b, sizeof b, "kelvin flips=%llu draws=%llu vertices=%llu\n", static_cast<unsigned long long>(fs.ks.flips),
                          static_cast<unsigned long long>(fs.ks.draws), static_cast<unsigned long long>(fs.ks.vertices));
            rec += b;
        }
        if (ctx) rec += ctx();
        gfx::write_file_bytes(path + ".settings.txt", std::vector<std::uint8_t>(rec.begin(), rec.end()));
    }

    void start(const Options& o) {
        kind_now.store(kind, std::memory_order_release);
        on_render_thread = o.on_render_thread;
        on_flip_cb = o.on_flip;
        tap = std::make_unique<pgraph::PgraphTap>(pgraph::PgraphTap::Options{o.ring_log2, o.flip_wait_ms});
        split_off = o.split_off ? o.split_off : "env";
        if (o.split) {
            pgraph::RenderSplit::Options so;
            so.on_record_thread = o.on_record_thread;
            split = std::make_unique<pgraph::RenderSplit>(*renderer, so);
        }
        kelvin = std::make_unique<gfx::Kelvin>(split ? static_cast<gfx::NvRenderer&>(*split) : *renderer, &tap->memory());
        if (o.log) kelvin->set_log(o.log);
        kelvin->set_present([this](const gfx::NvSurface& s) { on_flip(s); });
        if (split) split->start();
        tap->start(this);
    }
};

GameFrames::GameFrames() : impl_(new Impl) {}
GameFrames::~GameFrames() { stop(); }

std::mutex& GameFrames::queue_lock() {
    static std::mutex m;
    return m;
}

// Renderer marker, in the translation unit that holds (or lacks) the Vulkan renderer, so it says what really runs:
// switch-build, `ngb package` and `--verify` read it from the NRO. A --vulkan build must never carry the cpu one.
#if NGB_HAVE_PGRAPH_VK
extern "C" const char ngb_renderer_marker[] __attribute__((used)) = "NGB-RENDERER:vulkan";
#else
extern "C" const char ngb_renderer_marker[] __attribute__((used)) = "NGB-RENDERER:cpu";
#endif

bool GameFrames::vulkan_built() {
    // A volatile read: the compiler cannot fold the constant, so the marker stays in the NRO.
    const volatile char* m = ngb_renderer_marker;
    return m[13] == 'v';
}

bool GameFrames::start_cpu(const Options& o) {
    if (impl_->kind != Kind::Off) return false;
    impl_->renderer = std::make_unique<gfx::NvCpuRenderer>();
    impl_->kind = Kind::Cpu;
    impl_->start(o);
    return true;
}

// The backend-independent part of a GPU start: budgets, the per-flip sampler, the zero-copy snapshot, the threads.
// `gpu` is open, with its pipeline cache and recipes loaded.
void GameFrames::attach_gpu(std::unique_ptr<pgraph::GpuBackend> gpu, const Options& o) {
    impl_->clock_ns = o.clock_ns;
    if (o.target_budget) gpu->set_target_budget(o.target_budget);   // memory budget plan (ADR 0030 item n)
    if (o.texture_budget) gpu->set_texture_budget(o.texture_budget);   // MEM-7
    impl_->renderer = std::move(gpu);
    {
        pgraph::GpuBackend* raw = impl_->gpu_backend();
        Impl* im = impl_.get();
        auto cb = o.memory_sample;
        auto cb_blocks = o.memory_blocks_sample;
        im->sample_memory = [raw, im, cb, cb_blocks](const Impl::FlipSnap& fs) {
            if (im->kind_now.load(std::memory_order_relaxed) != Kind::Vulkan) return;   // after an R-06 fallback
            const auto& w = raw->work();
            im->tex_bytes.store(raw->texture_bytes(), std::memory_order_relaxed);
            im->tex_peak.store(w.tex_peak_bytes, std::memory_order_relaxed);
            im->tex_evicted.store(w.textures_evicted, std::memory_order_relaxed);
            im->tex_bc.store(w.tex_bc, std::memory_order_relaxed);
            im->tex_budget.store(raw->texture_budget(), std::memory_order_relaxed);
            im->device_peak.store(w.device_peak_bytes, std::memory_order_relaxed);
            im->tex_hits.store(w.tex_hits, std::memory_order_relaxed);
            im->shadow_pcf_shed.store(w.shadow_pcf_shed_frames, std::memory_order_relaxed);
            {   // ADR 0041 phases
                auto st = [](std::atomic<std::uint64_t>& a, std::uint64_t v) { a.store(v, std::memory_order_relaxed); };
                if (fs.valid) {
                    const gfx::KelvinStats& ks = fs.ks;
                    st(im->ph_transform, ks.transform_ns);
                    st(im->ph_state, ks.state_ns);
                    st(im->ph_tex_hash, ks.tex_hash_ns);
                    st(im->ph_renderer, ks.renderer_ns);
                    st(im->ph_flips, ks.flips);
                    st(im->ph_vp_gpu_draws, ks.draws_vp_gpu);
                    st(im->ph_movie_frames, ks.movie_frames);
                    st(im->ph_vp_cpu_vertices, fs.vp_cpu_vertices);
                    st(im->ph_shadow_stages, ks.shadow_stages);
                }
                st(im->ph_draw, w.ns_draw);
                st(im->ph_tex, w.ns_tex);
                st(im->ph_pipe, w.ns_pipe);
                st(im->ph_desc, w.ns_desc);
                st(im->ph_fence, w.ns_fence);
                st(im->ph_idle_waits, w.idle_waits);
                st(im->ph_idle, w.ns_idle);
                st(im->ph_targets, w.targets_created);
                st(im->ph_snap, w.ns_snap);
                st(im->ph_submits, w.submits);
                st(im->ph_ring_flushes, w.ring_flushes);
                st(im->ph_upload, w.ns_upload);
                st(im->ph_upload_bytes, w.upload_bytes);
                st(im->ph_staging_flushes, w.staging_flushes);
                st(im->ph_upload_deferred, w.uploads_deferred);
                st(im->ph_draws, w.draws);
                st(im->ph_blended, w.blended_draws);
                st(im->ph_vertex_bytes, w.vertex_bytes);
                st(im->ph_gpu_us, static_cast<std::uint64_t>(w.gpu_ms * 1000.0));
            }
            im->tex_uploads.store(w.tex_uploads, std::memory_order_relaxed);
            im->tex_reuploads.store(w.tex_reuploads, std::memory_order_relaxed);
            im->tex_evicted_dead.store(w.tex_evicted_dead, std::memory_order_relaxed);
            im->tex_bc_on.store(raw->texture_bc() ? 1 : 0, std::memory_order_relaxed);
            if (fs.valid) {
                im->tex_cpu_dxt.store(fs.ks.tex_cpu_dxt, std::memory_order_relaxed);
                std::string c = fs.census;
                std::lock_guard<std::mutex> g(im->census_mu);
                im->census.swap(c);
            }
            if (w.gpu_timed) {   // GPU_SPIKES: this frame's GPU time = what the completed submits added since the last flip
                im->spikes.flip(w.gpu_ms - im->spikes_gpu_ms, ngb::prof::g_prof_active.load(std::memory_order_relaxed));
                im->spikes_gpu_ms = w.gpu_ms;
            }
            im->scene_flip(*raw);
            const auto ps = raw->pipeline_stats_published();
            im->pc_recipes.store(ps.recipes_loaded, std::memory_order_relaxed);
            im->pc_skipped.store(ps.recipes_skipped, std::memory_order_relaxed);
            im->pc_prewarmed.store(ps.prewarmed, std::memory_order_relaxed);
            im->pc_ondemand.store(ps.ondemand_compiles, std::memory_order_relaxed);
            im->pc_built.store(ps.spec_built, std::memory_order_relaxed);
            im->pc_spec.store(ps.spec_draws, std::memory_order_relaxed);
            im->pc_uber.store(ps.uber_draws, std::memory_order_relaxed);
            im->pc_fallback.store(ps.fallback_frames, std::memory_order_relaxed);
            im->pc_prewarm_us.store(static_cast<std::uint64_t>(ps.prewarm_ms * 1000.0), std::memory_order_relaxed);
            im->pc_uber_built.store(ps.uber_built, std::memory_order_relaxed);
            im->pc_skipdraw.store(ps.skipped_draws, std::memory_order_relaxed);
            im->pc_sync.store(ps.sync_compiles, std::memory_order_relaxed);
            im->pc_saves.store(ps.saves, std::memory_order_relaxed);
            im->pc_compile_us.store(static_cast<std::uint64_t>((ps.spec_compile_ms + ps.uber_compile_ms) * 1000.0), std::memory_order_relaxed);
            im->pc_compile_max_us.store(static_cast<std::uint64_t>(ps.spec_compile_max_ms * 1000.0), std::memory_order_relaxed);
            im->pc_sync_us.store(static_cast<std::uint64_t>(ps.sync_compile_ms * 1000.0), std::memory_order_relaxed);
            im->pc_sync_max_us.store(static_cast<std::uint64_t>(ps.sync_compile_max_ms * 1000.0), std::memory_order_relaxed);
            im->pc_wait.store(ps.draw_waits, std::memory_order_relaxed);
            im->pc_wait_us.store(static_cast<std::uint64_t>(ps.draw_wait_ms * 1000.0), std::memory_order_relaxed);
            im->pc_wait_max_us.store(static_cast<std::uint64_t>(ps.draw_wait_max_ms * 1000.0), std::memory_order_relaxed);
            im->pc_wait_timeouts.store(ps.draw_wait_timeouts, std::memory_order_relaxed);
            im->pc_urgent.store(ps.urgent_built, std::memory_order_relaxed);
            im->pc_urgent_us.store(static_cast<std::uint64_t>(ps.urgent_ms * 1000.0), std::memory_order_relaxed);
            im->pc_prewarm_left.store(ps.prewarm_left, std::memory_order_relaxed);
            im->pc_prewarm_other.store(ps.prewarm_other_ready, std::memory_order_relaxed);
            im->pc_cache_loaded.store(ps.cache_loaded_bytes, std::memory_order_relaxed);
            im->pc_cache_hits.store(ps.cache_hits, std::memory_order_relaxed);
            im->pc_cache_misses.store(ps.cache_misses, std::memory_order_relaxed);
            im->pc_recipes_status.store(ps.recipes_status, std::memory_order_relaxed);   // a string literal
            const pgraph::StageModuleCounts sm = raw->stage_module_counts();
            im->st_pipes.store(sm.pipelines, std::memory_order_relaxed);
            im->st_vs.store(sm.vs, std::memory_order_relaxed);
            im->st_fs.store(sm.fs, std::memory_order_relaxed);
            const std::uint64_t done = ps.spec_built + ps.spec_failed;
            im->pc_queue.store(ps.spec_requested > done ? ps.spec_requested - done : 0, std::memory_order_relaxed);
            im->pc_valid.store(true, std::memory_order_relaxed);
            if (cb) cb(raw->ring_bytes(), raw->target_bytes(), raw->texture_bytes());
            if (cb_blocks) {
                const pgraph::GpuMemoryBlocks b = raw->memory_blocks();
                if (b.valid) cb_blocks(b.cmd, b.data);
            }
        };
    }
    impl_->renderer_error = [](const gfx::NvRenderer& r) {
        return static_cast<const pgraph::GpuBackend&>(r).error();
    };
    if (impl_->gpu_backend()->snapshots()) {
        pgraph::GpuBackend* raw = impl_->gpu_backend();
        set_snapshot_fn([raw](const gfx::NvSurface& s, std::uint64_t avoid, GpuFrameRef* out) {
            pgraph::GpuFrameHandle f;
            if (!raw->snapshot_frame(s, &f, avoid)) return false;
            out->kind = f.kind;
            out->aux[0] = f.aux[0];
            out->aux[1] = f.aux[1];
            out->image = f.image;
            out->view = f.view;
            out->format = f.format;
            out->layout = f.layout;
            out->w = f.w;
            out->h = f.h;
            out->seq = f.seq;
            out->has_alpha = f.has_alpha;
            return true;
        });
    }
    impl_->kind = Kind::Vulkan;
    impl_->start(o);
}

bool GameFrames::start_gpu(std::unique_ptr<pgraph::GpuBackend> gpu, const Options& o, std::string* err) {
    if (impl_->kind != Kind::Off || !gpu) {
        if (err) *err = gpu ? "already started" : "no backend";
        return false;
    }
    impl_->backend_name = pgraph::gpu_backend_name(gpu->kind());
    attach_gpu(std::move(gpu), o);
    return true;
}

const char* GameFrames::gpu_backend_name() const {
    return kind() == Kind::Vulkan ? impl_->backend_name : "none";
}

bool GameFrames::start_vulkan(const pgraph::VkShared* dev, const Options& o, std::string* err) {
#if NGB_HAVE_PGRAPH_VK
    if (impl_->kind != Kind::Off) {
        if (err) *err = "already started";
        return false;
    }
    if (!dev) {
        if (err) *err = "no shared Vulkan device";
        return false;
    }
    auto vk = std::make_unique<pgraph::VkNvRenderer>();
    pgraph::VkShared d = *dev;
    if (!d.queue_lock) d.queue_lock = &queue_lock();   // the renderer locks it around its own queue calls only
    if (!vk->open_shared(d)) {
        if (err) *err = vk->error();
        vk.reset();   // its close() waits for the device under the same lock
        return false;
    }
    {   // Specialised combiner pipelines and their cache on the SD card (ADR 0028): runtime files, never shipped.
        static gfx::PosixFileSystem cache_fs;   // stateless; outlives the renderer
        vk->set_async_uber(true);   // no pipeline is ever built on the render thread (docs/perf/HITCHES.md)
        if (o.initial_quality) vk->set_quality(*o.initial_quality);   // before the recipes: prewarm at the real MSAA
        vk->set_pipeline_seeds(o.pipeline_seeds);
        vk->set_prewarm_also_samples({1, 2});   // the presets' MSAA counts (settings.cpp kBundles: Off and 2x; 4x is experimental)
        vk->open_pipeline_cache(cache_fs, gfx::join_path(gfx::kSdCacheRoot, "pipelines"));
        impl_->seed_status = vk->pipeline_seed_status();
        impl_->cache_bytes = vk->pipeline_stats().cache_loaded_bytes;
        for (const std::string& p : o.shipped_recipes) impl_->shipped_recipes += vk->add_prewarm_recipes(cache_fs, p);
    }
    attach_gpu(std::move(vk), o);
    return true;
#else
    (void)dev;
    (void)o;
    if (err) *err = "built without the Vulkan renderer (NGB_VULKAN=1 and compiled shaders, NGB_SPV_DIR)";
    return false;
#endif
}

void GameFrames::install() {
    if (impl_->tap && !impl_->installed) {
        dev::set_method_tap(impl_->tap.get());
        impl_->installed = true;
    }
}

void GameFrames::stop() {
    if (!impl_) return;
    if (impl_->installed) {
        dev::set_method_tap(nullptr);
        impl_->installed = false;
    }
    if (impl_->tap) impl_->tap->stop();
    if (impl_->split) impl_->split->stop();   // drains: the queued draws and flips run before the renderer goes
    // The render thread is gone: release the renderer's GPU objects now, before the presenter destroys a shared device.
    // The tap stays (a guest thread may still call it; a stopped tap ignores methods).
    impl_->kelvin.reset();
    impl_->split.reset();
    impl_->renderer.reset();
    impl_->old_renderer.reset();   // VkNvRenderer::close() takes the queue lock around its vkDeviceWaitIdle
}

bool GameFrames::take_gpu(GpuFrameRef* out) {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    if (!impl_->gpu_fresh) return false;
    *out = impl_->gpu_slot;
    impl_->held = out->image;   // the previously held image is free for the renderer again
    impl_->gpu_fresh = false;
    ++impl_->taken;
    ++impl_->gpu_taken;
    return true;
}

bool GameFrames::gpu_fresh() const {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    return impl_->gpu_fresh;
}

bool GameFrames::gpu_present() const { return impl_->gpu_on.load(std::memory_order_acquire); }

void GameFrames::set_gpu_present(bool on) {
    impl_->gpu_on.store(on && impl_->snap != nullptr, std::memory_order_release);
    if (!on) {
        std::lock_guard<std::mutex> g(impl_->slot_mu);
        impl_->gpu_fresh = false;
        impl_->held = 0;
    }
}

void GameFrames::set_snapshot_fn(SnapshotFn f) {
    impl_->snap = std::move(f);
    impl_->gpu_on.store(impl_->snap != nullptr, std::memory_order_release);
}

bool GameFrames::take(overlay::Image& out) {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    if (!impl_->fresh) return false;
    out.w = impl_->slot.w;
    out.h = impl_->slot.h;
    out.rgba = impl_->slot.rgba;   // copy: the render thread keeps its buffer for the next swap
    impl_->fresh = false;
    ++impl_->taken;
    return true;
}

const char* GameFrames::pipeline_seed_status() const { return impl_->seed_status; }
std::uint64_t GameFrames::pipeline_cache_bytes() const { return impl_->cache_bytes; }

void GameFrames::set_quality(const gfx::NvQuality& q) {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    impl_->quality_pending = q;
    impl_->quality_dirty = true;
}

GameFrames::QualityNow GameFrames::quality_requested() const {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    return {impl_->quality_pending.scale, impl_->quality_pending.msaa};
}

GameFrames::Kind GameFrames::kind() const { return impl_->kind_now.load(std::memory_order_acquire); }

bool GameFrames::gpu_lost() const { return impl_->gpu_lost.load(std::memory_order_acquire); }

std::string GameFrames::lost_reason() const { return gpu_lost() ? impl_->lost_reason : std::string(); }

void GameFrames::release_lost_gpu() {
    // Only after the render thread switched (gpu_lost): it never touches old_renderer again.
    if (gpu_lost()) impl_->old_renderer.reset();
}

bool GameFrames::start_custom(std::unique_ptr<gfx::NvRenderer> r, Kind k, const Options& o) {
    if (impl_->kind != Kind::Off || !r) return false;
    impl_->renderer = std::move(r);
    impl_->kind = k;
    impl_->start(o);
    return true;
}

const char* GameFrames::kind_name(Kind k) {
    switch (k) {
        case Kind::Off: return "off";
        case Kind::Cpu: return "cpu";
        case Kind::Vulkan: return "vulkan";
    }
    return "?";
}

std::uint64_t GameFrames::flips() const {
    std::lock_guard<std::mutex> g(impl_->slot_mu);
    return impl_->flips;
}

GameFrames::TexCounters GameFrames::tex_counters() const {
    auto ld = [](const std::atomic<std::uint64_t>& v) { return v.load(std::memory_order_relaxed); };
    TexCounters t;
    t.valid = impl_->sample_memory != nullptr && kind() == Kind::Vulkan;
    t.bytes = ld(impl_->tex_bytes);
    t.peak = ld(impl_->tex_peak);
    t.budget = ld(impl_->tex_budget);
    t.evicted = ld(impl_->tex_evicted);
    t.hits = ld(impl_->tex_hits);
    t.misses = ld(impl_->tex_uploads);
    t.reuploads = ld(impl_->tex_reuploads);
    t.evicted_dead = ld(impl_->tex_evicted_dead);
    t.cpu_dxt = ld(impl_->tex_cpu_dxt);
    t.bc_on = ld(impl_->tex_bc_on) != 0;
    t.shadow_pcf_shed = ld(impl_->shadow_pcf_shed);
    {
        std::lock_guard<std::mutex> g(impl_->census_mu);
        t.unsupported = impl_->census;
    }
    t.device_peak = ld(impl_->device_peak);
    return t;
}

GameFrames::PipeCounters GameFrames::pipe_counters() const {
    auto ld = [](const std::atomic<std::uint64_t>& v) { return v.load(std::memory_order_relaxed); };
    PipeCounters c;
    c.valid = impl_->pc_valid.load(std::memory_order_relaxed) && kind() == Kind::Vulkan;
    c.recipes_loaded = ld(impl_->pc_recipes);
    c.recipes_skipped = ld(impl_->pc_skipped);
    c.prewarmed = ld(impl_->pc_prewarmed);
    c.ondemand = ld(impl_->pc_ondemand);
    c.built = ld(impl_->pc_built);
    c.spec_draws = ld(impl_->pc_spec);
    c.uber_draws = ld(impl_->pc_uber);
    c.fallback_frames = ld(impl_->pc_fallback);
    c.queued = ld(impl_->pc_queue);
    c.uber_built = ld(impl_->pc_uber_built);
    c.skipped_draws = ld(impl_->pc_skipdraw);
    c.sync_compiles = ld(impl_->pc_sync);
    c.saves = ld(impl_->pc_saves);
    c.compile_ms = static_cast<double>(ld(impl_->pc_compile_us)) / 1000.0;
    c.compile_max_ms = static_cast<double>(ld(impl_->pc_compile_max_us)) / 1000.0;
    c.sync_ms = static_cast<double>(ld(impl_->pc_sync_us)) / 1000.0;
    c.sync_max_ms = static_cast<double>(ld(impl_->pc_sync_max_us)) / 1000.0;
    c.prewarm_ms = static_cast<double>(ld(impl_->pc_prewarm_us)) / 1000.0;
    c.draw_waits = ld(impl_->pc_wait);
    c.draw_wait_ms = static_cast<double>(ld(impl_->pc_wait_us)) / 1000.0;
    c.draw_wait_max_ms = static_cast<double>(ld(impl_->pc_wait_max_us)) / 1000.0;
    c.draw_wait_timeouts = ld(impl_->pc_wait_timeouts);
    c.urgent_built = ld(impl_->pc_urgent);
    c.urgent_ms = static_cast<double>(ld(impl_->pc_urgent_us)) / 1000.0;
    c.prewarm_left = ld(impl_->pc_prewarm_left);
    c.prewarm_other_ready = ld(impl_->pc_prewarm_other) != 0;
    c.cache_loaded = ld(impl_->pc_cache_loaded);
    c.cache_hits = ld(impl_->pc_cache_hits);
    c.cache_misses = ld(impl_->pc_cache_misses);
    c.recipes_status = impl_->pc_recipes_status.load(std::memory_order_relaxed);
    c.stage_pipelines = ld(impl_->st_pipes);
    c.stage_vs = ld(impl_->st_vs);
    c.stage_fs = ld(impl_->st_fs);
    {
        std::lock_guard<std::mutex> g(impl_->census_mu);
        c.stage_classes = impl_->stage_classes;
    }
    return c;
}

namespace {
GameFrames::PrewarmPhase to_phase(const pgraph::GpuPrewarmPhase& p, std::uint64_t shipped) {
    GameFrames::PrewarmPhase o;
    o.active = p.active;
    o.finished = p.finished;
    o.skipped = p.skipped;
    o.recipes = p.recipes;
    o.recipes_resumed = p.recipes_resumed;
    o.total = p.total;
    o.done = p.done;
    o.ondemand_at_end = p.ondemand_at_end;
    o.shipped = shipped;
    o.threads = p.threads;
    o.elapsed_ms = p.elapsed_ms;
    o.eta_ms = p.eta_ms;
    o.build_ms = p.build_ms;
    return o;
}
}  // namespace

std::size_t GameFrames::begin_prewarm_phase(unsigned helpers, void (*helper_start)()) {
    if (impl_->kind == Kind::Vulkan && impl_->renderer)
        return impl_->gpu_backend()->begin_prewarm_phase(helpers, helper_start);
    return 0;
}

GameFrames::PrewarmPhase GameFrames::prewarm_phase() {
    if (impl_->kind == Kind::Vulkan && impl_->renderer)
        return to_phase(impl_->gpu_backend()->prewarm_phase(), impl_->shipped_recipes);
    return PrewarmPhase();
}

void GameFrames::end_prewarm_phase(bool skipped) {
    if (impl_->kind == Kind::Vulkan && impl_->renderer)
        impl_->gpu_backend()->end_prewarm_phase(skipped);
}

std::string GameFrames::texture_bc_status() const {
    if (impl_->kind == Kind::Vulkan && impl_->renderer)
        return impl_->gpu_backend()->bc_status();
    return "bc=0 reason=no-vulkan-renderer";
}

std::string GameFrames::gpu_spikes_lines(const char* prefix) {
    // Without the profiler only the all class has frames (flip() feeds it alone); classes without frames print nothing.
    return impl_->spikes.lines(prefix, impl_->spikes_prev);
}

std::string GameFrames::gpu_passes_report() const {
    std::lock_guard<std::mutex> g(impl_->census_mu);
    return impl_->gpu_passes;
}

std::string GameFrames::split_line() const {
    if (!impl_->split) return std::string("SPLIT on=0 mode=off reason=") + impl_->split_off;
    const pgraph::RenderSplit::Counters c = impl_->split->counters();
    const bool lost = impl_->split_fell_back.load(std::memory_order_relaxed);
    const bool on = impl_->split->running();
    // mode=inline: the split stopped itself (automatic fallback, until its retry) or the R-06 GPU-loss fallback stopped
    // it. transitions counts every change of mode (fallbacks and restarts); last_reason and inline_ms keep the history
    // once the split runs again.
    const char* reason = c.fallback != pgraph::RenderSplit::Fallback::kNone ? pgraph::RenderSplit::fallback_name(c.fallback)
                         : lost                                               ? "gpu_lost"
                                                                              : "none";
    char b[960];
    std::snprintf(b, sizeof b,
                  "SPLIT on=%d mode=%s fallback=%llu reason=%s ahead_max=%llu flips=%llu cmds=%llu depth_avg=%.1f depth_max=%llu queued_mb_max=%.1f copy_mb=%.1f "
                  "parse_full_waits=%llu parse_full_ms=%llu parse_flip_waits=%llu parse_flip_ms=%llu record_busy_ms=%llu "
                  "record_idle_ms=%llu lag_ms_avg=%.2f lag_ms_max=%.2f lag_prev_ms_max=%.2f present_ms_max=%.2f state_mb=%.1f ring_mb=%.1f ring_misses=%llu "
                  "transitions=%llu restarts=%llu last_reason=%s inline_ms=%llu bad_windows=%llu",
                  on ? 1 : 0, on ? "split" : "inline", (unsigned long long)(c.fallbacks + (lost ? 1 : 0)), reason,
                  (unsigned long long)c.ahead_max, (unsigned long long)c.flips, (unsigned long long)c.cmds,
                  c.depth_samples ? double(c.depth_sum) / double(c.depth_samples) : 0.0, (unsigned long long)c.depth_max,
                  c.bytes_max / 1048576.0, c.copy_bytes / 1048576.0, (unsigned long long)c.parse_full_waits,
                  (unsigned long long)(c.parse_full_us / 1000), (unsigned long long)c.parse_flip_waits,
                  (unsigned long long)(c.parse_flip_us / 1000), (unsigned long long)(c.record_busy_us / 1000),
                  (unsigned long long)(c.record_idle_us / 1000), c.flips ? c.lag_us_sum / 1000.0 / double(c.flips) : 0.0,
                  c.lag_us_max / 1000.0, c.lag_prev_us_max / 1000.0, c.flip_exec_us_max / 1000.0, c.state_bytes / 1048576.0,
                  c.ring_bytes / 1048576.0, (unsigned long long)c.ring_misses,
                  (unsigned long long)(c.fallbacks + c.restarts + (lost ? 1 : 0)), (unsigned long long)c.restarts,
                  lost ? "gpu_lost" : pgraph::RenderSplit::fallback_name(c.last_fallback),
                  (unsigned long long)(c.inline_us / 1000), (unsigned long long)c.bad_windows);
    return b;
}

GameFrames::RenderPhases GameFrames::render_phases() const {
    RenderPhases p;
    if (!impl_->sample_memory || kind() != Kind::Vulkan) return p;
    auto ld = [](const std::atomic<std::uint64_t>& a) { return a.load(std::memory_order_relaxed); };
    p.valid = true;
    p.transform_ns = ld(impl_->ph_transform);
    p.state_ns = ld(impl_->ph_state);
    p.tex_hash_ns = ld(impl_->ph_tex_hash);
    p.renderer_ns = ld(impl_->ph_renderer);
    p.draw_ns = ld(impl_->ph_draw);
    p.tex_ns = ld(impl_->ph_tex);
    p.pipe_ns = ld(impl_->ph_pipe);
    p.desc_ns = ld(impl_->ph_desc);
    p.fence_ns = ld(impl_->ph_fence);
    p.idle_waits = ld(impl_->ph_idle_waits);
    p.idle_ns = ld(impl_->ph_idle);
    p.targets_created = ld(impl_->ph_targets);
    if (impl_->split) {
        const pgraph::RenderSplit::Counters c = impl_->split->counters();
        p.parse_stall_us = c.parse_full_us + c.parse_flip_us;
    }
    p.snap_ns = ld(impl_->ph_snap);
    p.submits = ld(impl_->ph_submits);
    p.ring_flushes = ld(impl_->ph_ring_flushes);
    p.draws = ld(impl_->ph_draws);
    p.vertex_bytes = ld(impl_->ph_vertex_bytes);
    p.flips = ld(impl_->ph_flips);
    p.vp_gpu_draws = ld(impl_->ph_vp_gpu_draws);
    p.vp_cpu_vertices = ld(impl_->ph_vp_cpu_vertices);
    p.gpu_us = ld(impl_->ph_gpu_us);
    p.shadow_stages = ld(impl_->ph_shadow_stages);
    p.blended_draws = ld(impl_->ph_blended);
    p.movie_frames = ld(impl_->ph_movie_frames);
    p.upload_ns = ld(impl_->ph_upload);
    p.upload_bytes = ld(impl_->ph_upload_bytes);
    p.staging_flushes = ld(impl_->ph_staging_flushes);
    p.uploads_deferred = ld(impl_->ph_upload_deferred);
    if (impl_->tap) {
        const pgraph::PgraphTap::Counters c = impl_->tap->counters();
        p.busy_us = c.busy_us;
        p.flip_wait_us = c.flip_wait_us;
        p.full_wait_us = c.full_wait_us;
    }
    return p;
}

std::string GameFrames::format_render_phases(const RenderPhases& now, const RenderPhases& prev) {
    if (!now.valid || now.flips <= prev.flips) return "RENDER_PHASES none";
    const double n = static_cast<double>(now.flips - prev.flips);
    auto ms = [n](std::uint64_t a, std::uint64_t b, double unit) { return a >= b ? (a - b) / unit / n : 0.0; };
    auto per = [n](std::uint64_t a, std::uint64_t b) { return a >= b ? (a - b) / n : 0.0; };
    char b[1024];
    std::snprintf(b, sizeof b,
                  "RENDER_PHASES flips=%llu per_flip busy_ms=%.2f transform_ms=%.2f state_ms=%.2f tex_hash_ms=%.2f "
                  "renderer_ms=%.2f draw_ms=%.2f tex_ms=%.2f pipe_ms=%.2f desc_ms=%.2f fence_ms=%.2f snap_ms=%.2f "
                  "flip_wait_ms=%.2f full_wait_ms=%.2f draws=%.0f submits=%.1f ring_flushes=%.1f vertex_kb=%.0f "
                  "vp_gpu_draws=%.1f vp_cpu_verts=%.0f gpu_ms=%.2f upload_ms=%.3f upload_kb=%.0f staging_flushes=%.2f "
                  "upload_deferred=%.1f",
                  static_cast<unsigned long long>(now.flips - prev.flips), ms(now.busy_us, prev.busy_us, 1e3),
                  ms(now.transform_ns, prev.transform_ns, 1e6), ms(now.state_ns, prev.state_ns, 1e6),
                  ms(now.tex_hash_ns, prev.tex_hash_ns, 1e6), ms(now.renderer_ns, prev.renderer_ns, 1e6),
                  ms(now.draw_ns, prev.draw_ns, 1e6), ms(now.tex_ns, prev.tex_ns, 1e6), ms(now.pipe_ns, prev.pipe_ns, 1e6),
                  ms(now.desc_ns, prev.desc_ns, 1e6), ms(now.fence_ns, prev.fence_ns, 1e6), ms(now.snap_ns, prev.snap_ns, 1e6),
                  ms(now.flip_wait_us, prev.flip_wait_us, 1e3), ms(now.full_wait_us, prev.full_wait_us, 1e3),
                  per(now.draws, prev.draws), per(now.submits, prev.submits), per(now.ring_flushes, prev.ring_flushes),
                  per(now.vertex_bytes, prev.vertex_bytes) / 1024.0, per(now.vp_gpu_draws, prev.vp_gpu_draws),
                  per(now.vp_cpu_vertices, prev.vp_cpu_vertices), ms(now.gpu_us, prev.gpu_us, 1e3),
                  ms(now.upload_ns, prev.upload_ns, 1e6), per(now.upload_bytes, prev.upload_bytes) / 1024.0,
                  per(now.staging_flushes, prev.staging_flushes), per(now.uploads_deferred, prev.uploads_deferred));
    return b;
}

std::string GameFrames::summary() const {
    std::uint64_t flips = 0, rf = 0, taken = 0;
    {
        std::lock_guard<std::mutex> g(impl_->slot_mu);
        flips = impl_->flips;
        rf = impl_->read_failures;
        taken = impl_->taken;
    }
    pgraph::PgraphTap::Counters c;
    if (impl_->tap) c = impl_->tap->counters();
    char b[512];
    // flip_wait_ms / full_wait_ms: wall time the guest thread (sync pusher) or the pusher thread (async) blocked on the
    // render thread at flips and on a full ring; render_busy_ms / render_cpu_ms: the render thread inside the consumer.
    std::snprintf(b, sizeof b,
                  "renderer=%s present=%s flips=%llu taken=%llu read_failures=%llu methods=%llu dropped=%llu flip_timeouts=%llu "
                  "flip_wait_ms=%llu full_wait_ms=%llu render_busy_ms=%llu render_cpu_ms=%llu",
                  kind_name(kind()), gpu_present() ? "gpu" : "readback", static_cast<unsigned long long>(flips), static_cast<unsigned long long>(taken),
                  static_cast<unsigned long long>(rf), static_cast<unsigned long long>(c.consumed),
                  static_cast<unsigned long long>(c.dropped), static_cast<unsigned long long>(c.flip_timeouts),
                  static_cast<unsigned long long>(c.flip_wait_us / 1000), static_cast<unsigned long long>(c.full_wait_us / 1000),
                  static_cast<unsigned long long>(c.busy_us / 1000), static_cast<unsigned long long>(c.busy_cpu_us / 1000));
    std::string out = b;
    if (impl_->sample_memory) {
        auto mib = [](const std::atomic<std::uint64_t>& v) { return v.load(std::memory_order_relaxed) / 1048576.0; };
        std::snprintf(b, sizeof b, " tex_mb=%.1f tex_peak_mb=%.1f tex_budget_mb=%.1f tex_evicted=%llu tex_bc=%llu device_peak_mb=%.1f",
                      mib(impl_->tex_bytes), mib(impl_->tex_peak), mib(impl_->tex_budget),
                      static_cast<unsigned long long>(impl_->tex_evicted.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(impl_->tex_bc.load(std::memory_order_relaxed)), mib(impl_->device_peak));
        out += b;
    }
    return out;
}

pgraph::PgraphTap* GameFrames::tap() { return impl_->tap.get(); }

}  // namespace ngb::boot

namespace ngb::boot {
bool GameFrames::arm_capture(const std::string& path, const std::string& meta) {
    if (!impl_ || !impl_->kelvin || !impl_->capture.arm(path, meta)) return false;
    std::lock_guard<std::mutex> g(impl_->cap_mu);
    impl_->cap_path = path;
    impl_->cap_meta = meta;
    return true;
}
void GameFrames::set_capture_context(std::function<std::string()> f) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cap_mu);
    impl_->cap_context = std::move(f);
}
std::string GameFrames::capture_result() const { return impl_ ? impl_->capture.result() : std::string(); }
std::uint64_t GameFrames::captures_finished() const { return impl_ ? impl_->capture.finished() : 0; }
}  // namespace ngb::boot
