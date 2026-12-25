// SPDX-License-Identifier: GPL-3.0-or-later
// The seam between the NV2A translator and a GPU renderer (RC12 spec 7.4). Everything above it is backend-independent:
// the PGRAPH tap, Kelvin (state and draw decoding), the render split, the combiner and vertex-program semantics, the
// pipeline recipes (gfx/pipeline_cache). A backend takes Kelvin's draws through gfx::NvRenderer and, through
// GpuBackend, what the owner of the renderer (console: boot::GameFrames; host: the harness) needs around the draws:
// the pipeline cache and prewarm, memory budgets, counters, and the presented frame kept on the GPU.
//
// Backends: VkNvRenderer (vk_renderer.hpp; NXVK on the console, MoltenVK or lavapipe on a host) is the one that ships.
// A deko3d backend (Switch-native) is opt-in (NGB_GFX_BACKEND=deko3d) and falls back to Vulkan when it is not built
// in or fails to open: choose_gpu_backend() below is the single place that decides.
//
// No Vulkan (or any graphics API) type in this header: handles cross it as integers (GpuFrameHandle).
#pragma once
#include "../gfx/cache_fs.hpp"
#include "../gfx/nv_renderer.hpp"
#include "gpu_pass_prof.hpp"
#include "stage_modules.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ngb::pgraph {

enum class GpuBackendKind : std::uint8_t { Vulkan, Deko3d };

inline const char* gpu_backend_name(GpuBackendKind k) {
    return k == GpuBackendKind::Deko3d ? "deko3d" : "vulkan";
}

// What NGB_GFX_BACKEND asks for and what the build can give. `note` says why the answer is not what was asked for
// (a string literal for the diag log; null when there is nothing to say).
struct GpuBackendChoice {
    GpuBackendKind kind = GpuBackendKind::Vulkan;
    bool requested_deko3d = false;
    const char* note = nullptr;
};
// `env`: the value of NGB_GFX_BACKEND (null or empty: the default, Vulkan). "deko3d" selects the native backend when
// `deko3d_built`; anything else, and deko3d in a build without it, is Vulkan.
inline GpuBackendChoice choose_gpu_backend(const char* env, bool deko3d_built) {
    GpuBackendChoice c;
    if (!env || !*env || std::strcmp(env, "vulkan") == 0) return c;
    if (std::strcmp(env, "deko3d") == 0) {
        c.requested_deko3d = true;
        if (deko3d_built)
            c.kind = GpuBackendKind::Deko3d;
        else
            c.note = "deko3d not built in: using vulkan";
        return c;
    }
    c.note = "unknown NGB_GFX_BACKEND: using vulkan";
    return c;
}

// A presented colour surface kept on the GPU, with the backend's handles as integers. Vulkan: image = VkImage,
// view = VkImageView, format = VkFormat, layout = VkImageLayout. Only the presenter of the same backend reads them.
// Opaque to everything in between: `kind` says whose handles these are (a GpuBackendKind value; 0 = Vulkan, so a frame that
// never sets it reads as Vulkan, as before) and `aux` holds up to two more handles a backend needs (deko3d: the DkImage
// and its memory block or fence; unused, zero, on Vulkan). A consumer of another kind than its own must not touch them.
struct GpuFrameHandle {
    std::uint32_t kind = 0;
    std::uint64_t aux[2] = {0, 0};
    std::uint64_t image = 0, view = 0;
    std::uint32_t format = 0, layout = 0;
    int w = 0, h = 0;
    std::uint64_t seq = 0;
    bool has_alpha = false;
};

struct GpuPrewarmPhase {
    bool active = false, finished = false, skipped = false;
    std::uint64_t recipes = 0;           // recipes in the phase
    std::uint64_t recipes_resumed = 0;   // recipes already prewarmed in an earlier launch (not in the phase)
    std::uint64_t total = 0, done = 0;   // pipeline builds (specialised pipelines and their uber twins)
    unsigned threads = 0;                // compile threads (the worker plus helpers)
    double elapsed_ms = 0, eta_ms = 0;   // wall clock so far; estimate for the rest
    double build_ms = 0;                 // summed compile time of the finished builds (per build: build_ms / done)
    std::uint64_t ondemand_at_end = 0;   // on-demand compiles when the phase ended (the diag shows those after it)
};

struct GpuPipelineStats {
    std::uint64_t spec_requested = 0, spec_built = 0, spec_failed = 0, prewarmed = 0;
    std::uint64_t ondemand_compiles = 0;   // specialised pipelines a draw had to request (what prewarm drives down)
    std::uint64_t recipes_skipped = 0;     // recipes dropped as corrupt or over the cap
    std::uint64_t prewarm_released = 0;    // recipes handed to the worker so far
    std::uint64_t prewarm_max_batch = 0;   // the largest batch released in one frame
    std::uint64_t fallback_frames = 0;     // presented frames with at least one draw on the uber fallback
    double prewarm_ms = 0;                 // worker compile time spent on prewarm
    bool prewarm_timed_out = false;
    std::uint64_t prewarm_requeues = 0;
    bool cache_seeded = false;
    // 1 while every known recipe has been handed to the worker at the other preset counts too (Stable 30 MSAA step)
    std::uint64_t prewarm_other_ready = 0;
    std::uint64_t recipes_known = 0;       // recipes in the list now (loaded, shipped and first drawn in this session)
    std::uint64_t prewarm_other_samples = 0;   // recipes queued at the presets' other MSAA counts (rc10.1)             // the blob came from a shipped seed (rc10.1)    // MSAA changes that queued every recipe again (rc10.1)
    const char* recipes_status = "none";   // recipes.bin: missing / ok / corrupt ...
    std::uint64_t spec_draws = 0, uber_draws = 0;   // draws on a specialised / the uber combiner pipeline
    std::uint64_t cache_hits = 0, cache_misses = 0;  // pipeline-cache hits per creation feedback (when available)
    double spec_compile_ms = 0, spec_compile_max_ms = 0;   // worker time per specialised pipeline
    std::uint64_t cache_loaded_bytes = 0, cache_saved_bytes = 0, recipes_loaded = 0;
    // Compile cost seen from the render thread (docs/perf/HITCHES.md): what a frame could have waited on.
    std::uint64_t uber_built = 0;          // uber pipelines built on the worker
    double uber_compile_ms = 0;            // worker time for them
    // Bump-env draws (pgraph_bump.glsl): twins queued by the prewarm, and draws that went through the ordinary
    // pipelines (no offset) while their twin was compiling.
    std::uint64_t bump_prewarmed = 0, bump_fallback_draws = 0;
    std::uint64_t skipped_draws = 0;       // draws dropped because their uber pipeline was still compiling
    std::uint64_t draw_waits = 0;          // draws that waited for their uber twin instead (DrawWait)
    double draw_wait_ms = 0, draw_wait_max_ms = 0;
    std::uint64_t draw_wait_timeouts = 0;  // waits that hit kDrawWaitCapMs (the draw was then skipped)
    std::uint64_t draw_wait_frame_caps = 0;   // frames whose waits used up kDrawWaitFrameCapMs (rc9)
    std::uint64_t urgent_built = 0;           // rc11 P1: twins the urgent compile thread built
    // rc11: speculative twins (prewarm / early queue) a draw asked for and that were moved to the front of the
    // demand queue; twins built on demand and their latency from the draw's request to the pipeline (ms).
    std::uint64_t uber_promoted = 0, demand_twins = 0;
    std::uint64_t spec_promoted = 0;   // prewarm-queued specialised pipelines a draw started using: built ahead of the rest
    double demand_ms = 0, demand_max_ms = 0;
    std::uint64_t twins_early = 0;            // rc11: recipes whose uber twin was queued at load (request_twins)
    double urgent_ms = 0;
    double draw_wait_frame_max_ms = 0;        // longest total wait in one frame (rc9)
    std::uint64_t prewarm_left = 0;        // recipes not handed to the worker yet (published per frame)
    std::uint64_t sync_compiles = 0;       // pipelines built ON the render thread (tests, Off/Sync modes, failed twins)
    double sync_compile_ms = 0, sync_compile_max_ms = 0;
    std::uint64_t saves = 0;               // cache writes completed (periodic and at close)
    bool feedback = false;
};

struct GpuWorkCounters {
    std::uint64_t passes = 0, barriers = 0, vertex_bytes = 0, ring_flushes = 0, draws = 0;
    std::uint64_t blended_draws = 0;   // draws with blending on (GPU_SPIKES attribution)
    std::uint64_t full_clears = 0;   // whole-surface colour clears done as vkCmdClearAttachments (rc8)
    // Ping-pong present (rc9): flips presented by swapping the target with a present image instead of copying it;
    // targets whose owed pixels were copied back (fills) or overwritten whole first (fills skipped).
    std::uint64_t present_swaps = 0, present_copies = 0, present_fills = 0, present_fills_skipped = 0;
    std::uint64_t ff_draws = 0, ff_state_writes = 0;   // GPU fixed-function draws; FF state blocks written
    std::uint64_t vp_draws = 0, vp_prog_writes = 0, vp_state_writes = 0;   // GPU vertex-program draws; blocks written
    double pipeline_ms = 0, pipeline_max_ms = 0, fence_wait_max_ms = 0;   // pipeline creation; longest fence wait
    // GPU time of the completed submits (timestamp queries at the start and end of each command buffer; local
    // measurement, ADR 0028). gpu_timed is false when the device has no graphics timestamps.
    double gpu_ms = 0;
    std::uint64_t gpu_submits = 0;
    bool gpu_timed = false;
    std::uint64_t ring_grows = 0, targets_evicted = 0, target_peak_bytes = 0;
    // Texture cache (MEM-7): peak bytes, evictions, textures uploaded as BC1-3, uploads; device memory of every allocation
    // the renderer made (rings, targets, textures) and its peak; staging rings shrunk back after a burst.
    std::uint64_t tex_peak_bytes = 0, textures_evicted = 0, tex_bc = 0, tex_uploads = 0, tex_hits = 0, tex_reuploads = 0;   // reuploads: a texture uploaded again after an eviction
    std::uint64_t tex_evicted_dead = 0;   // evictions of entries whose decoded texture Kelvin had already replaced
    // Movie frames (rc11): frames uploaded into a stream's ring, draws that found the frame already there, ring
    // images created (a slot still read by the GPU is never written; ring of 3, 4 with three command contexts).
    std::uint64_t movie_uploads = 0, movie_hits = 0, movie_images = 0;
    // Movie upscaling (v14): movie frames upscaled with FSR1 (EASU + RCAS), draws that found the upscaled frame.
    std::uint64_t movie_fsr = 0, movie_fsr_hits = 0;
    std::uint64_t device_peak_bytes = 0, staging_shrinks = 0;
    // rc11 P3 texture uploads: bytes copied through staging and the time it took (memcpy and copy commands),
    // submits forced by a full staging ring, uploads deferred by the budget, frames whose draw-sampled uploads alone
    // were over it.
    std::uint64_t upload_bytes = 0, ns_upload = 0, staging_flushes = 0, uploads_deferred = 0, upload_over_frames = 0;
    // rc11b shadow PCF budget (NGB_PGRAPH_SHADOW_PCF_BUDGET, off by default): frames drawn with one shadow compare
    // instead of the 2x2 PCF because the frame before had more shadow-map draws than the budget.
    std::uint64_t shadow_pcf_shed_frames = 0;
    // Render-thread phase times (ADR 0041, steady clock, cumulative ns; NGB_PGRAPH_PHASES=0 turns the clock reads
    // off): the whole draw path, and inside it texture lookup and upload, pipeline selection, descriptor sets;
    // fence waits in flush(); the flip's snapshot. Submits counted alongside.
    std::uint64_t ns_draw = 0, ns_tex = 0, ns_pipe = 0, ns_desc = 0, ns_fence = 0, ns_snap = 0, submits = 0;
    // rc11 P5: state commands recorded by draws (pipeline binds, descriptor-set binds, push constants, dynamic state
    // calls) and those the bound-state shadows skipped; draws whose descriptor set and samplers came from the
    // previous draw's (no set or sampler lookup).
    std::uint64_t bind_pipe = 0, bind_set = 0, bind_push = 0, bind_dyn = 0, bind_skipped = 0, desc_fast = 0, smp_fast = 0;
    // rc10.1 scene-change stalls: full GPU drains (wait_idle) and their time, render targets / depth buffers created
    // (new scene surfaces, or re-created after a resolution change). Counters only.
    std::uint64_t idle_waits = 0, ns_idle = 0, targets_created = 0;
    std::uint64_t targets_parked = 0, targets_reused = 0;   // rc11: size changes parked / taken back without a drain
};

// Device memory a backend holds in blocks of its own besides the rings, targets and textures it already reports (deko3d:
// command memory and the data blocks the draws read). `valid` false: the backend has nothing to add (Vulkan), the owner leaves its
// ledger rows alone. Read on the render thread after each flip (cheap, no locks needed beyond the backend's own).
struct GpuMemoryBlocks {
    std::uint64_t cmd = 0, data = 0;
    bool valid = false;
};

class GpuBackend : public gfx::NvRenderer {
public:
    virtual GpuBackendKind kind() const = 0;
    // The last error (open or a later failure), the device's name, and why BC textures are on or off (diag lines).
    virtual const std::string& error() const = 0;
    virtual const std::string& device_name() const = 0;
    virtual const std::string& bc_status() const = 0;

    // Pipelines. Production sets async uber on (no pipeline is built on the thread that draws).
    virtual void set_async_uber(bool on) = 0;
    // Shipped cache seeds and recipe lists, the persistent cache under `root`, and the MSAA counts to prewarm besides
    // the one in effect. A backend's cache blob is its own format and version key; recipes are shared (pipeline_cache).
    virtual void set_pipeline_seeds(std::vector<std::string> paths) = 0;
    virtual const char* pipeline_seed_status() const = 0;
    virtual void set_prewarm_also_samples(std::vector<int> counts) = 0;
    virtual bool open_pipeline_cache(gfx::FileSystem& fs, const std::string& root) = 0;
    virtual bool save_pipeline_cache() = 0;
    virtual std::size_t add_prewarm_recipes(gfx::FileSystem& fs, const std::string& path) = 0;
    virtual void wait_pipelines() = 0;
    // First-launch prewarm phase: begin on the thread that owns the renderer before the guest draws, poll, end.
    virtual std::size_t begin_prewarm_phase(unsigned helpers, void (*helper_start)()) = 0;
    virtual GpuPrewarmPhase prewarm_phase() = 0;
    virtual void end_prewarm_phase(bool skipped) = 0;
    virtual GpuPipelineStats pipeline_stats() const = 0;
    virtual GpuPipelineStats pipeline_stats_published() const = 0;   // any thread: the copy published at the last flip
    virtual StageModuleCounts stage_module_counts() const = 0;

    // Memory: soft budgets and what is in use.
    virtual void set_target_budget(std::uint64_t bytes) = 0;
    virtual void set_texture_budget(std::uint64_t bytes) = 0;
    virtual std::uint64_t texture_budget() const = 0;
    virtual std::uint64_t texture_bytes() const = 0;
    virtual std::uint64_t ring_bytes() const = 0;
    virtual std::uint64_t target_bytes() const = 0;
    // The hook for a backend with extra device memory blocks (deko3d fills cmd and data; textures and targets stay in
    // texture_bytes() and target_bytes()). Default: nothing to report. Feeds the memory ledger rows gpu_cmd and gpu_data.
    virtual GpuMemoryBlocks memory_blocks() const { return {}; }

    // Counters (render thread) and the optional per-pass GPU timing.
    virtual const GpuWorkCounters& work() const = 0;
    virtual bool gpu_pass_profiling() const = 0;
    virtual GpuPassTable& gpu_pass_table() = 0;
    virtual const std::string& gpu_timestamp_status() const = 0;

    // Readback-free present: copies the surface into an image the backend owns and submits without waiting. `avoid`
    // is the image a consumer still holds (never reused; 0: none). False if the surface was never drawn.
    virtual bool snapshot_frame(const gfx::NvSurface& s, GpuFrameHandle* out, std::uint64_t avoid) = 0;
    // False: snapshot_frame() is not implemented; the owner presents through read() (a CPU copy per frame).
    virtual bool snapshots() const { return true; }
};

// The start-up half of the switch (spec 7.4 "safe fallback on startup"), shared by the console and the tests. When
// the choice is deko3d, `open_native` is called once: it returns an open backend, or null with the reason in its
// argument, having closed whatever it opened. Null from here means "start Vulkan as if nothing had been asked".
// `force_fail` (NGB_GFX_DEKO3D_FAIL=1) fails the open without calling it, to prove the fallback on a console.
// `line` gets the GFX_BACKEND diag text; it stays empty when the variable was not set (nothing to log).
inline std::unique_ptr<GpuBackend> open_native_backend(const GpuBackendChoice& choice, bool force_fail,
                                                       const std::function<std::unique_ptr<GpuBackend>(std::string*)>& open_native,
                                                       std::string* line) {
    std::unique_ptr<GpuBackend> native;
    std::string detail;
    if (choice.kind == GpuBackendKind::Deko3d) {
        std::string err;
        if (force_fail)
            err = "forced by NGB_GFX_DEKO3D_FAIL";
        else if (open_native)
            native = open_native(&err);
        if (!native) detail = " open=fail error=\"" + err + "\" fallback=vulkan";
    }
    if (line && (choice.requested_deko3d || choice.note)) {
        *line = std::string("requested=") + (choice.requested_deko3d ? "deko3d" : "other") + detail + " active=" +
                (native ? "deko3d" : "vulkan");
        if (choice.note) *line += std::string(" note=\"") + choice.note + "\"";
    }
    return native;
}

}  // namespace ngb::pgraph
