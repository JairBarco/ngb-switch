// SPDX-License-Identifier: GPL-3.0-or-later
// gfx::NvRenderer on Vulkan (first renderer slice, ADR 0025). Portable Vulkan 1.0 code with every entry point loaded
// through vkGetInstanceProcAddr, so the same file runs on the macOS host (Khronos loader + MoltenVK, portability
// enumeration; ADR 0019 option b) and on the Switch (NXVK's static ICD: pass its vk_icdGetInstanceProcAddr and the
// device VkBackend opened, ADR 0024).
//
// Shape: one offscreen RGBA8 image per colour surface (keyed by colour offset), one render pass (load/store), a
// pipeline per blend/colour-mask state, the game-independent uber combiner shader (src/gfx/shaders/uber_combiner.frag,
// with t0-t3 sampled from bindings 1-4: src/pgraph/shaders/make_pgraph_frag.sh), host-visible rings for vertices
// and combiner state, textures uploaded once per content hash. Work is recorded into one command buffer and submitted
// on read() (flip) or when a ring fills; read() waits and copies the surface back. Slow but simple: bring-up only.
// Slice 2: one depth/stencil image per zeta surface (keyed by zeta offset; D16 for Z16, D24S8 or D32S8 for Z24S8,
// whichever the device supports), a second render pass with the depth attachment, depth/stencil/cull state in the
// pipeline key, the alpha test in the fragment shader (push constants). Not implemented yet: custom border colours,
// MSAA. Mipmapped textures upload their whole chain; the sampler takes the stage's min/mag/mip filters.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "../gfx/cache_fs.hpp"
#include "../gfx/combiner_glsl.hpp"
#include "../gfx/nv_renderer.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/shadow_pcf_budget.hpp"
#include "gpu_pass_prof.hpp"
#include "stage_modules.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ngb::pgraph {

// Set by the platform before the renderer opens (console: core and priority of the compile worker, below the
// presenter and the I/O worker). Called on the worker thread when it starts.
inline void (*compile_thread_start_hook)() = nullptr;
// rc11 P1 (compile priority): the urgent compile thread builds only the uber twins a draw is asking for now; the worker
// above then carries the background work (specialised pipelines, prewarm, cache saves). Console: the urgent thread at the
// compile priority, the worker below it, so a scene entry's twins never queue behind a background build in flight.
inline void (*compile_urgent_thread_start_hook)() = nullptr;

// A presented colour surface kept on the GPU (readback-free present, slice 2d): a copy of the surface in an image the
// renderer owns, left in TRANSFER_SRC_OPTIMAL. The copy is submitted (not waited for) on the shared queue before the
// frame is handed out, so a consumer on the same queue orders after it with a pipeline barrier alone: no fence wait and
// no semaphore (ADR 0025 amendment 5). R8G8B8A8_UNORM; alpha is the surface's alpha, which an opaque display ignores.
// Valid until kPresentImages further snapshots have been taken; snapshot(..., avoid) never reuses the image a consumer
// still holds.
struct GpuFrame {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    int w = 0, h = 0;
    std::uint64_t seq = 0;
    bool has_alpha = false;  // the surface format carries alpha (else force it opaque when it matters)
};

struct VkShared {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    std::uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    // The queue is externally synchronised (Vulkan spec): every user of a shared queue passes the same mutex, held only
    // around vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle (never across a fence wait or an acquire).
    std::mutex* queue_lock = nullptr;
    bool anisotropy = false;   // samplerAnisotropy was enabled on the device
    bool creation_feedback = false;   // VK_EXT_pipeline_creation_feedback was enabled (pipeline-cache hit counts)
    bool texture_bc = false;   // textureCompressionBC was enabled (DXT sampled as BC1-3, MEM-7)
    bool eds1 = false;         // VK_EXT_extended_dynamic_state was enabled with its feature (NGB_PGRAPH_DYNSTATE)
};

// Specialised combiner pipelines (ADR 0028 option 4). Off: every draw uses the uber combiner (UBO interpreter).
// Async: a draw whose specialised pipeline is not built yet uses the uber pipeline while a worker thread compiles it
// (no hitch). Sync: compiled on first use on the render thread (tests).
enum class SpecPipelines { Off, Async, Sync };

class VkNvRenderer final : public gfx::NvRenderer {
public:
    VkNvRenderer() = default;
    ~VkNvRenderer() override { close(); }
    VkNvRenderer(const VkNvRenderer&) = delete;
    VkNvRenderer& operator=(const VkNvRenderer&) = delete;

    // Creates its own instance and device through `gipa` (host: the loader's vkGetInstanceProcAddr). Enables
    // VK_KHR_portability_enumeration / VK_KHR_portability_subset when present (MoltenVK).
    bool open(PFN_vkGetInstanceProcAddr gipa);
    // Uses a device someone else owns (Switch: VkBackend's). The device must stay alive until close().
    bool open_shared(const VkShared& s);
    void close();

    void clear(const gfx::NvSurface& s, const gfx::IRect& rect, const gfx::Vec4& rgba, unsigned channel_mask) override;
    void clear_zs(const gfx::NvSurface& s, const gfx::IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) override;
    void draw(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& tris) override;
    void draw_indexed(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                      const std::vector<std::uint32_t>& idx) override;
    bool read(const gfx::NvSurface& s, gfx::Image* out) override;
    // Fixed-function transform on the GPU (ADR 0028): the FF uber vertex shader (shaders/pgraph_ff.vert) reads the
    // guest's attribute bytes from the vertex ring (as a storage buffer) and the FF state from the UBO ring.
    // set_gpu_ff(false) keeps the CPU transform (A/B on the harness: NGB_PGRAPH_CPU_FF=1; tests run both).
    bool gpu_ff() const override { return gpu_ff_ && ok_; }
    void set_gpu_ff(bool on) { gpu_ff_ = on; }
    // Tests: false draws with the unspecialised FF shader (every flag read from the UBO) instead of a variant.
    void set_ff_specialise(bool on) { ff_specialise_ = on; }
    void set_spec_pipelines(SpecPipelines m) { spec_mode_ = m; }
    // Production (host harness, console): a draw whose uber pipeline is not built yet is skipped while the worker builds
    // it, so no pipeline is ever created on the render thread. Off (tests): the first draw compiles synchronously.
    void set_async_uber(bool on) { async_uber_ = on; }
    void set_test_compile_delay_ms(double ms) { test_compile_delay_ms_.store(ms, std::memory_order_relaxed); }   // tests only
    bool async_uber() const { return async_uber_; }
    // rc7: what a draw does when its uber twin is still compiling (async uber only). Skip drops it for a frame or two
    // (rc6 behaviour: white "Now Loading" flashes, missing assets); Critical waits for the twin when the draw is a 2D
    // one (depth test off: clears are separate, but full-screen quads, fades, loading screens and HUD are 2D draws);
    // All waits for every draw. The worker builds uber twins before any specialised pipeline, so a wait is at most the
    // build in flight plus the twin. A wait gives up after kDrawWaitCapMs (then the draw is skipped and counted in
    // draw_wait_timeouts). rc7: Critical by default (supervisor, DECISIONS_LOG 2026-12-19); the cap bounds the hitch.
    // rc9: All by default (GFX-RC9-1): a scene entry no longer drops its 3D draws for the 2-3 frames its twins compile;
    // the frame budget below bounds the hitch per frame.
    // NGB_PGRAPH_DRAW_WAIT=skip|critical|all (read at open; host and console ngb-env.txt) overrides kDefaultDrawWait.
    enum class DrawWait { Skip, Critical, All };
    static constexpr DrawWait kDefaultDrawWait = DrawWait::All;
    static constexpr double kDrawWaitCapMs = 400.0;
    // rc9: all waits of one frame (flip to flip) share kDrawWaitFrameCapMs; once it is spent, the frame's remaining
    // draws without a twin are skipped at once (counted in draw_wait_timeouts and draw_wait_frame_caps), so a cold
    // scene entry with All costs at most this much hitch per frame.
    static constexpr double kDrawWaitFrameCapMs = 400.0;
    void set_draw_wait(DrawWait w) { draw_wait_ = w; }
    DrawWait draw_wait() const { return draw_wait_; }
    SpecPipelines spec_pipelines() const { return spec_mode_; }
    // Waits until the worker has built every requested pipeline and makes them available (tests, prewarm).
    void wait_pipelines();
    // Persistent pipeline cache (ADR 0028; RENDERER.md §7): the VkPipelineCache blob (pipelines.bin, L2) and the
    // recipes of the specialised pipelines this title needed (recipes.bin, L3) under `dir`, a directory in the user's
    // local cache (host: NGB_PGRAPH_CACHE_DIR or ~/Library/Caches|$XDG_CACHE_HOME/ngb-switch; Switch: the SD card's
    // cache directory). Runtime artifacts, game-derived: never committed or shipped. Call after open(), before drawing.
    // The blob is only used when its header matches this driver; the files are saved at close() and by the worker.
    // The blob goes to <root>/<epoch>/ (RENDERER.md §7.2: the epoch covers our shaders and the driver), with the list of
    // recipes already prewarmed into it (prewarmed.bin). rc10: the recipes themselves are state descriptions (blend,
    // depth/stencil/raster bits, zeta class, sample count, vertex-stage key, combiner constants), valid on any driver and
    // any build that keeps the record format, so they live in <root>/recipes.bin and survive updates, firmware and driver
    // changes (rc9 console: every release's new epoch started from 0 recipes). A recipes.bin left in the epoch directory
    // by an older build is merged once.
    bool open_pipeline_cache(gfx::FileSystem& fs, const std::string& root);
    bool save_pipeline_cache();
    // Prewarm hook (ADR 0030 item i): queues every recipe on the worker so the specialised pipelines exist before first
    // use. open_pipeline_cache() calls it; an install-time or first-run prebuild calls it and wait_pipelines().
    // Returns the number queued.
    std::size_t prewarm_recipes();
    // Startup prewarm (Q-02): open_pipeline_cache() loads the recipes and hands them to the worker most-used first, a
    // bounded batch per presented frame (prewarm_tick(), called from snapshot()); on-demand compiles always go first. The
    // limits bound count, estimated compile time and memory per frame; wait_pipelines()/prewarm_recipes() finish the
    // rest at once. Runtime files, game-derived: never in the repository or the public package.
    void set_prewarm_limits(const gfx::PrewarmLimits& l) { prewarm_.set_limits(l); }
    // Merges a recipes file (recipes.bin format, NGBR) into the prewarm list and the cache's recipe set: how a future
    // install step can ship a recipe list (host: --prewarm-from). A missing or corrupt file adds nothing.
    std::size_t add_prewarm_recipes(gfx::FileSystem& fs, const std::string& path);
    // rc10.1: shipped VkPipelineCache seeds (pipelines.bin format, NGBP), set before open_pipeline_cache: the first one that
    // exists is used when no blob of this driver is on the card. pipeline_seed_status(): "none" (no seed paths), "missing",
    // "skipped-own-cache", "accepted", "rejected-file", "rejected-driver" (its header names another driver) or
    // "rejected-by-driver" (vkCreatePipelineCache refused it); every rejection leaves the cache empty, as without a seed.
    void set_pipeline_seeds(std::vector<std::string> paths) { seed_paths_ = std::move(paths); }
    const char* pipeline_seed_status() const { return seed_status_; }
    // rc10.1: MSAA counts the presets use besides the one in force (the game passes 1 and 2): every recipe is also built at
    // those, on the background schedule after the list at the current count is done. Empty: only the current count.
    void set_prewarm_also_samples(std::vector<int> counts) { also_samples_ = std::move(counts); }
    void prewarm_tick();   // one frame of the schedule
    std::size_t prewarm_pending() const { return prewarm_.pending(); }
    // rc10 first-launch prewarm phase (the visible "Preparing shaders N/M" screen, before the guest draws). Every recipe
    // not yet prewarmed on this driver (prewarmed.bin) goes to the worker at once, plus `helpers` extra compile threads
    // (helper_start runs first on each: core and priority, never the guest's core). Recipes prewarmed in an earlier launch
    // stay on the background schedule. Call on the thread that owns the renderer, before the guest draws. Returns the
    // recipes in the phase (0: nothing to show).
    struct PrewarmPhase {
        bool active = false, finished = false, skipped = false;
        std::uint64_t recipes = 0;           // recipes in the phase
        std::uint64_t recipes_resumed = 0;   // recipes already prewarmed in an earlier launch (not in the phase)
        std::uint64_t total = 0, done = 0;   // pipeline builds (specialised pipelines and their uber twins)
        unsigned threads = 0;                // compile threads (the worker plus helpers)
        double elapsed_ms = 0, eta_ms = 0;   // wall clock so far; estimate for the rest
        double build_ms = 0;                 // summed compile time of the finished builds (per build: build_ms / done)
        std::uint64_t ondemand_at_end = 0;   // on-demand compiles when the phase ended (the diag shows those after it)
    };
    // Until 4 builds have finished the ETA assumes this per build and thread; then it is the measured wall time per
    // finished build (mean including the slow tail). Console logs: rc6 (fresh install) about 200 ms per build (115.7 s for
    // 377 specialised pipelines and 201 uber twins); rc9 about 6 ms (3,373 ms for 554 builds, max 893 ms).
    static constexpr double kPrewarmBuildMsEstimate = 50.0;
    // Fewer fresh recipes than this: no screen, the background schedule builds them in a frame or two.
    static constexpr std::size_t kPrewarmPhaseMin = 8;
    void set_prewarm_phase_min(std::size_t n) { phase_min_ = n; }   // tests
    std::size_t begin_prewarm_phase(unsigned helpers, void (*helper_start)() = nullptr);
    PrewarmPhase prewarm_phase();   // poll (same thread): drains finished builds, records them, saves now and then
    // Ends the phase (finished or skipped): the helpers stop after the build in flight, what is left stays on the worker
    // (built while the game runs, as without the phase), and the cache is saved.
    void end_prewarm_phase(bool skipped);
    struct PipelineStats {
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
    PipelineStats pipeline_stats() const;
    // A copy refreshed once per presented frame under a lock: safe to read from another thread (diagnostics).
    PipelineStats pipeline_stats_published() const;
    void draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) override;
    // Vertex programs on the GPU (ADR 0028 amendment 4, GFX-12): the VP uber vertex shader (shaders/pgraph_vp.vert)
    // interprets the transform program per vertex over the same raw attributes. Off by default until the gates pass;
    // the CPU interpreter (gfx::vp_run) stays the reference and the fallback.
    // NGB_PGRAPH_GPU_VP=0|1 (read at open, host and console ngb-env.txt) overrides kDefaultGpuVp.
    static constexpr bool kDefaultGpuVp = true;   // on since the GFX-12 host gates (ADR 0028 amendment 4)
    bool gpu_vp() const override { return gpu_vp_ && ok_; }
    void set_gpu_vp(bool on) { gpu_vp_ = on; }
    void draw_vp(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVpDraw& d) override;
    // GPU draws take Kelvin's index description (NvIndexGen) and write the triangle list straight into the index ring;
    // sequential triangle lists (inline arrays, consecutive DRAW_ARRAYS ranges) draw without indices.
    // NGB_PGRAPH_INDEX_GEN=0 (read at open): Kelvin builds the list and it is copied in, as before.
    bool index_gen() const override { return index_gen_; }
    void set_index_gen(bool on) { index_gen_ = on; }
    // Upload ring (rc9, gfx::NvUploadRing): one host-coherent buffer, shared by the submit contexts, that the render
    // split's decode thread fills; raw draws whose bytes are there bind it as their attribute storage buffer and index
    // buffer instead of copying into the context's rings. Serials: submits_ + 1 is the batch being recorded, completed_
    // the last finished one.
    gfx::NvUploadRing upload_ring(std::size_t bytes) override;
    std::uint64_t gpu_next() const override { return submits_ + 1; }
    std::uint64_t gpu_done() const override { return completed_; }
    // Internal resolution and anisotropic filtering (F2). A scale change re-creates each render target at its next use
    // (its contents are lost: the title's next clear repaints it); an anisotropy change only selects other samplers.
    void set_quality(const gfx::NvQuality& q) override;
    const gfx::NvQuality& quality() const { return quality_; }
    int samples() const { return static_cast<int>(samples_); }   // MSAA in effect (1 = off)
    float max_anisotropy() const { return max_aniso_; }
    std::size_t sampler_count() const { return samplers_.size(); }   // distinct VkSamplers made (tests)
    bool lod_bias_supported() const { return true; }   // shader-side: every device


    // Readback-free present: copies the surface into the next present image on the GPU and waits for the work
    // (no image-to-buffer copy, no CPU pixel copy). False if the surface was never drawn.
    // Readback-free present: copies the surface into a present image on the GPU and submits it without waiting (no
    // image-to-buffer copy, no CPU pixel copy). `avoid` is an image a consumer still holds (never reused). False if the
    // surface was never drawn.
    bool snapshot(const gfx::NvSurface& s, GpuFrame* out, VkImage avoid = VK_NULL_HANDLE);
    // Test/debug: reads a snapshot back to the CPU.
    bool read_snapshot(const GpuFrame& f, gfx::Image* out);
    static constexpr int kPresentImages = 3;

    // The device (own or shared) for a presenter on the same queue (host: the offscreen backend).
    VkShared shared() const;
    // R-06: a VkResult that means the device cannot continue (DEVICE_LOST, OUT_OF_DEVICE_MEMORY, OUT_OF_HOST_MEMORY)
    // was seen; the caller switches to the CPU renderer.
    bool fatal() const override { return fatal_.load(std::memory_order_relaxed) != VK_SUCCESS; }
    VkResult fatal_result() const { return fatal_.load(std::memory_order_relaxed); }
    // Tests: the next submit fails with `r` as if the driver had returned it.
    void inject_fault(VkResult r) { inject_ = r; }

    const std::string& error() const { return err_; }
    const std::string& device_name() const { return dev_name_; }
    std::uint64_t submits() const { return submits_; }
    std::uint64_t pipelines() const { return pipes_.size(); }
    std::uint64_t textures() const { return textures_.size(); }
    std::uint64_t sampler_variants() const { return samplers_.size(); }   // distinct VkSamplers made so far (tests: a knob that changes sampler state adds some)
    std::uint64_t descriptor_set_reuses() const { return dset_hits_; }
    // Submit contexts in flight (2 or 3); set before open() (NGB_PGRAPH_CONTEXTS overrides at open).
    void set_submit_contexts(int n) { contexts_ = n == 2 ? 2 : 3; }
    int submit_contexts() const { return contexts_; }
    std::uint64_t rt_samples() const { return rt_samples_; }   // texture stages served by a render target
    std::uint64_t shadow_samples() const { return shadow_samples_; }   // Shadow stages served by a zeta image
    // GPU-side work counters (item 5 triage): render passes begun, image barriers, vertex bytes uploaded, submits
    // forced by a full ring.
    struct WorkCounters {
        std::uint64_t passes = 0, barriers = 0, vertex_bytes = 0, ring_flushes = 0, draws = 0;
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
    // Memory (console budget, amendment 10): host-visible ring bytes of both submit contexts, and the bytes of render
    // targets, multisampled targets and zeta buffers.
    std::uint64_t ring_bytes() const;
    std::uint64_t target_bytes() const;
    // Render-target budget: at a flip, targets unused for two frames are evicted, least recently used first, while
    // the total is over the budget (and any target unused for 1800 frames). Default 192 MiB.
    void set_target_budget(std::uint64_t bytes) { target_budget_ = bytes; }
    // Texture cache (MEM-7, the knob for the memory plan): device bytes of cached textures are kept under the budget.
    // Textures not used in this or the previous frame are evicted least recently used first, when a new texture would
    // go over the budget and at each flip (any unused for 1800 frames goes regardless); a texture sampled again is
    // uploaded again. Only a frame whose own textures exceed the budget can go over it (soft for that frame). Evicted
    // images a submitted batch may still read are destroyed once its fence has signalled, without waiting.
    // Default 256 MiB (MEMORY_BUDGET.md application cap).
    void set_texture_budget(std::uint64_t bytes) { tex_budget_ = bytes; }
    std::uint64_t texture_budget() const { return tex_budget_; }
    std::uint64_t texture_bytes() const { return tex_bytes_; }
    std::uint64_t movie_bytes() const { return movie_bytes_; }
    // Why movie upscaling is off for good (its Vulkan objects failed), empty while it works.
    const std::string& movie_fsr_error() const { return mfsr_error_; }
    // The smallest movie frame that is upscaled (default 320x240; tests use synthetic 8x4 movies).
    void set_movie_fsr_min(int w, int h) {
        movie_min_w_ = w;
        movie_min_h_ = h;
    }
    // Texture uploads (rc11 P3). Staging: NGB_PGRAPH_STAGING_KEEP=1 sizes every context's staging ring to the most one
    // frame's uploads needed (up to kStagingKeep) and keeps it there, so a scene change's burst does not split the frame
    // into extra submits (each one a fence wait on an older context). Budget: NGB_PGRAPH_UPLOAD_BUDGET_KB=n (0 or unset:
    // off) caps the bytes uploaded per frame for textures no draw of the frame samples (prefetch_texture()); a texture
    // a draw samples is always uploaded in its frame (deferring it would draw it missing or stale). Over the budget
    // such uploads wait for a later frame (deferred), and an UPLOAD line (bytes, deferred, ms) goes to stderr.
    void set_upload_budget(std::uint64_t bytes) { upload_budget_ = bytes; }
    std::uint64_t upload_budget() const { return upload_budget_; }
    void set_staging_keep(bool on) { staging_keep_ = on; }
    // Uploads tp now when the frame's budget allows (true), else queues it for a later frame. Never needed for a draw:
    // texture() uploads whatever a draw samples. A queued texture already uploaded by then, or whose texels Kelvin
    // dropped meanwhile (only the queue holds it), is skipped.
    bool prefetch_texture(const std::shared_ptr<const gfx::NvTexture>& tp);
    std::size_t uploads_pending() const { return deferred_.size(); }
    std::uint64_t staging_bytes() const { return staging_.size + spare_.staging.size + spare2_.staging.size; }
    // Evicted textures whose memory is not freed yet (their last batch is still on the GPU).
    std::uint64_t texture_retired_bytes() const { return graveyard_bytes_; }
    // Device memory the renderer allocated (all heaps) and whether DXT is kept compressed.
    std::uint64_t device_bytes() const { return dev_bytes_; }
    bool texture_bc() const override { return bc_ok_ && bc_allowed_ && ok_; }
    // Movie frames as BGRA into a per-stream ring (rc11). NGB_PGRAPH_MOVIE=0: off (decoded and cached as any texture).
    bool texture_movie() const override { return movie_ok_ && ok_; }
    bool shadow_maps() const override { return shadow_maps_.load(std::memory_order_relaxed); }
    // Decode DXT on the CPU and upload RGBA instead of sampling BC1-3 (the path a device without BC takes; NGB_PGRAPH_NO_BC=1
    // sets it at open, for A/B runs on the host and the console).
    void set_bc_allowed(bool on) { bc_allowed_ = on; }
    // Why DXT is (or is not) sampled as BC1-3: "bc=1" or "bc=0 reason=..." (set by open/open_shared).
    const std::string& bc_status() const { return bc_status_; }
    const WorkCounters& work() const { return work_; }
    // Per-pass GPU time (NGB_PGRAPH_GPU_PASSES=1 at open; gpu_pass_prof.hpp): off unless asked for, and only with
    // graphics timestamps. The commands recorded are the same; only timestamp writes are added between passes.
    bool gpu_pass_profiling() const { return pass_q_ != 0; }
    // rc8: whole-surface colour clears as vkCmdClearAttachments (default on; NGB_PGRAPH_CLEAR_FULL=0 draws the quad).
    void set_clear_full(bool on) { clear_full_ = on; }
    const GpuPassStats& gpu_pass_stats() const { return pass_stats_; }
    void reset_gpu_pass_stats() { pass_stats_ = GpuPassStats(); }
    // rc11 R1: the per-class GPU_PASSES table (same segments; the owner drives end_flip / close_scene on the thread
    // that records, which is the one collecting the timestamps) and the device's timestamp support for its header.
    GpuPassTable& gpu_pass_table() { return pass_table_; }
    const std::string& gpu_timestamp_status() const { return ts_status_; }
    // rc11 R3: pipelines built and the distinct vertex / fragment stages among them (thread safe).
    StageModuleCounts stage_module_counts() const { return stage_modules_.counts(); }

private:
    struct Buffer {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0, used = 0;
        VkDeviceSize alloc = 0;   // device memory allocated
        std::uint32_t low = 0;    // consecutive resets with less than a quarter used (staging shrink, MEM-7)
    };
    struct Img {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageView depth_view = VK_NULL_HANDLE;   // zeta buffers sampled as shadow maps: the depth aspect alone
        bool sampled = false;                      // zeta buffers: created with SAMPLED usage (map shadows)
        VkFramebuffer fb = VK_NULL_HANDLE;
        int w = 0, h = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        bool ms_dirty = false;   // multisampled colour target drawn since its last resolve
        std::uint64_t last_use = 0;   // flip count when last drawn or sampled (render targets, zeta buffers, textures)
        VkDeviceSize alloc = 0;       // device memory allocated
        int levels = 1;               // mip levels
        std::uint64_t serial = 0;     // textures: the submit (1-based count) of the last batch that used it
        // Textures: the decoded texture last seen with this hash. Expired once Kelvin replaced it (new bytes at that
        // address) and no queued draw holds it: a dead entry, evicted before live ones (rc11 texture pressure).
        std::weak_ptr<const gfx::NvTexture> src;
        std::map<VkImageView, VkFramebuffer> fbz;  // colour targets: framebuffers with a zeta view
        // Ping-pong present (rc9): a colour target whose image was handed out at a flip gets the oldest present image
        // in its place; until the title writes the whole surface, its pixels are owed from `fill_from` (the present
        // image now holding them), copied in on the first other use. `handed_out`: a consumer on the shared queue
        // read this image, so its next transition keeps the full all-commands dependency.
        VkImage fill_from = VK_NULL_HANDLE;
        bool handed_out = false;
    };
    // blend enable, sfactor, dfactor, equation, colour mask, depth/stencil/raster bits, zeta format (0 = none),
    // samples per pixel, vertex stage (0 = pre-transformed vertices, else NvFfVariant::key() of the FF shader),
    // combiner (0 = the uber combiner, else the id of its specialisation constants in spec_tab_).
    using PipeKey = std::tuple<bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t, unsigned,
                               unsigned, std::uint32_t, std::uint32_t>;

    bool fail(const char* step, VkResult r);
    bool init_common();
    bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer* b);
    void destroy_buffer(Buffer& b);
    bool create_image(int w, int h, VkImageUsageFlags usage, Img* im, VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM, int levels = 1,
                      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    // The image draws go to: the multisampled colour target when MSAA is on (resolved into target() at a flip), else
    // target() itself.
    Img* draw_target(const gfx::NvSurface& s);
    bool resolve(const gfx::NvSurface& s);
    void destroy_image(Img& im);
    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags want);
    Img* target(const gfx::NvSurface& s);
    Img* zeta(const gfx::NvSurface& s);
    VkFormat zeta_vk_format(unsigned zeta_format) const;
    bool begin_pass(Img* tgt, Img* z);
    VkPipeline pipeline(const PipeKey& k);
    // Creates one pipeline; touches no renderer state but the pipeline cache (internally synchronised), so the worker
    // thread may call it. spec: the combiner's specialisation constants (null for the uber combiner).
    VkPipeline build_pipeline(const PipeKey& k, VkRenderPass rp, const std::int32_t* spec, double* took_ms, int* cache_hit) const;
    VkRenderPass render_pass_of(const PipeKey& k);
    // Specialised combiner pipelines.
    struct SpecReq {
        PipeKey key;
        VkRenderPass rp = VK_NULL_HANDLE;
        gfx::SpecConstants spec{};
        bool prewarm = false;
        bool uber = false;   // the uber combiner (no specialisation constants; key's spec id 0)
        bool early = false;  // a known recipe's twin queued at load (harness compile model: known to a warm cache)
    };
    struct SpecDone {
        PipeKey key;
        VkPipeline pipe = VK_NULL_HANDLE;
        double ms = 0;
        int hit = -1;
        bool prewarm = false;
        bool uber = false;
    };
    struct SpecHash {
        std::size_t operator()(const gfx::SpecConstants& k) const;
    };
    SpecPipelines spec_mode_ = SpecPipelines::Async;
    bool async_uber_ = false;
    DrawWait draw_wait_ = kDefaultDrawWait;
    double frame_wait_ms_ = 0;          // waits since the last flip (kDrawWaitFrameCapMs)
    bool frame_wait_capped_ = false;    // this frame's budget is spent
    bool wait_uber(const PipeKey& uber_key);   // blocks until the twin is built (or failed, or the cap); true if built
    std::vector<gfx::SpecConstants> spec_tab_;   // id - 1 -> constants
    std::unordered_map<gfx::SpecConstants, std::uint32_t, SpecHash> spec_ids_;
    std::vector<std::uint32_t> spec_words_;      // uber words the cached id was computed from
    std::uint32_t spec_id_ = 0;
    std::uint32_t spec_id(const std::vector<std::uint32_t>& words);
    std::uint32_t spec_id_of(const gfx::SpecConstants& k);
    std::set<PipeKey> requested_;
    // Twins a draw asked for: when (cleared to the epoch once built). Render thread only.
    std::map<PipeKey, std::chrono::steady_clock::time_point> demand_t_;
    bool promote_uber(const PipeKey& k);
    std::set<PipeKey> spec_demanded_;   // specialised keys a draw has asked for (promoted from the prewarm queue once)
    bool phase_w_ = false;   // under wmu_: the first-launch prewarm phase is running (worker_main's queue order)
    std::atomic<double> test_compile_delay_ms_{0.0};   // tests: every worker build takes this much longer
    std::thread worker_;
    std::mutex wmu_;
    std::condition_variable wcv_, widle_;
    std::deque<SpecReq> wq_uber_; // on-demand uber twins: a draw is drawn (or skipped) until one exists; built first
    std::deque<SpecReq> wq_;      // on-demand specialised requests: built after the twins
    std::deque<SpecReq> wq_pre_;  // prewarm requests: built only while both queues above are empty
    // rc11: every known recipe's uber twin, queued at load (request_twins). The urgent lane takes them when no draw is
    // waiting; the other threads only when every other queue is empty. Not part of the prewarm phase's count (the
    // first-launch screen never waits for them).
    std::deque<SpecReq> wq_early_;
    std::vector<SpecDone> wdone_;
    std::atomic<bool> wdone_any_{false};
    bool wstop_ = false;
    int wbusy_ = 0;
    // lane: 0 the worker (everything, twins first), 1 a prewarm-phase helper, 2 the urgent thread (on-demand twins only).
    void worker_main(bool helper = false, bool urgent = false);
    static bool compile_delay_miss_only();   // NGB_PGRAPH_COMPILE_DELAY_MS=mean:max:miss
    std::atomic<bool> cache_blob_loaded_{false};
    static double compile_delay_ms(const PipeKey& k);   // harness console proxy (NGB_PGRAPH_COMPILE_DELAY_MS)
    std::thread uworker_;   // rc11 P1: the urgent compile thread (NGB_PGRAPH_URGENT_COMPILE=0: none, the rc10 single worker)
    std::atomic<std::uint64_t> urgent_built_{0}, urgent_us_{0};
    void start_worker();
    void stop_worker();
    void request(const PipeKey& k, const gfx::SpecConstants& spec, bool prewarm);
    // The uber twin of a key (spec id 0) on the worker: draws never compile on the render thread (async mode).
    void request_uber(const PipeKey& uber_key, bool prewarm, bool early = false);
    mutable std::atomic<std::uint64_t> saves_{0};   // cache writes that reached the files (worker or close)
    std::set<PipeKey> uber_failed_;   // uber builds that failed: those draws take the synchronous path (and fail loudly)
    void drain_done();
    PipelineStats pstats_;
    VkPipelineCache pcache_ = VK_NULL_HANDLE;
    bool feedback_ = false;
    // NGB_PGRAPH_DYNSTATE=1 (off by default): with VK_EXT_extended_dynamic_state enabled on the device, cull mode, front
    // face, depth test/write/compare and stencil test/ops (and the core stencil reference/masks) are set per draw instead
    // of baked into the pipeline, and the pipeline key drops them: fewer variants, identical rendering.
    bool eds1_ = false, dynstate_ = false;
    static constexpr std::uint64_t kDynKeep = 1ull << 46 | 1ull << 47;   // the zk bits that stay in the key: the depth-bias enable, the bump twin
    static bool dynstate_requested() {
        const char* e = std::getenv("NGB_PGRAPH_DYNSTATE");
        return e && e[0] == '1';
    }
    PFN_vkCmdSetCullModeEXT p_cull_ = nullptr;
    PFN_vkCmdSetFrontFaceEXT p_front_ = nullptr;
    PFN_vkCmdSetDepthTestEnableEXT p_dtest_ = nullptr;
    PFN_vkCmdSetDepthWriteEnableEXT p_dwrite_ = nullptr;
    PFN_vkCmdSetDepthCompareOpEXT p_dcmp_ = nullptr;
    PFN_vkCmdSetStencilTestEnableEXT p_stest_ = nullptr;
    PFN_vkCmdSetStencilOpEXT p_sop_ = nullptr;
    std::uint64_t bound_dyn_zk_ = 0;
    bool bound_dyn_ok_ = false;
    std::unordered_set<std::uint64_t> raw_zk_;   // distinct draw states seen with dynstate_ (the pipelines it saved)
    gfx::FileSystem* cache_fs_ = nullptr;
    std::string cache_dir_;
    struct RecipeInfo {
        std::uint32_t order = 0, uses = 0;   // first-seen order, draws that used it (accumulated across runs)
        gfx::Key128 key{};                   // key128 of the request bytes (recipes.bin and prewarmed.bin key)
    };
    RecipeInfo* note_recipe(const std::vector<std::uint8_t>& req, std::uint32_t uses, bool* inserted);
    std::string recipes_path_;   // <root>/recipes.bin (driver-independent)
    // Recipes whose specialised pipeline was built on this driver (prewarmed.bin in the epoch directory): the first-launch
    // phase skips them on the next launch.
    std::unordered_set<gfx::Key128, gfx::Key128Hash> done_keys_;
    std::vector<gfx::Key128> save_done_;
    // Extra compile threads of the prewarm phase, and the prewarm queue accounting it reports from.
    std::vector<std::thread> helpers_;
    bool helpers_stop_ = false;
    std::atomic<std::uint64_t> pre_queued_{0}, pre_built_{0}, pre_build_us_{0};
    PrewarmPhase phase_;
    std::size_t phase_min_ = kPrewarmPhaseMin;
    std::uint64_t phase_base_ = 0, phase_base_us_ = 0;
    std::chrono::steady_clock::time_point phase_t0_{};
    std::vector<gfx::PrewarmItem> phase_later_;   // recipes prewarmed before: back to the background schedule at the end
    std::map<std::vector<std::uint8_t>, RecipeInfo> recipes_;   // serialised request -> info
    std::map<PipeKey, RecipeInfo*> recipe_by_key_;              // requested pipelines (node-stable pointers)
    RecipeInfo* last_use_ = nullptr;
    PipeKey last_use_copy_{};
    void note_use(const PipeKey& k);
    gfx::PrewarmScheduler prewarm_;
    std::chrono::steady_clock::time_point prewarm_t0_{};
    bool prewarm_started_ = false;
    std::size_t prewarm_inflight_ = 0;   // released to the worker, not yet drained
    std::uint64_t uber_at_tick_ = 0;
    std::size_t merge_recipes(gfx::BlobCache& store);
    void request_twins(const std::vector<gfx::PrewarmItem>& items);
    void release_prewarm(std::vector<gfx::PrewarmItem> items);
    std::vector<std::string> seed_paths_;
    std::vector<int> also_samples_;
    std::vector<int> also_keep_;          // the counts of also_samples_ once queued (NvQuality::keep_other_msaa_warm queues again)
    std::size_t other_recipes_ = 0;       // recipes known when the other counts were last queued
    const char* seed_status_ = "none";
    const char* try_pipeline_seed(gfx::FileSystem& fs, const std::string& path, const gfx::DriverIdentity& drv,
                                  VkPipelineCache* out, std::uint64_t* bytes);
    std::vector<std::uint8_t> at_current_samples(const std::vector<std::uint8_t>& req) const;
    mutable std::mutex pub_mu_;
    PipelineStats pub_;
    // Saving: the render thread hands the recipes to the worker (every 32 new pipelines or 15 s, at a flip), which
    // writes both files off the render thread (RENDERER.md §7.2 flush policy); close() saves synchronously.
    std::vector<std::vector<std::uint8_t>> save_recipes_;
    bool save_pending_ = false;
    std::uint64_t built_at_save_ = 0;
    std::chrono::steady_clock::time_point last_save_{};
    void maybe_save();
    std::uint64_t write_cache(const std::vector<std::vector<std::uint8_t>>& recipes, const std::vector<gfx::Key128>& done) const;
    std::vector<gfx::Key128> done_list() const { return std::vector<gfx::Key128>(done_keys_.begin(), done_keys_.end()); }
    std::vector<std::vector<std::uint8_t>> ordered_recipes() const;
    static std::vector<std::uint8_t> encode_req(const PipeKey& k, const gfx::SpecConstants& spec);
    static bool decode_req(const std::vector<std::uint8_t>& b, PipeKey* k, gfx::SpecConstants* spec);
    VkSampler sampler(const gfx::NvTexStage& st, int levels, int slot = -1);
    Img* texture(const std::shared_ptr<const gfx::NvTexture>& tp);
    bool upload_levels(Img& im, const gfx::NvTexture& t);
    void evict_textures(std::uint64_t need);
    void retire(Img& im);
    void reap_graveyard();
    void shrink_staging(Buffer& b);
    struct Dead {
        Img im;
        std::uint64_t serial = 0;
    };
    std::vector<Dead> graveyard_;   // evicted textures waiting for their last batch
    std::uint64_t completed_ = 0;   // every submit up to this count has completed
    std::uint64_t tex_budget_ = 256ull << 20, tex_bytes_ = 0, dev_bytes_ = 0, graveyard_bytes_ = 0;
    bool bc_ok_ = false, bc_feature_ = false, bc_allowed_ = true;
    std::unordered_set<std::uint64_t> evicted_hashes_;   // hashes evicted (bounded), to count re-uploads
    Img* rt_source(const gfx::NvRtSource& rt);
    // A Shadow stage's zeta image (shader compare, see pgraph_tex.glsl). Null when the buffer is unknown, multisampled
    // or not sampleable.
    // Shadows (Settings, or NGB_PGRAPH_SHADOWS=map): zeta buffers are sampleable and a Shadow stage samples one.
    // Written on the render thread (set_quality, open), read by Kelvin on the decoding thread (shadow_maps()).
    std::atomic<bool> shadow_maps_{true};
    int shadow_env_ = -1;   // NGB_PGRAPH_SHADOWS: -1 unset (follow NvQuality::shadow_maps), 0 legacy/lit, 1 map
    double pcf_gpu_mark_ = 0, pcf_gpu_recent_ = -1;   // rc11c: GPU ms measured between the last two flips (overrun gate)
    gfx::ShadowPcfBudget shadow_pcf_budget_;   // rc11b, NGB_PGRAPH_SHADOW_PCF_BUDGET (gfx/shadow_pcf_budget.hpp), off
    bool z16_sampled_ = false, z24_sampled_ = false;   // the device samples D16 / the Z24S8 stand-in (open())
    std::uint64_t fence_timeout_ns_ = 5000000000ull;   // a submit not done after this is a lost device (NGB_PGRAPH_FENCE_TIMEOUT_MS)
    Img* shadow_source(const gfx::NvShadowSource& zs);
    std::uint64_t shadow_samples_ = 0;
    std::uint64_t rt_samples_ = 0;
    WorkCounters work_;
    std::uint64_t flips_ = 0, target_budget_ = 192ull << 20;
    bool grow_ring(Buffer& b, VkDeviceSize need, VkDeviceSize cap, VkBufferUsageFlags usage);
    void evict_targets();
    static std::uint64_t img_bytes(const Img& im);
    bool begin_cmd();
    void end_pass();
    void barrier(Img& im, VkImageLayout to);
    // Two layout transitions in one vkCmdPipelineBarrier (resolve, snapshot, a pass with depth); either may be a no-op.
    void barrier2(Img& a, VkImageLayout ta, Img& b, VkImageLayout tb);
    bool is_present_image(const Img& im) const;
    // Ping-pong present: copies the owed pixels into `t` (fill_from), or drops the debt when `whole` (the caller writes
    // every pixel next). fill_targets_from() settles every target owed from one present image before it is reused.
    bool settle_target(Img& t, bool whole = false);
    bool fill_targets_from(VkImage src);
    // Submit contexts (three by default, two with NGB_PGRAPH_CONTEXTS=2): flush() submits the recording context and
    // switches to the oldest other one, waiting
    // only for that one's previous submit; wait_idle() also waits for the one just submitted.
    bool flush();
    bool wait_idle();
    void swap_ctx();
    void reset_rings();
    VkResult queue_submit(const VkSubmitInfo& si, VkFence f);
    // idx null: `verts` is a triangle list. ff / vp: a GPU fixed-function / vertex-program draw (verts unused, idx =
    // ff->idx or vp->idx).
    void draw_internal(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                       const std::vector<std::uint32_t>* idx = nullptr, const gfx::NvFfDraw* ff = nullptr,
                       const gfx::NvVpDraw* vp = nullptr);

#define NGB_PG_INSTANCE_FNS(X)                                                                                         \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceProcAddr) \
    X(GetPhysicalDeviceFormatProperties)
#define NGB_PG_DEVICE_FNS(X)                                                                                           \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) X(QueueWaitIdle) X(CreateCommandPool)           \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer)     \
    X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdCopyImage) X(CmdResolveImage) X(CmdBeginRenderPass) X(CmdEndRenderPass)    \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdDraw) X(CmdDrawIndexed) X(CmdSetViewport) X(CmdSetScissor) X(CmdSetBlendConstants) X(CmdSetDepthBias) X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetStencilReference) \
    X(CmdPushConstants) X(CmdClearColorImage) X(CmdClearDepthStencilImage) X(CmdClearAttachments) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences)            \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory)                     \
    X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements)       \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateRenderPass)    \
    X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule)        \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline)                      \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool)         \
    X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateQueryPool) X(DestroyQueryPool)    \
    X(CmdResetQueryPool) X(CmdWriteTimestamp) X(GetQueryPoolResults) X(CreatePipelineCache) X(DestroyPipelineCache) \
    X(GetPipelineCacheData)
#define NGB_PG_DECLARE(fn) PFN_vk##fn fn = nullptr;
    struct Fns {
        NGB_PG_INSTANCE_FNS(NGB_PG_DECLARE)
        NGB_PG_DEVICE_FNS(NGB_PG_DECLARE)
    } vk_;
#undef NGB_PG_DECLARE

    bool own_ = false, ok_ = false;
    std::string err_, dev_name_, bc_status_;
    PFN_vkGetInstanceProcAddr gipa_ = nullptr;
    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memp_{};
    VkDeviceSize ubo_align_ = 256;
    VkDevice dev_ = VK_NULL_HANDLE;
    std::uint32_t qfi_ = 0;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    bool pending_ = false;  // the current context's last submit has not been waited for
    bool recording_ = false;
    Img* pass_ = nullptr;  // target of the open render pass
    Img* pass_z_ = nullptr;  // its zeta attachment (null: colour-only pass)
    VkRenderPass rp_ = VK_NULL_HANDLE;
    VkFormat fmt_z24s8_ = VK_FORMAT_UNDEFINED;
    std::map<std::uint64_t, VkRenderPass> rpz_;   // keyed by depth format | samples << 32
    // Colour (+ depth/stencil when zf is not UNDEFINED) at `samples`; rp_ is the 1x colour-only pass.
    VkRenderPass render_pass_for(VkFormat zf, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout pl_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    std::uint32_t dsets_used_ = 0;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE, ffvs_ = VK_NULL_HANDLE, specfs_ = VK_NULL_HANDLE, vpvs_ = VK_NULL_HANDLE,
                   bumpfs_ = VK_NULL_HANDLE;   // the uber fragment shader's bump-env twin (pgraph_bump.glsl)
    std::vector<std::uint32_t> bump_words_;   // a bump draw's UBO words: the combiner words, then the bump-env block
    bool gpu_ff_ = true, ff_specialise_ = true, gpu_vp_ = kDefaultGpuVp;
    std::vector<gfx::NvVertex> no_verts_;
    VkDeviceSize last_ffoff_ = ~VkDeviceSize(0);   // FF state block last written in the current context's UBO ring
    std::array<std::uint32_t, gfx::kNvFfStateWords> last_ff_{};
    // VP program and state blocks last written in the current context's UBO ring (ADR 0028 amendment 4).
    VkDeviceSize last_vpprog_off_ = ~VkDeviceSize(0), last_vpst_off_ = ~VkDeviceSize(0);
    std::uint64_t last_vp_hash_ = 0, last_vp_gen_ = 0;
    std::array<std::uint32_t, gfx::kNvVpProgramWords> last_vp_prog_{};
    std::array<std::uint32_t, gfx::kNvVpStateWords> last_vp_state_{};
    Buffer vtx_, idx_, ubo_, staging_, readback_;
    Buffer upload_;                             // the upload ring (upload_ring()); never swapped or grown
    VkBuffer bound_ibuf_ = VK_NULL_HANDLE;      // the index buffer bound in this command buffer (with bound_idx_)
    // Ring demand (ADR 0041 item 4): the most one submit context needed (bytes used when it overflowed plus the draw
    // that did not fit). A context that becomes idle (reset_rings) grows to it, so both contexts converge and a frame
    // fits one context. Before, only the context current right after an overflow grew: with a flush at every flip the
    // frame kept starting in the small one and split every frame (1 ring flush and an extra fence wait per flip).
    VkDeviceSize vtx_want_ = 0, idx_want_ = 0, ubo_want_ = 0;
    struct DescKey {
        VkImageView view[4] = {};
        VkSampler smp[4] = {};
        VkBuffer vbuf = VK_NULL_HANDLE;   // binding 5 (raw attributes): the context's vertex ring or the upload ring
        bool operator==(const DescKey& o) const {
            if (vbuf != o.vbuf) return false;
            for (int i = 0; i < 4; ++i)
                if (view[i] != o.view[i] || smp[i] != o.smp[i]) return false;
            return true;
        }
    };
    struct DescKeyHash {
        std::size_t operator()(const DescKey& k) const {
            std::uint64_t h = 0x9e3779b97f4a7c15ull ^ reinterpret_cast<std::uintptr_t>(k.vbuf);
            for (int i = 0; i < 4; ++i) {
                h = (h ^ reinterpret_cast<std::uintptr_t>(k.view[i])) * 0x100000001b3ull;
                h = (h ^ reinterpret_cast<std::uintptr_t>(k.smp[i])) * 0x100000001b3ull;
            }
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
    };
    using DescCache = std::unordered_map<DescKey, VkDescriptorSet, DescKeyHash>;
    DescCache dcache_;   // sets of the current context's pool (cleared with it)
    // rc11 P5: the previous draw's descriptor key and set in dcache_ (VK_NULL_HANDLE whenever dcache_ is cleared, swapped
    // or purged), so a draw with the same views, samplers and vertex buffer skips the set lookup. NGB_PGRAPH_DRAW_CACHE=0
    // turns it off with the other draw-path savings.
    DescKey last_dk_{};
    VkDescriptorSet last_set_ = VK_NULL_HANDLE;
    // The sampler each texture stage got last (key, handle): the same stage settings skip the samplers_ lookup.
    std::uint32_t smp_key_[4] = {~0u, ~0u, ~0u, ~0u};
    VkSampler smp_last_[4] = {};
    std::vector<std::uint32_t> words_, last_words_;
    // ADR 0041: the packed combiner words of the last combiner generation and fog colour (pack_uber_state skipped
    // while they match). NGB_PGRAPH_KELVIN_DIRTY=0 makes Kelvin send generation 0, which never matches.
    std::vector<std::uint32_t> packed_words_;
    std::uint64_t packed_gen_ = 0;
    gfx::Vec4 packed_fog_;
    // rc6: a serial bumped whenever packed_words_ is rebuilt, so the draw path skips the specialisation-id lookup and the
    // UBO word compare while the packed state is the one they were computed for (NGB_PGRAPH_DRAW_CACHE=0: always compare).
    std::uint64_t packed_serial_ = 0, spec_serial_ = ~0ull, last_words_serial_ = ~0ull;
    PipeKey last_sk_{};
    VkPipeline last_pipe_ = VK_NULL_HANDLE;   // pipes_ entry of last_sk_ (pipelines live until close)
    static constexpr VkDeviceSize kNoOffset = ~VkDeviceSize(0);
    VkDeviceSize last_uoff_ = kNoOffset;
    // What the current command buffer / pass has bound (skips redundant binds).
    VkPipeline bound_pipe_ = VK_NULL_HANDLE;
    VkDescriptorSet bound_set_ = VK_NULL_HANDLE;
    std::uint32_t bound_uoff_[4] = {~0u, ~0u, ~0u, ~0u};
    // The fragment push constants last pushed (draw_internal's `info`). Sized by kInfoFloats with it: at 28 floats
    // (before #186 grew info to 32 for the per-stage LOD bias) the copy ran 16 bytes into the bound_* flags below.
    static constexpr int kInfoFloats = 32;
    float bound_info_[kInfoFloats] = {};
    bool index_gen_ = true;
    bool bound_info_ok_ = false, bound_vp_ = false, bound_sc_ok_ = false, bound_vtx_ = false, bound_idx_ = false, bound_bc_ok_ = false;
    std::uint32_t bound_bc_ = 0;   // NV097_SET_BLEND_COLOR (ARGB) last set as the blend constants
    bool bound_db_ok_ = false;     // depth bias (map shadows' polygon offset) last set, for pipelines with it dynamic
    float bound_db_[2] = {};
    VkRect2D bound_sc_{};
    std::uint64_t dset_hits_ = 0;
    void forget_binds(bool command_buffer);
    struct Ctx {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        Buffer vtx, idx, ubo, staging;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        std::uint32_t dsets_used = 0;
        bool pending = false;
        VkQueryPool qpool = VK_NULL_HANDLE;
        bool timed = false;
        DescCache dcache;
        std::vector<GpuSegMeta> segs;   // per-pass profiling: the segments its command buffer recorded
    };
    // The other submit contexts (their resources swap with the current members in swap_ctx()). spare_ is the next one
    // to record into (the oldest submit); spare2_ exists with three contexts and holds the newest submit. Three
    // contexts (the rc6 default, NGB_PGRAPH_CONTEXTS=2 for the old two): a flip waits for the submit two flips back
    // instead of the previous one, so the render thread (and in sync mode the guest's flip wait) no longer waits on
    // the GPU finishing the frame just before. The same commands are recorded; only the CPU wait moves.
    Ctx spare_, spare2_;
    int contexts_ = 3;
    void idle_ctx(Ctx& c);     // after its fence: rings, descriptor pool and cache back to empty
    void purge_view(VkImageView v);   // drops cached descriptor sets that name `v` (all contexts)
    std::mutex* qlock_ = nullptr;
    VkQueryPool qpool_ = VK_NULL_HANDLE;   // the recording context's two timestamps (start, end)
    bool timed_ = false;                    // its command buffer wrote them
    double ts_period_ns_ = 0;
    void collect_gpu_time(VkQueryPool qp, bool* timed, std::vector<GpuSegMeta>* segs);
    // Per-pass profiling: timestamps 2.. of the pool mark segment starts (pass_q_ of them, 0 = off); segs_ is the
    // recording context's segment list. gpu_mark() closes the open segment and opens one of `kind` (outside a pass).
    bool clear_full_ = true;
    bool present_swap_ = true;    // rc9 ping-pong present; NGB_PGRAPH_PRESENT_COPY=1 copies at every flip as before
    bool whole_write_ = false;    // set by clear() around a whole-surface clear: target() skips the owed fill
    bool no_color_ = false;       // set by clear_zs(): target() leaves the owed fill for the next colour use
    std::uint32_t pass_q_ = 0;
    std::vector<GpuSegMeta> segs_;
    GpuPassStats pass_stats_;
    GpuPassTable pass_table_;
    unsigned ts_bits_ = 0;        // the queue family's timestampValidBits (0 = no timestamps)
    std::string ts_status_ = "ts_valid_bits=0";
    mutable StageModules stage_modules_;   // noted by build_pipeline (const; workers and the render thread)
    void gpu_mark(GpuSeg kind, const Img* im = nullptr, const Img* z = nullptr);
    GpuSegMeta* gpu_seg() { return pass_q_ && !segs_.empty() ? &segs_.back() : nullptr; }
    bool aniso_ = false;
    float max_aniso_ = 1.0f;
    // Honour the title's per-texture max anisotropy (NvTexStage::max_aniso). NGB_PGRAPH_ANISO_TITLE=0: off (A/B).
    bool aniso_title_ = true;
    std::uint32_t aniso_logged_ = 0;   // maxAnisotropy values already logged (diag)
    gfx::NvQuality quality_;
    // Render-target size for a guest surface at the current scale (clamped to 1..4096).
    int scaled(int guest) const;
    // Atomic: the owner polls fatal() from the decoding thread while the render split's record thread draws (R-06).
    std::atomic<VkResult> fatal_{VK_SUCCESS};
    VkResult inject_ = VK_SUCCESS;
    Img dummy_;
    // Render targets and zeta buffers are keyed by guest offset and guest size: titles reuse one offset at several
    // sizes within a frame (an effect chain), and re-creating the image on every size change waited for the GPU each
    // time (amendment 9).
    // rc11 scene-change stalls: a render target, MSAA twin or zeta buffer whose size changes (a render-scale change) is
    // parked here instead of destroyed behind a full GPU drain, and taken back (cleared, as a new one would be) when the
    // scale returns. Keyed by (kind, surface key, image size). Evicted like the live targets (budget, 1800 idle flips).
    std::map<std::uint64_t, Img> parked_;
    bool park_targets_ = true;   // NGB_PGRAPH_TARGET_PARK=0: the rc10 drain-and-destroy on every size change
    // rc11 P3 uploads (set_upload_budget(), set_staging_keep()): this frame's upload bytes and time, the queue of
    // prefetched textures over the budget, the staging demand of one frame (kept rings grow to it), UPLOAD lines logged.
    std::uint64_t upload_budget_ = 0, frame_upload_bytes_ = 0, frame_upload_ns_ = 0, frame_deferred_ = 0;
    std::deque<std::shared_ptr<const gfx::NvTexture>> deferred_;
    bool staging_keep_ = false;
    VkDeviceSize staging_want_ = 0;
    unsigned upload_lines_ = 0;
    void end_upload_frame();
    void drain_deferred();
    static std::uint64_t pkey(int kind, std::uint64_t sk, int w, int h) {
        std::uint64_t x = sk ^ (static_cast<std::uint64_t>(kind) << 62);
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x ^= (static_cast<std::uint64_t>(static_cast<std::uint32_t>(w)) << 32) | static_cast<std::uint32_t>(h);
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    }
    void park(int kind, std::uint64_t sk, Img& im);
    bool unpark(int kind, std::uint64_t sk, int w, int h, VkFormat fmt, VkSampleCountFlagBits samples, bool need_sampled, Img* out);
    static std::uint64_t skey(std::uint32_t offset, int w, int h) {
        return static_cast<std::uint64_t>(offset) << 26 ^ static_cast<std::uint64_t>(w & 0x1FFF) << 13 ^
               static_cast<std::uint64_t>(h & 0x1FFF);
    }
    std::map<std::uint64_t, Img> targets_;
    std::map<std::uint64_t, Img> mstargets_;   // multisampled colour, per colour offset (MSAA on)
    VkSampleCountFlagBits samples_ = VK_SAMPLE_COUNT_1_BIT;   // from quality_.msaa and the device limits
    VkSampleCountFlags ms_supported_ = VK_SAMPLE_COUNT_1_BIT;
    std::map<std::uint64_t, Img> zetas_;
    Img present_[kPresentImages];
    std::uint64_t present_seq_ = 0;
    bool copy_to_buffer(Img& im, gfx::Image* out);
    std::map<PipeKey, VkPipeline> pipes_;
    std::map<std::uint32_t, VkSampler> samplers_;
    std::unordered_map<std::uint64_t, Img> textures_;
    // Movie streams (rc11): per NvTexture::movie, a ring of images; each slot remembers the frame (hash) it holds. A
    // slot is rewritten only once the GPU is done with it (serial <= completed_). Streams unused for kMovieIdle flips
    // are retired.
    static constexpr int kMovieSlots = 4;
    static constexpr std::uint64_t kMovieIdle = 30;
    struct MovieSlot {
        Img im;
        std::uint64_t hash = 0;
        // Movie upscaling (NvQuality::movie_fsr): `im` upscaled with FSR1 to the render target's size, for the frame
        // `up_hash` (one EASU + RCAS per movie frame; draws of the same frame sample it again).
        Img up;
        std::uint64_t up_hash = 0;
    };
    struct MovieStream {
        std::array<MovieSlot, kMovieSlots> slot{};
        std::uint64_t last_use = 0;
    };
    std::unordered_map<std::uint32_t, MovieStream> movies_;
    bool movie_ok_ = true;
    std::uint64_t movie_bytes_ = 0;   // device bytes of the movie rings (not in the texture budget)
    Img* movie_texture(const gfx::NvTexture& t);
    MovieSlot* movie_slot(const gfx::NvTexture& t);
    void evict_movies(bool all);
    // Movie upscaling (settings v14, NvQuality::movie_fsr): FSR1 EASU into mfsr_mid_, RCAS into the slot's `up` image,
    // both at the size of the render target being drawn (movie_out_w_/h_, set by draw_internal). Objects are made on the
    // first movie frame; a failure turns it off for good (mfsr_error_, the frame as uploaded is sampled instead).
    int movie_min_w_ = 320, movie_min_h_ = 240;   // smaller rewritten buffers are not movies (tests lower it)
    Img* movie_fsr(MovieSlot& sl, const gfx::NvTexture& t);
    bool mfsr_open();
    bool mfsr_fb(Img& im);
    void mfsr_close();
    bool mfsr_fail(const char* step, VkResult r);
    int movie_out_w_ = 0, movie_out_h_ = 0;
    bool mfsr_failed_ = false;
    std::string mfsr_error_;
    Img mfsr_mid_;
    VkRenderPass mfsr_rp_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout mfsr_dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout mfsr_pl_ = VK_NULL_HANDLE;
    VkPipeline mfsr_easu_ = VK_NULL_HANDLE, mfsr_rcas_ = VK_NULL_HANDLE;
    VkShaderModule mfsr_vs_ = VK_NULL_HANDLE, mfsr_easu_fs_ = VK_NULL_HANDLE, mfsr_rcas_fs_ = VK_NULL_HANDLE;
    VkSampler mfsr_smp_ = VK_NULL_HANDLE;
    std::uint64_t submits_ = 0;
};

}  // namespace ngb::pgraph
