// SPDX-License-Identifier: GPL-3.0-or-later
// pgraph::GpuBackend on deko3d (RC12 spec 7.4): the Switch-native path, opt-in (NGB_GFX_BACKEND=deko3d), never the
// default. Status and gaps: docs/research/DEKO3D.md. NOTHING here has run on a console or an emulator yet: it compiles
// and links against libdeko3d 0.5.0, and its shaders compile with uam 1.1.0.
//
// First slice, correctness before speed:
//   - Kelvin transforms on the CPU (gpu_ff / gpu_vp stay false) and hands pre-transformed NvVertex lists, so every
//     draw path of the title reaches draw()/draw_indexed() and one shader pair covers them all: pgraph.vert and the
//     uber combiner pgraph.frag (the same GLSL as the Vulkan renderer, rewritten by scripts/glsl_vk_to_dk.py).
//   - deko3d has no pipeline objects: blend, depth/stencil, raster and colour-mask state are bound per draw. No
//     pipeline cache, no prewarm phase, no compile hitch; the specialised combiner variants are a build-time step
//     (one DKSH per recipe), not done yet.
//   - Render targets at the guest size (scale 1, no MSAA), RGBA8 textures with their mip chains (DXT decoded by
//     Kelvin on the CPU), render-to-texture stages. Shadow-map stages, the bump-env twin, movie frames as BGRA
//     without the cache, BC textures, internal-resolution scale and MSAA: not yet (see the doc).
//   - One command list per flush, then dkQueueWaitIdle before the rings are reused (no frames in flight).
//   - Present: read() (CPU readback, for the framebuffer presenter) or present_surface() into a DkSwapchain this
//     class owns (the probe NRO). snapshot_frame() (zero-copy into the game's compositor) is not implemented.
#pragma once
#include <deko3d.h>

#include <array>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <map>
#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../../pgraph/gpu_backend.hpp"
#include "dk_cmd_mem.hpp"
#include "dk_present_slots.hpp"
#include "../../pgraph/movie_ring.hpp"
#include "../../pgraph/raw_draw.hpp"
#include "../../pgraph/stage_info.hpp"
#include "../../pgraph/submit_policy.hpp"
#include "../../pgraph/target_scale.hpp"
#include "../../pgraph/tex_policy.hpp"

namespace ngb::sw {

class DkNvRenderer final : public pgraph::GpuBackend {
public:
    DkNvRenderer() = default;
    ~DkNvRenderer() override { close(); }
    DkNvRenderer(const DkNvRenderer&) = delete;
    DkNvRenderer& operator=(const DkNvRenderer&) = delete;

    // Creates the device, the queue, the memory blocks and the two shaders. False (error() says why) leaves nothing
    // open, so the caller can start the Vulkan renderer instead.
    bool open();
    void close();
    // The probe NRO: a swapchain on `native_window` (libnx NWindow*), w x h, and a blit of a surface into it.
    bool open_swapchain(void* native_window, int w, int h);
    bool present_surface(const gfx::NvSurface& s);
    // Specialised combiners (scripts/gen-combiner-dksh-pack.py): one fragment program per combiner configuration of the
    // recipe list, used instead of the uber combiner when a draw's configuration is in the pack. Returns the programs
    // loaded (0: no file, another source key, or a damaged file; the uber combiner then draws everything). After open().
    std::size_t load_combiner_pack(const char* path);
    std::size_t combiner_programs() const { return spec_.size(); }
    // The queue's scratch (local memory) per warp, bytes: the most a built-in program needs (dksh_info.hpp). 0: closed.
    std::uint32_t scratch_per_warp() const { return scratch_per_warp_; }
    // Device memory deko3d allocated for the queue when it was made (measured by the allocator below), and in all now.
    std::uint64_t queue_bytes() const { return queue_bytes_; }
    std::uint64_t device_bytes() const { return device_bytes_; }

    // gfx::NvRenderer
    void clear(const gfx::NvSurface& s, const gfx::IRect& rect, const gfx::Vec4& rgba, unsigned channel_mask) override;
    void clear_zs(const gfx::NvSurface& s, const gfx::IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) override;
    void draw(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& tris) override;
    void draw_indexed(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                      const std::vector<std::uint32_t>& idx) override;
    bool read(const gfx::NvSurface& s, gfx::Image* out) override;
    // GPU transform (ADR 0028 and amendment 4): Kelvin hands raw guest attributes, and pgraph_ff.vert / pgraph_vp.vert
    // transform them here, as on Vulkan. NGB_PGRAPH_CPU_FF=1 / NGB_PGRAPH_GPU_VP=0 (read at open, raw_draw.hpp) keep
    // the CPU transform (self-test mode M2).
    // DXT sampled as BC1-3 blocks (Maxwell samples them natively); NGB_PGRAPH_NO_BC keeps Kelvin's CPU decode.
    bool texture_bc() const override { return bc_allowed_ && ok_; }
    // Movie frames (rc11): BGRA bytes into a small ring of images per stream (movie_ring.hpp, as on Vulkan), outside
    // the texture cache. NGB_PGRAPH_MOVIE=0 turns it off. Movie upscaling (NvQuality::movie_fsr): FSR1 EASU + RCAS to
    // the render target's size, once per movie frame (movie_ring.hpp decides when, as on Vulkan).
    bool texture_movie() const override { return movie_allowed_ && ok_; }
    void set_bc_allowed(bool on) { bc_allowed_ = on; }
    bool gpu_ff() const override { return gpu_ff_ && ok_; }
    bool gpu_vp() const override { return gpu_vp_ && ok_; }
    void set_gpu_ff(bool on) { gpu_ff_ = on; }
    void set_gpu_vp(bool on) { gpu_vp_ = on; }
    void draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) override;
    void draw_vp(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVpDraw& d) override;
    // Internal resolution and MSAA (target_scale.hpp, as on Vulkan): targets are made at the scaled size; with MSAA the
    // draws go to a multisampled image resolved into the 1x target for every reader (render-to-texture, read, present).
    // A change of either drops every target at the next draw (contents start over). Shadow maps follow the preset (or
    // NGB_PGRAPH_SHADOWS) from the next draw.
    void set_quality(const gfx::NvQuality& q) override;
    // Shadow-map stages compare with the zeta image (Kelvin's ShadowPolicy::Auto follows it). Any thread.
    bool shadow_maps() const override { return shadow_maps_.load(std::memory_order_relaxed); }
    bool fatal() const override { return fatal_; }
    std::uint64_t gpu_next() const override { return submits_ + 1; }
    std::uint64_t gpu_done() const override { return completed_; }   // the last submit whose fence was seen
    // Upload ring (gfx::NvUploadRing, the Vulkan renderer's rc9 contract): one CPU-visible block the render split's parse
    // thread fills; a raw draw whose attribute bytes are there binds them in place as its attribute storage buffer
    // instead of copying them into the context's data ring. Handed again: waits for the GPU first. NGB_SPLIT_RING=0
    // (RenderSplit) keeps the copy path.
    gfx::NvUploadRing upload_ring(std::size_t bytes) override;
    std::uint64_t upload_ring_draws() const { return ring_draws_; }   // raw draws that bound their attributes in place
    // Submit contexts in flight (submit_policy.hpp: 3, NGB_PGRAPH_CONTEXTS=2 for two; NGB_DK_WAIT_IDLE=1 for one, every
    // flush waiting for the GPU as the first slice did). Set before open().
    void set_submit_contexts(int n) { nctx_ = n <= 1 ? 1 : pgraph::submit::contexts(n); }

    // pgraph::GpuBackend
    pgraph::GpuBackendKind kind() const override { return pgraph::GpuBackendKind::Deko3d; }
    const std::string& error() const override { return err_; }
    const std::string& device_name() const override { return dev_name_; }
    const std::string& bc_status() const override { return bc_status_; }
    // No pipeline objects: nothing to compile, cache, seed or prewarm. Recipes stay the Vulkan backend's.
    void set_async_uber(bool) override {}
    void set_pipeline_seeds(std::vector<std::string>) override {}
    const char* pipeline_seed_status() const override { return "none"; }
    void set_prewarm_also_samples(std::vector<int>) override {}
    bool open_pipeline_cache(gfx::FileSystem&, const std::string&) override { return true; }
    bool save_pipeline_cache() override { return true; }
    std::size_t add_prewarm_recipes(gfx::FileSystem&, const std::string&) override { return 0; }
    void wait_pipelines() override {}
    std::size_t begin_prewarm_phase(unsigned, void (*)()) override { return 0; }
    pgraph::GpuPrewarmPhase prewarm_phase() override { return {}; }
    void end_prewarm_phase(bool) override {}
    pgraph::GpuPipelineStats pipeline_stats() const override { return pstats_; }
    // Any thread: the copy published at the last presented frame (end_frame), e.g. uber/spec draw counts for the diag.
    pgraph::GpuPipelineStats pipeline_stats_published() const override {
        std::lock_guard<std::mutex> g(pub_mu_);
        return pstats_pub_;
    }
    pgraph::StageModuleCounts stage_module_counts() const override { return {1, 1, 1}; }
    // Render targets over this many bytes: those not drawn for kTargetIdleFrames go at the next presented frame.
    void set_target_budget(std::uint64_t bytes) override { target_budget_ = bytes; }
    // Texture cache (MEM-7): the shared eviction policy (pgraph::tex::evict) when a new texture would go over the
    // budget and at each presented frame; evicted images free their bytes in the texture pool once the submits that may
    // read them completed. Soft within a frame, as on Vulkan.
    void set_texture_budget(std::uint64_t bytes) override { tex_budget_ = bytes; }
    std::uint64_t texture_budget() const override { return tex_budget_; }
    std::uint64_t texture_bytes() const override { return tex_bytes_; }
    std::uint64_t ring_bytes() const override { return kDataBytes + kCmdBytes; }
    // The memory ledger's gpu_cmd / gpu_data rows: the command memory block and the data block the draws read (both
    // made at open, whole; constant while open). Textures and targets stay in texture_bytes() / target_bytes().
    pgraph::GpuMemoryBlocks memory_blocks() const override {
        if (!ok_) return {};
        return pgraph::GpuMemoryBlocks{kCmdBytes, kDataBytes, true};
    }
    std::uint64_t target_bytes() const override { return target_bytes_; }
    const pgraph::GpuWorkCounters& work() const override { return work_; }
    // NGB_PGRAPH_GPU_PASSES=1 (read at open): per-pass GPU time from timestamp reports, the same segments and tables
    // as on Vulkan (gpu_pass_prof.hpp). Timestamp unit [untested] on a console (dk_timestamp.hpp).
    bool gpu_pass_profiling() const override { return pass_marks_ != 0; }
    const pgraph::GpuPassStats& gpu_pass_stats() const { return pass_stats_; }
    void reset_gpu_pass_stats() { pass_stats_ = pgraph::GpuPassStats(); }
    pgraph::GpuPassTable& gpu_pass_table() override { return pass_table_; }
    const std::string& gpu_timestamp_status() const override { return ts_status_; }
    // Zero-copy present (dk_present.hpp): copies the surface into one of PresentSlots::kSlots images and hands it out as
    // a GpuFrameHandle (kind Deko3d, image = DkImage*, aux[0] = DkFence* signalled after the copy, aux[1] = slot). Only
    // while a deko3d consumer is active (set_consumer); otherwise snapshots() is false and the owner uses read().
    // False when the surface was never drawn, or every slot is held by the presenter (the frame is dropped).
    bool snapshot_frame(const gfx::NvSurface& s, pgraph::GpuFrameHandle* out, std::uint64_t avoid) override;
    bool snapshots() const override { return consumer_.load(std::memory_order_acquire); }
    // Presenter side (dk_present.cpp). set_consumer(true) turns snapshots on; set_consumer(false) turns them off, waits
    // for a snapshot in progress and for the presenter's queue (it must not submit while this runs), frees every slot.
    void set_consumer(bool on, DkQueue present_queue);
    PresentSlots& present_slots() { return pslots_; }
    DkDevice device() const { return dev_; }

    std::uint64_t submits() const { return submits_; }
    // Command memory: the most one submitted list used (slice granularity), and the submits forced by it.
    std::uint64_t cmd_peak_bytes() const {
        std::uint64_t p = 0;
        for (const CmdMemSlices& c : cmd_slices_) p = std::max(p, c.peak_bytes());
        return p;
    }
    std::uint64_t cmd_flushes() const {
        std::uint64_t n = 0;
        for (const CmdMemSlices& c : cmd_slices_) n += c.forced_flushes();
        return n;
    }
    std::uint64_t textures() const { return textures_.size(); }
    // Texture bytes retired but not yet freed (their last submit has not completed), and the texture pool's blocks.
    std::uint64_t texture_retired_bytes() const { return tex_retired_bytes_; }
    std::uint64_t texture_pool_bytes() const { return tex_pool_bytes_; }

private:
    static constexpr std::uint32_t kCodeBytes = 4u << 20;
    // Command memory: 16 MB in 256 KB slices handed out on demand (dk_cmd_mem.hpp); a list past 12 MB is submitted
    // before the next draw (the shim measured about 5.1 MB for a heavy frame's ~6.9k draws in one list).
public:
    // Frames in flight: up to kMaxCtx command contexts, each with its own region of the command memory and the data
    // ring and its fence; flush() submits the recording one and moves to the next, waiting for that one's fence.
    static constexpr int kMaxCtx = 3;
    static constexpr std::uint32_t kCmdBytes = 24u << 20, kCmdSlice = 256u << 10;
    static constexpr std::uint32_t kCmdRegion = kCmdBytes / kMaxCtx, kCmdHighSlices = (kCmdRegion / kCmdSlice) * 3 / 4;

private:
    static constexpr std::uint32_t kDataBytes = 48u << 20, kDataRegion = kDataBytes / kMaxCtx;
    static constexpr std::uint32_t kImageChunk = 32u << 20;
    static constexpr std::uint32_t kMaxImages = 2048, kMaxSamplers = 128;
    static constexpr std::uint64_t kDefaultTexBudget = 256ull << 20;
    static constexpr std::uint32_t kTsOffset = kMaxImages * sizeof(DkImageDescriptor) + kMaxSamplers * sizeof(DkSamplerDescriptor);

    struct Img {
        DkImage image;
        int w = 0, h = 0, levels = 1;
        DkImageFormat format = DkImageFormat_RGBA8_Unorm;
        std::uint32_t desc = 0;       // slot in the image descriptor set
        std::uint64_t bytes = 0;
        std::uint64_t drawn = 0;      // targets: the submit serial of the last draw into it (0: never drawn)
        int samples = 1;              // MSAA images: 2 or 4
        DkMemBlock own = nullptr;     // targets: their own memory block (freed alone, after the GPU is done with it)
        std::uint64_t last_frame = 0; // targets: the presented-frame count when it was last drawn or sampled
        bool ms_dirty = false;        // MSAA colour images: drawn since the last resolve
        // Pool images: the chunk (index in its pool, -1: own block or none) and the byte range [at, at + bytes).
        std::int32_t chunk = -1;
        std::uint32_t at = 0;
        // Textures: the decoded texture last seen with this hash; expired once Kelvin replaced it (a dead entry).
        std::weak_ptr<const gfx::NvTexture> src;
    };
    struct Chunk {
        DkMemBlock mem = nullptr;     // null: a texture-pool slot whose block was freed (reused by the next chunk)
        std::uint32_t used = 0, size = 0;
        // Texture pool: freed ranges below `used` (offset, size; sorted, coalesced) and the images living in it.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> holes;
        std::uint32_t live = 0;
    };

    bool fail(const char* step);
    static void debug_cb(void* user, const char* context, DkResult result, const char* message);
    static DkResult alloc_cb(void* user, std::size_t alignment, std::size_t size, void** out);
    static void free_cb(void* user, void* mem);
    static void add_mem_cb(void* user, DkCmdBuf cmdbuf, std::size_t min_bytes);
    // Before a draw or clear: a list past the high-water mark is submitted first (counted in ring_flushes too).
    bool flush_if_cmd_full() {
        if (!cmd_slices_[cur_].should_flush()) return true;
        ++work_.ring_flushes;
        return flush();
    }
    bool load_shader(const unsigned char* dksh, std::size_t size, DkShader* out);
    bool alloc_image(const DkImageLayoutMaker& lm, std::vector<Chunk>* pool, Img* out);
    bool make_image(int w, int h, DkImageFormat fmt, std::uint32_t flags, int levels, std::vector<Chunk>* pool, Img* out,
                    int samples = 1);
    Img* target(const gfx::NvSurface& s);
    // The image draws into `s` go to: the 1x target, or its MSAA twin (marked dirty by the draw).
    Img* draw_target(const gfx::NvSurface& s);
    // Resolves the MSAA twin of the surface with colour offset / guest size into its 1x target when it was drawn since.
    void resolve(std::uint32_t color_offset, int w, int h);
    // Every target, zeta and MSAA image goes (scale or MSAA changed): flushed first, descriptors freed, pool released.
    void drop_targets();
    // A target, zeta or MSAA image (and its descriptor, when it has one) goes once the submits that may use it
    // completed (reap(), after each fence seen): a size or sample-count change, eviction.
    void retire(Img& im, bool has_desc);
    void reap();
    std::uint32_t alloc_desc();   // an image descriptor slot (free list first); kMaxImages when none is left
    void evict_targets();         // over the target budget: targets idle for kTargetIdleFrames
    bool set_target_scissor(const gfx::NvSurface& s, const gfx::IRect& guest, const Img& tgt);
    Img* zeta(const gfx::NvSurface& s);
    Img* texture(const std::shared_ptr<const gfx::NvTexture>& tp);
    // A sampler for the stage: `levels` of the image (1: no mip filtering), wraps clamped for render targets.
    std::uint32_t sampler(const gfx::NvTexStage& ts, int levels, bool clamp_only);
    void drop_textures();
    void evict_textures(std::uint64_t need);   // the shared policy (tex_policy.hpp); `need`: bytes to fit, 0 at a flip
    // A cached texture goes: its range and descriptor are freed once the submits that may read them completed (reap()).
    void retire_texture(Img& im);
    void free_texture_range(std::int32_t chunk, std::uint32_t at, std::uint32_t bytes);
    // Space in the data ring, aligned; flushes (and waits) when it is full. Null when `bytes` can never fit.
    std::uint8_t* ring(std::uint32_t bytes, std::uint32_t align, DkGpuAddr* addr);
    void bind_targets(Img* color, Img* z);
    // Pre-transformed vertices (v, nv), or the raw attributes of `ff` / `vp` (v null); idx/ni: a triangle list, or
    // none (pre-transformed: a plain list; raw: the draw's index description).
    void draw_internal(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVertex* v, std::size_t nv,
                       const std::uint32_t* idx, std::size_t ni, const gfx::NvFfDraw* ff = nullptr,
                       const gfx::NvVpDraw* vp = nullptr);
    // The raw draw's vertex stage: attribute ranges into the ring (storage buffer 5), the attribute block (UBO 6), the
    // FF state or the VP program (7) and the VP state (8), each written once per distinct block per flush. False when
    // the ring has no room (nothing is bound then).
    // in_ring: every attribute range lies in the upload ring (bound there, nothing copied).
    bool bind_raw(const std::array<gfx::NvFfAttr, 16>& attr, const gfx::NvFfDraw* ff, const gfx::NvVpDraw* vp, bool in_ring);
    // The draw's attribute ranges all lie inside the upload ring.
    bool in_upload_ring(const pgraph::raw::Ranges& rr) const;
    DkMemBlock upload_mem_ = nullptr;
    std::uint32_t upload_bytes_ = 0;
    std::uint64_t ring_draws_ = 0;
    // Ring bytes bind_raw() needs at most for this draw.
    static std::uint32_t raw_bytes(const pgraph::raw::Ranges& rr, bool ff, bool vp, bool in_ring);
    bool flush();
    void stamp_start();

    bool ok_ = false, fatal_ = false;
    std::string err_, dev_name_ = "deko3d", bc_status_ = "bc=0 reason=closed", ts_status_ = "ts=on unit=625/384ns (untested)";
    DkDevice dev_ = nullptr;
    DkQueue queue_ = nullptr;
    DkCmdBuf cmd_ = nullptr;
    DkMemBlock code_mem_ = nullptr, cmd_mem_ = nullptr, data_mem_ = nullptr, desc_mem_ = nullptr;
    CmdMemSlices cmd_slices_[kMaxCtx] = {{kCmdRegion, kCmdSlice, kCmdHighSlices, 0},
                                         {kCmdRegion, kCmdSlice, kCmdHighSlices, kCmdRegion},
                                         {kCmdRegion, kCmdSlice, kCmdHighSlices, 2 * kCmdRegion}};
    struct Ctx {
        DkFence fence{};
        std::uint64_t serial = 0;   // its last submit
        bool pending = false;       // submitted, fence not seen yet
    };
    Ctx ctx_[kMaxCtx];
    int nctx_ = pgraph::submit::kDefaultContexts, cur_ = 0;
    std::uint64_t completed_ = 0;
    // Waits for context i's last submit (its fence) and books its GPU time.
    bool wait_ctx(int i);
    // Submits what is recorded and waits for every context: images and descriptors may be freed or rewritten after.
    bool wait_idle();
    DkGpuAddr ts_addr(int ctx, std::uint32_t which) const;   // timestamp report 0 (start) / 1 (end) / 2.. (segments)
    // Per-pass profiling: segment-start reports per context (pass_marks_, 0 = off), each context's open segments, the
    // target of the open Pass segment (a new one starts when the target changes or other work came in between).
    static constexpr std::uint32_t kPassMarks = 1022;
    std::uint32_t pass_marks_ = 0;
    std::vector<pgraph::GpuSegMeta> segs_[kMaxCtx];
    const Img* seg_color_ = nullptr;
    const Img* seg_z_ = nullptr;
    pgraph::GpuPassStats pass_stats_;
    void gpu_mark(pgraph::GpuSeg kind, const Img* im = nullptr, const Img* z = nullptr);
    pgraph::GpuSegMeta* gpu_seg() { return pass_marks_ && !segs_[cur_].empty() ? &segs_[cur_].back() : nullptr; }
    void upload_mark() {   // back-to-back uploads: one segment
        if (pass_marks_ && (!gpu_seg() || gpu_seg()->kind != pgraph::GpuSeg::Upload)) gpu_mark(pgraph::GpuSeg::Upload);
    }
    void collect_passes(int ctx, const std::uint8_t* reports);
    std::uint32_t code_used_ = 0, data_used_ = 0, scratch_per_warp_ = 0;
    std::unordered_map<void*, std::size_t> alloc_sizes_;   // deko3d's allocations (alloc_cb / free_cb)
    std::uint64_t device_bytes_ = 0, queue_bytes_ = 0;
    DkShader vs_{}, fs_{}, ff_vs_{}, vp_vs_{}, bump_fs_{}, fsr_vs_{}, easu_fs_{}, rcas_fs_{};
    bool gpu_ff_ = true, gpu_vp_ = pgraph::raw::kDefaultGpuVp, bc_allowed_ = true, movie_allowed_ = true, aniso_title_ = true;
    // Shadow maps (stage_info.hpp): written on the render thread, read by Kelvin's decoding thread.
    std::atomic<bool> shadow_maps_{false};
    int shadow_env_ = -1;
    gfx::ShadowPcfBudget shadow_pcf_budget_;
    Img* shadow_source(const gfx::NvShadowSource& zs);
    // Movie streams: per NvTexture::movie, slots chosen by pgraph::movie::pick. Images live in movie_pool_ (bump
    // allocated, freed whole by drop_movies: when every stream went idle, or over kMovieCap).
    static constexpr std::uint64_t kMovieCap = 64ull << 20;
    struct MovieSlot {
        Img im;
        bool live = false;
        std::uint64_t hash = 0, serial = 0;
        Img up;                      // the frame upscaled with FSR1 (for up_hash), at the render target's size
        bool up_live = false;
        std::uint64_t up_hash = 0;
    };
    Img fsr_mid_{};                  // EASU output, RCAS input (one, at the size last upscaled to)
    bool fsr_mid_live_ = false;
    int movie_out_w_ = 0, movie_out_h_ = 0;   // the size of the target the current draw renders into
    Img* movie_fsr(MovieSlot& sl, const gfx::NvTexture& t);
    bool movie_image(int w, int h, Img* im);  // a sampled colour image in the movie pool, with its descriptor
    // One full-screen pass of fsr.vert + `fs` into `dst`, sampling `src` (linear clamp) with the FSR parameter block.
    void fsr_pass(Img* dst, const DkShader* fs, const Img* src, const pgraph::movie::FsrParams& p);
    struct MovieStream {
        std::array<MovieSlot, pgraph::movie::kSlots> slot{};
        std::uint64_t last_use = 0;
    };
    std::unordered_map<std::uint32_t, MovieStream> movies_;
    std::vector<Chunk> movie_pool_;
    std::uint64_t frames_ = 0, movie_bytes_ = 0;   // frames: presented (read() / present_surface())
    Img* movie_texture(const gfx::NvTexture& t);
    void drop_movies();
    void end_frame();   // a presented frame: idle movie streams retire
    pgraph::raw::BlockMemo memo_;   // blocks written in this flush's ring, at the addresses below (0: none)
    DkGpuAddr ff_addr_ = 0, vpprog_addr_ = 0, vpst_addr_ = 0;
    std::unordered_map<std::string, DkShader> spec_;   // key: the 138 constants as bytes
    std::string spec_key_;
    std::vector<Chunk> target_pool_, texture_pool_;
    std::map<std::uint64_t, Img> targets_, zetas_, mstargets_;   // key: offset << 32 | w << 16 | h (guest size)
    int samples_ = 1;              // MSAA in effect (quality_.msaa as normalised)
    struct Retired {
        DkMemBlock mem = nullptr;
        std::uint32_t desc = 0;
        bool has_desc = false;
        std::uint64_t serial = 0;   // free once completed_ reaches it
        std::int32_t tex_chunk = -1;   // textures: the range [tex_at, tex_at + tex_bytes) of texture_pool_[tex_chunk]
        std::uint32_t tex_at = 0, tex_bytes = 0;
    };
    std::vector<Retired> graveyard_;
    std::uint64_t target_budget_ = 0;   // 0: no budget
    static constexpr std::uint64_t kTargetIdleFrames = 120;
    std::unordered_map<std::uint64_t, Img> textures_;   // key: NvTexture::hash
    std::unordered_set<std::uint64_t> evicted_hashes_;   // hashes evicted (bounded), to count re-uploads
    std::uint64_t tex_retired_bytes_ = 0, tex_pool_bytes_ = 0;
    std::map<std::uint64_t, std::uint32_t> samplers_;
    std::vector<std::uint32_t> free_desc_;
    std::uint32_t next_desc_ = 1;   // image descriptor 0: the 1x1 dummy texture
    Img dummy_{};
    bool desc_dirty_ = true, recorded_ = false;
    Img* bound_color_ = nullptr;
    Img* bound_z_ = nullptr;
    gfx::NvQuality quality_;
    // Zero-copy present images (snapshot_frame), their fences and pool.
    struct PresentImg {
        Img im;
        bool live = false;
        DkFence fence{};
    };
    PresentImg pimg_[PresentSlots::kSlots];
    std::vector<Chunk> present_pool_;
    PresentSlots pslots_;
    std::atomic<bool> consumer_{false};
    std::mutex snap_mu_;   // a snapshot in progress vs set_consumer(false)
    std::uint64_t present_seq_ = 0;
    std::uint64_t submits_ = 0, tex_bytes_ = 0, tex_budget_ = kDefaultTexBudget, target_bytes_ = 0;
    std::vector<std::uint32_t> words_;
    pgraph::GpuWorkCounters work_;
    pgraph::GpuPipelineStats pstats_;
    mutable std::mutex pub_mu_;
    pgraph::GpuPipelineStats pstats_pub_;
    pgraph::GpuPassTable pass_table_;
    // Swapchain (probe NRO only).
    DkSwapchain swap_ = nullptr;
    std::array<Img, 2> swap_img_{};
    int swap_w_ = 0, swap_h_ = 0;
};

}  // namespace ngb::sw
