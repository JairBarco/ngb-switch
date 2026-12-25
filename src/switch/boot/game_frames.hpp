// SPDX-License-Identifier: GPL-3.0-or-later
// The game NRO's renderer hookup (ADR 0025 first renderer slice, ADR 0024 presenter): the NV2A puller's methods go
// through the PGRAPH tap (src/pgraph/pgraph_tap) to the Kelvin decoder (src/gfx/kelvin) on a render thread, drawn by
//   - VkNvRenderer (src/pgraph/vk_renderer) on the device VkBackend opened on NXVK, in builds with NGB_VULKAN=1 and the
//     compiled shaders (NGB_HAVE_PGRAPH_VK), or
//   - NvCpuRenderer (src/gfx/nv_renderer), the CPU reference, otherwise (framebuffer presenter, or no shaders).
// Each flip reads the presented colour surface back into a frame slot; the presenter thread takes the newest frame and
// composites the overlay over it (Presenter::present_over). Slow and simple, as ADR 0025 says: bring-up, not speed.
//
// Portable: no libnx, so the host test drives it with the synthetic Kelvin streams (tests/boot/test_game_frames.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../../overlay/raster.hpp"

namespace ngb::gfx {
class NvRenderer;
struct NvQuality;
struct NvSurface;
}
namespace ngb::pgraph {
class PgraphTap;
struct VkShared;
class GpuBackend;
}  // namespace ngb::pgraph

namespace ngb::boot {

// A flipped frame kept on the GPU (zero-copy present, ADR 0025 amendment 6): pgraph::GpuFrame with its Vulkan handles
// as integers, so this header stays free of Vulkan. The presenter blits it into the swapchain on the same queue.
struct GpuFrameRef {
    std::uint32_t kind = 0;                // pgraph::GpuFrameHandle::kind (GpuBackendKind; 0 = Vulkan)
    std::uint64_t aux[2] = {0, 0};         // GpuFrameHandle::aux (a second backend's extra handles)
    std::uint64_t image = 0, view = 0;
    std::uint32_t format = 0, layout = 0;
    int w = 0, h = 0;
    std::uint64_t seq = 0;
    bool has_alpha = false;
    std::int64_t ready_ns = 0;   // Options::clock_ns when the snapshot was published (phase lock, 0 without a clock)
};

class GameFrames {
public:
    enum class Kind : std::uint8_t { Off, Cpu, Vulkan };
    struct Options {
        unsigned ring_log2 = 20;   // PgraphTap ring: 1 Mi method records
        int flip_wait_ms = 50;     // a flip waits this long at most for the render thread
        // Self-test chain (src/platform/selftest_session.hpp, off unless NGB_SELFTEST=1): called on the thread that owns the
        // renderer after each presented flip with the flip's number (from 1) and a reader of that frame as RGBA8 (the renderer's
        // read(): the caller only reads on checkpoint flips, it costs a GPU sync). Empty: nothing is called, nothing changes.
        using FrameReader = std::function<bool(std::vector<std::uint8_t>* rgba, int* w, int* h)>;
        std::function<void(std::uint64_t flip, const FrameReader&)> on_flip;
        std::function<void()> on_render_thread;  // runs once on the render thread before its first method (core pinning)
        std::function<void(const std::string&)> log;  // Kelvin's log (unimplemented methods); local only
        // Render-target budget for the Vulkan renderer (VkNvRenderer::set_target_budget), from the memory budget plan
        // (src/platform/mem/mem_budget.hpp); 0 keeps the renderer's default (192 MiB).
        std::uint64_t target_budget = 0;
        // Texture-cache byte cap for the Vulkan renderer (VkNvRenderer::set_texture_budget, MEM-7), from the same plan;
        // 0 keeps the renderer's default (256 MiB).
        std::uint64_t texture_budget = 0;
        // Vulkan renderer, render thread, after each flip: its memory in bytes (rings of both contexts, render
        // targets, cached textures) for the memory ledger. Must be cheap and thread-safe.
        std::function<void(std::uint64_t rings, std::uint64_t targets, std::uint64_t textures)> memory_sample;
        // Same moment, only for a backend that reports its own memory blocks (GpuBackend::memory_blocks(), deko3d): command memory
        // and data blocks in bytes. Never called for Vulkan.
        std::function<void(std::uint64_t cmd, std::uint64_t data)> memory_blocks_sample;
        // The presenter's clock: stamps each published GPU frame (GpuFrameRef::ready_ns) for the phase lock.
        std::int64_t (*clock_ns)() = nullptr;
        // Render split (rc8, src/pgraph/render_split.hpp; the game sets it from NGB_RENDER_SPLIT, on unless "0"): the renderer's calls go
        // through an ordered queue to a record thread, so decoding frame N + 1 overlaps recording frame N.
        bool split = false;
        const char* split_off = nullptr;   // with split false: the SPLIT line's reason ("env" when null, or "cores")
        // rc10: shipped recipe lists merged into the prewarm (the package's cache/shader-recipes.bin, the all-in-one NSP's
        // romfs:/ngb/shader-recipes.bin). Missing files are skipped.
        std::vector<std::string> shipped_recipes;
        // rc10.1: the quality the saved settings ask for, set on the renderer before the pipeline cache opens, so the
        // first-launch prewarm builds at the MSAA the game will draw with (rc10 console: built at 1x, drawn at 2x, every
        // prewarmed pipeline missed). Without it the renderer starts at its defaults and requeues at the first change.
        // rc10.1: shipped VkPipelineCache seeds (a console's pipelines.bin; private packages only), tried on a first launch.
        std::vector<std::string> pipeline_seeds;
        const gfx::NvQuality* initial_quality = nullptr;   // read during start_vulkan only (the caller keeps it alive)
        std::function<void()> on_record_thread;   // runs once on the record thread before its first command (pinning)
    };

    GameFrames();
    ~GameFrames();
    GameFrames(const GameFrames&) = delete;
    GameFrames& operator=(const GameFrames&) = delete;

    // Starts the render thread on the CPU reference renderer.
    bool start_cpu(const Options& o);
    // Starts it on Vulkan with a device someone else owns (the presenter's VkBackend). Builds without
    // NGB_HAVE_PGRAPH_VK return false with *err saying why.
    bool start_vulkan(const pgraph::VkShared* dev, const Options& o, std::string* err);
    // A GPU backend the caller opened itself (deko3d: sw::DkNvRenderer, NGB_GFX_BACKEND=deko3d). kind() reports Vulkan
    // ("the GPU renderer") for it too; gpu_backend_name() tells them apart. Frames reach the presenter through read()
    // unless the backend implements snapshot_frame() and the presenter can take its handles (set_gpu_present).
    bool start_gpu(std::unique_ptr<pgraph::GpuBackend> gpu, const Options& o, std::string* err);
    // "vulkan" or "deko3d" while a GPU backend renders, else "none".
    const char* gpu_backend_name() const;
    static bool vulkan_built();

    // Hands the tap to the NV2A model (dev::set_method_tap). Call before the boot attaches guest RAM to the model.
    void install();
    void stop();   // uninstalls the tap, joins the render thread, releases the renderer; idempotent

    // Presenter thread: copies the newest flipped frame not taken yet into `out` (alpha forced opaque). False if none.
    // The CPU path: used by the CPU renderer, and on Vulkan while the GPU path is off (set_gpu_present(false)).
    bool take(overlay::Image& out);
    // Zero-copy path (Vulkan renderer, on by default): each flip is a GPU snapshot instead of a readback. take_gpu()
    // hands out the newest one not taken yet; it stays "held" (the renderer never overwrites it) until a newer one is
    // taken, so the presenter can show it again between flips. False if none.
    bool take_gpu(GpuFrameRef* out);
    bool gpu_fresh() const;   // a snapshot is waiting for take_gpu() (the presenter's grace window peeks; nothing is taken)
    bool gpu_present() const;
    void set_gpu_present(bool on);   // off: back to readback per flip (the presenter's GPU path failed)
    // Tests: the snapshot function used on the GPU path (start_vulkan sets VkNvRenderer::snapshot).
    using SnapshotFn = std::function<bool(const gfx::NvSurface&, std::uint64_t avoid_image, GpuFrameRef*)>;
    void set_snapshot_fn(SnapshotFn f);

    // Renderer quality from the settings (F2): applied by the render thread at the next flip, so a frame is never
    // drawn half at one scale (ADR 0002 apply class LIVE, "next frame"). Any thread.
    void set_quality(const gfx::NvQuality& q);
    // The scale and MSAA count of the last set_quality (side-effect free; GPU_SPIKES attribution).
    struct QualityNow { double scale = 0; int msaa = 1; };
    QualityNow quality_requested() const;
    // rc10.1: what the shipped pipeline-cache seed did at start (VkNvRenderer::pipeline_seed_status; "none" without Vulkan).
    const char* pipeline_seed_status() const;
    std::uint64_t pipeline_cache_bytes() const;

    Kind kind() const;   // Cpu after an R-06 fallback
    // R-06: the Vulkan renderer hit a fatal error (device lost, out of memory) and the render thread switched to the
    // CPU renderer. The presenter thread then switches its own backend (the device is unusable) and, once it no longer
    // uses the device, calls release_lost_gpu() to destroy the old renderer's objects before destroying the device.
    bool gpu_lost() const;
    std::string lost_reason() const;
    void release_lost_gpu();
    // Tests: start the render thread on a given renderer, reported as kind `k`.
    bool start_custom(std::unique_ptr<gfx::NvRenderer> r, Kind k, const Options& o);
    static const char* kind_name(Kind k);
    std::uint64_t flips() const;      // frames the render thread produced
    // Texture cache and device memory as last sampled by the render thread (diag log). misses = uploads.
    struct TexCounters {
        bool valid = false;   // false on the CPU renderer or before the first sample
        std::uint64_t bytes = 0, peak = 0, budget = 0, evicted = 0, hits = 0, misses = 0, device_peak = 0;
        std::uint64_t reuploads = 0, cpu_dxt = 0;
        std::uint64_t evicted_dead = 0;   // evictions of entries Kelvin had replaced (new texels at that address)
        bool bc_on = false;
        std::uint64_t shadow_pcf_shed = 0;   // rc11b: frames with the shadow PCF shed (NGB_PGRAPH_SHADOW_PCF_BUDGET)
        std::string unsupported;   // texture formats and shader modes we do not model, with counts (may be empty)
    };
    TexCounters tex_counters() const;
    // Specialised-pipeline and prewarm counters as last published by the render thread (once per presented frame).
    struct PipeCounters {
        bool valid = false;
        std::uint64_t recipes_loaded = 0, recipes_skipped = 0, prewarmed = 0, ondemand = 0, built = 0, spec_draws = 0,
                      uber_draws = 0, fallback_frames = 0;
        std::uint64_t queued = 0;   // compile queue depth: requested - built - failed (on-demand and prewarm)
        // Frame-blocking compile accounting (docs/perf/HITCHES.md)
        std::uint64_t uber_built = 0, skipped_draws = 0, sync_compiles = 0, saves = 0;
        double compile_ms = 0, compile_max_ms = 0, sync_ms = 0, sync_max_ms = 0;   // worker compile time; render-thread compile time
        double prewarm_ms = 0;
        std::uint64_t draw_waits = 0;      // draws that waited for their uber twin (NGB_PGRAPH_DRAW_WAIT)
        double draw_wait_ms = 0, draw_wait_max_ms = 0;
        std::uint64_t draw_wait_timeouts = 0;   // waits that hit the 400 ms cap (then skipped)
        std::uint64_t urgent_built = 0;    // rc11 P1: twins built on the urgent compile thread
        double urgent_ms = 0;
        std::uint64_t prewarm_left = 0;    // recipes not handed to the compile worker yet
        bool prewarm_other_ready = false;  // every known recipe is also queued at the presets' other MSAA count (Stable 30)
        // The SD-card cache across launches: blob bytes loaded at open (0 = cold or driver mismatch), creation-feedback
        // hits/misses, recipes.bin status at open (missing / ok / corrupt ...).
        std::uint64_t cache_loaded = 0, cache_hits = 0, cache_misses = 0;
        const char* recipes_status = "none";
        // rc11 R3: pipelines built and the distinct vertex / fragment stages among them (NVK compiles per stage), and
        // per profiler scene class "cls:pipelines/new_vs/new_fs,..." ("none" without the profiler).
        std::uint64_t stage_pipelines = 0, stage_vs = 0, stage_fs = 0;
        std::string stage_classes = "none";
    };
    PipeCounters pipe_counters() const;
    std::string summary() const;      // one line of counters for the milestone log (no guest data)
    // Frame capture (Settings > Lab "Capture next frame", src/pgraph/frame_capture.hpp): the frame after the next
    // flip goes to `path` (.ngbcap, or .ngbcap.zst). false: not started or a capture is pending. The file holds game
    // data and stays on the SD card. capture_result(): the last finished capture's line ("path=... bytes=..." or
    // "fail=..."), with captures_finished() counting them.
    // Ground truth for the replay (RC13 plan-gfx s7 R5): at the captured frame's flip the surface as this renderer drew
    // it goes to <path>.ref.png and a settings/clock record to <path>.settings.txt (renderer, quality, counters, wall and
    // steady clocks, the capture meta, and the owner's capture_context() text: clock rates, preset, dock state). Only for
    // an armed capture (Lab "Capture next frame"): nothing else changes. The files hold game data like the capture.
    bool arm_capture(const std::string& path, const std::string& meta);
    std::string capture_result() const;
    std::uint64_t captures_finished() const;
    // Extra lines for <capture>.settings.txt, asked once per capture on the render thread (keep it cheap, read-only).
    void set_capture_context(std::function<std::string()> f);
    // ADR 0041: cumulative render-thread phase times and counts (Vulkan renderer; valid false otherwise). The diag log
    // prints per-flip deltas per block (platform::format_render_phases).
    struct RenderPhases {
        bool valid = false;
        std::uint64_t busy_us = 0, flip_wait_us = 0, full_wait_us = 0;      // tap: consumer busy; producer waits
        std::uint64_t transform_ns = 0, state_ns = 0, tex_hash_ns = 0, renderer_ns = 0;   // Kelvin
        std::uint64_t draw_ns = 0, tex_ns = 0, pipe_ns = 0, desc_ns = 0, fence_ns = 0, snap_ns = 0;   // VkNvRenderer
        std::uint64_t submits = 0, ring_flushes = 0, draws = 0, vertex_bytes = 0, flips = 0;
        // GFX-12 (ADR 0028 amendment 4): transform-program draws on the GPU, vertices the CPU interpreter ran, and the
        // renderer's GPU time (timestamp queries; 0 when the device has none).
        std::uint64_t vp_gpu_draws = 0, vp_cpu_vertices = 0, gpu_us = 0;
        std::uint64_t shadow_stages = 0, blended_draws = 0;   // cumulative: shadow-map texture stages (Kelvin), blended draws (GPU_SPIKES)
        std::uint64_t movie_frames = 0;   // rc12: movie frames decoded so far (gfx::KelvinStats::movie_frames), for gfx::MovieCap
        // rc11 stall attribution: full GPU drains (count, ns), render targets created, and the guest's waits on a full
        // or two-flips-ahead render split queue (us).
        std::uint64_t idle_waits = 0, idle_ns = 0, targets_created = 0, parse_stall_us = 0;
        // rc11 P3 texture uploads: time and bytes through staging, submits forced by a full staging ring, deferrals.
        std::uint64_t upload_ns = 0, upload_bytes = 0, staging_flushes = 0, uploads_deferred = 0;
    };
    RenderPhases render_phases() const;
    // "RENDER_PHASES flips=N per_flip busy_ms=... transform_ms=... ..." over the flips between prev and now (ms per
    // flip; counts per flip). "RENDER_PHASES none" when not valid or no flip passed.
    static std::string format_render_phases(const RenderPhases& now, const RenderPhases& prev);
    // NGB_PGRAPH_GPU_PASSES=1 in ngb-env.txt: the latest GPU_PASSES table (gpu_pass_prof.hpp GpuPassTable; per scene
    // class, cumulative since boot, refreshed every NGB_PGRAPH_GPU_PASSES_SECS, default 60), '\n' separated, for
    // "GPU_PASSES ..." diag lines; empty when it is off or no refresh happened yet.
    std::string gpu_passes_report() const;
    // GPU_SPIKES lines (src/gfx/gpu_spikes.hpp), one per scene class with frames, '\n' terminated; blk_* count since the last call.
    std::string gpu_spikes_lines(const char* prefix);
    std::string texture_bc_status() const;   // Vulkan renderer: "bc=1" or "bc=0 reason=..." (MEM-7)
    // rc10 first-launch prewarm phase (VkNvRenderer::begin_prewarm_phase): main thread, after start_vulkan and before
    // install(). begin returns the recipes in the phase (0: no screen; also on the CPU renderer).
    struct PrewarmPhase {
        bool active = false, finished = false, skipped = false;
        std::uint64_t recipes = 0, recipes_resumed = 0, total = 0, done = 0, ondemand_at_end = 0, shipped = 0;
        unsigned threads = 0;
        double elapsed_ms = 0, eta_ms = 0, build_ms = 0;
    };
    std::size_t begin_prewarm_phase(unsigned helpers, void (*helper_start)());
    PrewarmPhase prewarm_phase();
    void end_prewarm_phase(bool skipped);
    // Render split counters for the diag log: "SPLIT on=1 fallback=0 flips=... depth_max=... record_busy_ms=...
    // lag_ms_avg=... lag_prev_ms_max=..." (cumulative; on=0 fallback=1 once the R-06 fallback stopped it), or "SPLIT on=0"
    // when the split is off (NGB_RENDER_SPLIT=0).
    std::string split_line() const;

    // The VkQueue is externally synchronised (Vulkan spec): when the renderer shares the presenter's device and queue,
    // both take this lock only around their vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle calls
    // (VkShared::queue_lock, VkBackend::set_queue_lock). Decoding and the presenter's acquire (vsync) wait run unlocked.
    static std::mutex& queue_lock();

    pgraph::PgraphTap* tap();   // tests: feed synthetic methods

private:
    void attach_gpu(std::unique_ptr<pgraph::GpuBackend> gpu, const Options& o);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ngb::boot
