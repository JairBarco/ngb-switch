// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: Kelvin (NV2A 3D class 0x97) method decoder, first renderer slice (ADR 0025). Consumes the methods
// the NV2A puller executes (in order, on the render thread, never in the MMIO handler), keeps the PGRAPH state,
// assembles primitives, runs the transform program on the CPU and draws through an NvRenderer. Flips call the
// present callback with the current colour surface.
//
// Method numbers and field layouts: xemu hw/xbox/nv2a/nv2a_regs.h, pgraph/pgraph.c, pgraph/glsl/psh.c, psh_regs.h and
// vsh*.c at 9896f073e739 (LGPL-2.1-or-later; read for facts only, no code copied; docs/ATTRIBUTION.md). Single
// source (1); unverified on hardware (U).
//
// Handled: surface (DMA objects, format, pitch, colour/zeta offsets, clip), clears and clear rects, vertex attribute
// formats/offsets, inline arrays, DRAW_ARRAYS, ARRAY_ELEMENT16/32, immediate SET_VERTEX_DATA* and the named
// immediate attributes, transform program/constants/start/execution mode, composite matrix and viewport (fixed
// function without lighting), texture stages 0-3, register combiners and their constants, blend, colour mask,
// clip range, flips; slice 2: zeta surface, depth/stencil tests, writes and clears, culling and front face, alpha
// test, near-plane clipping (in the renderers). Everything else is counted per method and logged once (unimplemented()).
#pragma once
#include "combiner.hpp"
#include "guard_clip.hpp"
#include "nv_renderer.hpp"
#include "nv_vertex_program.hpp"
#include "transform_ab.hpp"
#include "shadow_pcf_size.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace ngb::gfx {

// Guest memory as the engine sees it: the DMA object at RAMIN offset `dma_inst`, bytes [offset, offset + len).
class NvMemory {
public:
    virtual ~NvMemory() = default;
    virtual const std::uint8_t* map(std::uint32_t dma_inst, std::uint32_t offset, std::uint32_t len) = 0;
};

struct KelvinStats {
    std::uint64_t methods = 0, kelvin_methods = 0;
    std::uint64_t draws = 0, vertices = 0, triangles = 0, clears = 0, flips = 0;
    std::uint64_t unimplemented = 0;            // method executions without a handler
    std::uint64_t skipped_prims = 0;            // points/lines (not drawn yet)
    std::uint64_t vertex_fetch_failures = 0;    // array data outside its DMA object
    std::uint64_t texture_failures = 0;         // unsupported format or unmapped data
    std::uint64_t window_clip_splits = 0;       // extra per-rectangle draws issued for multi-rectangle or exclusive window clips
    std::uint64_t guard_clipped = 0;            // NGB_PGRAPH_GUARD_CLIP: triangles clipped (or dropped) to the guard band
    std::uint64_t unsupported_features = 0;     // FF lighting/texgen, texture modes, invalid combiner settings
    std::uint64_t shadow_stages = 0;            // texture stages bound to a real shadow map (GPU_SPIKES attribution)
    std::uint64_t shadow_pcf_small = 0;         // G5a NGB_PGRAPH_SHADOW_PCF_MIN_PX: shadow draws taken to one compare
    std::uint64_t tex_cpu_dxt = 0;              // DXT textures decoded to RGBA on the CPU (the renderer has no BC): 4-8x the bytes
    // Render-thread time (steady clock): vertex fetch + CPU transform, draw-state build (textures, combiners), and
    // the renderer's draw call. Measures whether moving vertex programs to the GPU pays (slice 2 item 7).
    std::uint64_t transform_ns = 0, state_ns = 0, renderer_ns = 0;
    // Texture re-hash (PERF-17): source bytes actually hashed, hash calls, bytes a same-frame repeat of the same guest
    // range did not hash again (a second key, e.g. another sampler format, over the same bytes), and render-thread time.
    std::uint64_t tex_hash_bytes = 0, tex_hash_calls = 0, tex_hash_dup_bytes = 0, tex_hash_ns = 0;
    // CPU decodes (texture cache misses: every level, render-thread time) and movie frames (rc11, NvTexture::movie):
    // frames copied as they are (no hash, no decode), their time, guest buffers promoted to movie streams.
    std::uint64_t tex_decode_ns = 0, tex_decode_calls = 0, movie_frames = 0, movie_copy_ns = 0, movie_streams = 0;
    // Texture stages decoded, by the title's own max anisotropy (SET_TEXTURE_CONTROL0 LOG_MAX_ANISO: 1x, 2x, 4x, 8x), and
    // how many of them filter trilinearly (linear min, linear between levels): does the title ask for anisotropy itself?
    std::uint64_t tex_title_aniso[4] = {0, 0, 0, 0}, tex_trilinear = 0;
    std::uint64_t tex_minf[8] = {0, 0, 0, 0, 0, 0, 0, 0};   // stages by SET_TEXTURE_FILTER MIN (0-7)
    // Draw kinds (local triage, counts only): transform program vs fixed function, FF with lighting, fog.
    std::uint64_t draws_vp = 0, draws_ff = 0, draws_ff_lit = 0;
    std::uint64_t draws_ff_gpu = 0;         // fixed-function draws transformed by the renderer's FF vertex shader (ADR 0028)
    std::uint64_t ff_gpu_attr_bytes = 0;    // raw attribute bytes handed to it
    std::uint64_t draws_vp_gpu = 0;         // transform-program draws run by the renderer's VP shader (ADR 0028 amendment 4)
    std::uint64_t vp_gpu_vertices = 0;      // their vertices (the CPU interpreter's share is VpStats::vertices)
    std::uint64_t draws_fog = 0;            // fog enabled
    std::uint64_t draws_fog_final = 0;      // the final combiner reads the fog register
    std::uint64_t draws_fogged_out = 0;     // fog enabled and every vertex's fog factor below 1/64 (all fog colour)
    std::uint64_t draws_bad_attr = 0;       // an enabled vertex attribute of a type that is not decoded
    std::array<std::uint64_t, 8> fog_mode_draws{};  // linear, exp, exp2, exp_abs, exp2_abs, linear_abs, other
    std::array<std::uint64_t, 8> fog_gen_draws{};   // SET_FOG_GEN_MODE 0..6, 7 = other
    // Render to texture (RENDERER.md §10): texture stages served by the renderer's image of a render target, render
    // targets dropped because the CPU rewrote their memory, and stages that matched a render target but could not use
    // it (texel size differs, or it is the surface being drawn).
    std::uint64_t rtt_hits = 0, rtt_cpu_writes = 0, rtt_rejects = 0;
};

class Kelvin {
public:
    using Log = std::function<void(const std::string&)>;
    using Present = std::function<void(const NvSurface&)>;

    Kelvin(NvRenderer& r, NvMemory* mem) : r_(&r), mem_(mem), shadow_policy_(shadow_policy_from_env()) { reset(); }
    // Shadow-map stages (texture shader mode 2, PROJECT3D, over a depth texture format 0x2A-0x31): the hardware
    // compares the projected depth r/q with the depth texel (SET_SHADOW_DEPTH_FUNC; docs/architecture/RENDERER.md
    // "Shadow maps"). Legacy: such a stage samples (0, 0, 0, 1) as every undecoded texture does (the rc6 image). Lit
    // ("simple shadows", Shadows off): it samples (1, 1, 1, 1), i.e. every compare passes. Map (Shadows on, or
    // NGB_PGRAPH_SHADOWS=map): the stage compares with the renderer's own image of the zeta buffer the
    // title drew the map into (NvTexMode::Shadow), with hardware-style 2x2 PCF when the stage filters linearly, and
    // polygon offset is applied; a stage whose zeta buffer is unknown reads lit.
    // Auto (no NGB_PGRAPH_SHADOWS): Map while the renderer's shadow_maps() is true (Settings > Shadows on), else Lit.
    enum class ShadowPolicy : std::uint8_t { Legacy, Lit, Map, Auto };
    static ShadowPolicy shadow_policy_from_env();
    void set_shadow_policy(ShadowPolicy p) { shadow_policy_ = p; }
    ShadowPolicy shadow_policy() const { return shadow_policy_; }
    // The policy in force for the next draw (Auto resolved through the renderer).
    ShadowPolicy effective_shadow_policy() const {
        return shadow_policy_ != ShadowPolicy::Auto ? shadow_policy_ : r_->shadow_maps() ? ShadowPolicy::Map : ShadowPolicy::Lit;
    }
    // Replaces the renderer between methods (R-06 fallback to the CPU renderer). Decoded state is kept; the new renderer
    // starts with empty surfaces, so the picture is complete again after the title's next full clear.
    void set_renderer(NvRenderer& r) {
        r_ = &r;
        clear_tex_cache();   // entries may hold BC blocks the new renderer does not sample (MEM-7)
    }
    void reset();
    void set_log(Log l) { log_ = std::move(l); }
    void set_present(Present p) { present_ = std::move(p); }
    // Logs a one-line summary of the first n draws (local triage; the lines describe guest state, keep them local).
    void set_trace_draws(int n) { trace_draws_ = n; }
    // State only (local triage): methods keep the decoded state (DMA objects, programs, constants, textures set up
    // early), but draws, clears and flips reach no renderer. Lets a harness start drawing late in a run without missing
    // state set at boot.
    void set_state_only(bool on) { state_only_ = on; }
    // Frame capture (Settings > Lab "Capture next frame", RENDERER.md "Frame capture"): the Kelvin methods that rebuild
    // this decoder's state in a fresh Kelvin, in an order that gives the same decoded state: the last value of every
    // state method (no draws, clears, flips, semaphores, immediate vertices), the window clips, the current values of
    // attributes 1-15, the transform program and constants as they are now, then the program/constant cursors.
    // Cost while not capturing: one store per Kelvin method (raw_).
    void capture_state(std::vector<std::pair<std::uint32_t, std::uint32_t>>* out) const;

    // One executed method. grclass is the class bound to the subchannel (0x97 = Kelvin); other classes are counted.
    void method(std::uint32_t grclass, std::uint32_t method, std::uint32_t param);
    // rc8: a span of consecutive Kelvin items ({method, param, class} words, `n` items from `items`) that one specialised
    // loop can take: repeats of one index or inline-array method (ARRAY_ELEMENT16/32, INLINE_ARRAY) or a run inside the
    // transform-program or transform-constant window (most of a draw's push-buffer words). Same effect and counters as
    // one method() per item. Returns how many items it took: 0 when the first one is not such a method, the span is a
    // single item, or a list would pass its cap (the caller then calls method(), which counts the truncation).
    std::size_t method_span(const std::uint32_t* items, std::size_t n);
    static bool may_span(std::uint32_t cls, std::uint32_t m) {
        return cls == 0x97 && (m == 0x1800 || m == 0x1808 || m == 0x1818 || (m >= 0x0B00 && m < 0x0C00 && (m & 3) == 0));
    }

    const KelvinStats& stats() const { return st_; }
    // Per (class << 16 | method) execution counts of methods without a handler.
    const std::map<std::uint32_t, std::uint64_t>& unimplemented() const { return unimpl_; }
    // Per unsupported feature (string literal) the number of uses.
    const std::unordered_map<const char*, std::uint64_t>& features() const { return features_; }
    NvSurface surface() const;
    const VpStats& vp_stats() const { return vps_; }
    // Compact census of what the title asked for and we do not model (diag UNSUPPORTED line): "fmt:2e*120 mode:2*30", empty
    // when nothing. Texture formats we cannot decode, texture shader modes other than none/project2d/passthru.
    std::string unsupported_census() const {
        std::string o;
        char b[40];
        for (std::size_t i = 0; i < unknown_tex_fmt_.size(); ++i)
            if (unknown_tex_fmt_[i]) { std::snprintf(b, sizeof b, "%sfmt:%02zx*%llu", o.empty() ? "" : " ", i, (unsigned long long)unknown_tex_fmt_[i]); o += b; }
        for (std::size_t i = 0; i < unsupported_shader_mode_.size(); ++i)
            if (unsupported_shader_mode_[i]) { std::snprintf(b, sizeof b, "%smode:%zu*%llu", o.empty() ? "" : " ", i, (unsigned long long)unsupported_shader_mode_[i]); o += b; }
        if (shadow_lit_) { std::snprintf(b, sizeof b, "%sshadow_lit*%llu", o.empty() ? "" : " ", (unsigned long long)shadow_lit_); o += b; }
        if (shadow_map_) { std::snprintf(b, sizeof b, "%sshadow_map*%llu", o.empty() ? "" : " ", (unsigned long long)shadow_map_); o += b; }
        if (bump_stages_) { std::snprintf(b, sizeof b, "%sbump*%llu", o.empty() ? "" : " ", (unsigned long long)bump_stages_); o += b; }
        if (shadow_miss_) { std::snprintf(b, sizeof b, "%sshadow_miss*%llu", o.empty() ? "" : " ", (unsigned long long)shadow_miss_); o += b; }
        return o;
    }

    // Decoded register-combiner state (exposed for tests).
    const CombinerConfig& combiner_config();

private:
    // ADR 0041 dirty bit: combiner_config() rebuilds only after a method changed one of its inputs (combiner words,
    // factors, final combiner, control) or after a reset; each rebuild bumps comb_gen_ (NvDrawState::combiner_gen).
    CombinerConfig build_combiner(bool* ok);
    bool comb_dirty_ = true, comb_ok_ = true;
    std::uint64_t comb_gen_ = 0;
    CombinerConfig comb_cache_;
    struct Attr {
        unsigned type = 2, count = 0, stride = 0;
        std::uint32_t offset = 0;
        bool dma_b = false;
        Vec4f inline_value{0, 0, 0, 1};
    };
    struct Tex {
        std::uint32_t offset = 0, format = 0, address = 0, control0 = 0, control1 = 0, filter = 0, rect = 0, border = 0, palette = 0;
        float bump_mat[4] = {0, 0, 0, 0};   // m00 m01 m10 m11: SET_TEXTURE_SET_BUMP_ENV_MAT (+0x28..+0x34, sent as m00 m01 m11 m10), SCALE (+0x38), OFFSET (+0x3C)
        float bump_scale = 0, bump_offset = 0;
    };

    void unhandled(std::uint32_t key);
    void feature(const char* what);
    void draw_end();
    void count_draw_kind(const std::vector<NvVertex>& v, const CombinerConfig& cfg);
    // GPU fixed-function and vertex-program paths (ADR 0028): fills the attribute streams `attr` and the vertex count
    // for the draw's vertices (`vid` receives each position's vertex, empty for an inline array or when `contiguous` says
    // the indices are consecutive; with `vid` null nothing is rebased and `base` receives the span's first guest index).
    // False (the CPU path draws instead) when an attribute cannot be read in place.
    bool ff_gpu_prepare(std::size_t n, const std::vector<std::uint32_t>* gidx, bool contiguous,
                        std::vector<std::uint32_t>* vid, std::array<NvFfAttr, 16>* attr, std::uint32_t* vertices,
                        std::uint32_t* base);
    // rc8 draw-state diffing: the FF state block in groups (word ranges of kNvFfStateWords); ff_gpu_state rewrites only
    // the groups a method touched since the last FF draw (ff_dirty_), the rest of ff_scratch_.state is still current.
    enum : unsigned { kFfMisc = 1, kFfConst = 2, kFfAttr = 4, kFfMv = 8, kFfInvMv = 16, kFfTexMat = 32, kFfTexgen = 64,
                      kFfLights = 128, kFfAll = 255 };
    void ff_gpu_state(NvFfDraw* d, unsigned groups = kFfAll) const;
    void ff_gpu_state_diffed(NvFfDraw* d);
    void ff_const_written(unsigned index) {
        if (index < 4) ff_dirty_ |= kFfConst;
        else if (index == 59) ff_dirty_ |= kFfMisc;
    }
    unsigned ff_dirty_ = kFfAll;
    void vp_gpu_state(NvVpDraw* d);
    bool fetch_array_vertex(std::uint32_t index, std::array<Vec4f, kVpInputs>* in);
    void finish_immediate_vertex();
    bool batch_room(std::size_t after);
    void transform(const std::array<Vec4f, kVpInputs>& in, NvVertex* out);
    // G5a: true when the draw has a shadow-map stage and its estimated screen box is under shadow_pcf_min_px_.
    bool shadow_draw_small(const NvDrawState& ds, bool on_gpu, const std::vector<NvVertex>& v,
                           const std::vector<std::uint32_t>* garr, std::size_t n);
    const NvDrawState& draw_state();   // fills ds_ (valid until the next draw)
    NvDrawState ds_;
    static void window_clip_regions(const IRect& base, const std::vector<IRect>& rs, bool exclusive, std::vector<IRect>* out);
    std::vector<IRect> clip_regions_;   // disjoint window-clip rectangles of the draw being built (empty: d.scissor alone)
    NvTexStage texture_stage(int i, unsigned mode);
    void sampler_params(const Tex& t, NvTexStage* st);
    void clear_surface(std::uint32_t param);
    // Render to texture: every surface drawn or cleared is remembered by the address of its first byte, with a sparse
    // hash of the guest bytes there. The renderer's image never goes back to guest memory, so those bytes only change
    // when the CPU (or a DMA engine) writes them: then the entry is dropped and the texture decodes from memory again.
    // A write-back for CPU reads (guest_dirty) needs a read fault on those pages, which the runtime does not offer yet.
    struct RtEntry {
        NvSurface s;
        std::uint32_t len = 0;         // pitch * height
        std::uint32_t pitch = 0;
        int layout = 0;                // colour layout class of the surface format (kelvin.cpp)
        bool swizzled = false;         // SET_SURFACE_FORMAT type 2
        std::uint64_t guest_hash = 0;  // sparse hash of the guest bytes when last drawn
        std::uint64_t drawn = 0, checked = 0;  // frame stamps (flips + 1)
        bool guest_dirty = false;      // drawn on the GPU since the guest bytes were last current
    };
    std::unordered_map<const std::uint8_t*, RtEntry> rts_;
    static constexpr std::size_t kRtMax = 64;
    void note_render_target();
    bool rt_stage(std::uint32_t dma, std::uint32_t offset, unsigned fmt, bool linear, int pitch, int w, int h,
                  NvTexStage* st);

    NvRenderer* r_;
    NvMemory* mem_;
    Log log_;
    Present present_;
    int trace_draws_ = 0;
    // NGB_PGRAPH_GUARD_CLIP=<G> (guard_clip.hpp, opt-in diagnostic): every draw is transformed on the CPU and its
    // in-front triangles beyond |xy/w| > G are clipped before the renderer sees them. 0: off (the default).
    float guard_clip_ = guard_clip_from_env();
    bool state_only_ = false;
    KelvinStats st_;
    VpStats vps_;
    // R4 transform A/B (transform_ab.hpp, opt-in): NGB_PGRAPH_CPU_SKIN and NGB_PGRAPH_W_MIN, read once.
    bool cpu_skin_ = cpu_skin_from_env();
    float w_min_ = w_min_from_env();
    // G5a (shadow_pcf_size.hpp, opt-in): NGB_PGRAPH_SHADOW_PCF_MIN_PX, read once; 0 = off. pcf_ds_ holds the marked copy.
    double shadow_pcf_min_px_ = shadow_pcf_min_px_from_env();
    NvDrawState pcf_ds_;
    std::map<std::uint32_t, std::uint64_t> unimpl_;
    // Keyed by the string literal's address: a hot draw path calls feature() per draw, so no std::string is built.
    std::unordered_map<const char*, std::uint64_t> features_;
    std::array<std::uint64_t, 256> unknown_tex_fmt_{};
    std::array<std::uint64_t, 32> unsupported_shader_mode_{};
    std::uint64_t bump_stages_ = 0;   // bump-env stages drawn (NGB_PGRAPH_BUMPMAP=1), in the census
    ShadowPolicy shadow_policy_ = ShadowPolicy::Legacy;
    std::uint64_t shadow_lit_ = 0;   // shadow-map stages drawn lit (NGB_PGRAPH_SHADOWS=lit), also in the census
    // Map policy: stages compared with a zeta buffer, and stages whose depth texture matched no zeta buffer drawn
    // here (or one the stage cannot read: float depth, another depth width, the zeta being drawn): those read lit.
    std::uint64_t shadow_map_ = 0, shadow_miss_ = 0;
    std::uint8_t shadow_func_ = 0;   // SET_SHADOW_DEPTH_FUNC (low 3 bits, NvCompare order); 0 = never after reset
    bool poly_fill_ = false;         // SET_POLY_OFFSET_FILL_ENABLE / SCALE / BIAS (applied with Map only)
    float poly_scale_ = 0.0f, poly_bias_ = 0.0f;
    int shadow_log_ = 0;             // NGB_PGRAPH_SHADOW_LOG=1: the first distinct shadow stages and passes, logged
    // Zeta buffers drawn or cleared (Map policy only), by the host address of their first byte: a depth texture over
    // that address is the renderer's image of the buffer. zdiv: the clip max the buffer was drawn with (depth / zdiv).
    struct ZetaEntry {
        NvSurface s;
        float zdiv = 16777215.0f;
        std::uint64_t drawn = 0;
    };
    std::unordered_map<const std::uint8_t*, ZetaEntry> zts_;
    void note_zeta(bool draw);
    bool shadow_stage(const Tex& t, unsigned fmt, bool linear, NvTexStage* st);
    std::vector<NvVertex> v_scratch_;                  // draw_end() scratch, kept to avoid per-draw allocations
    std::vector<std::uint32_t> idx_scratch_, gidx_scratch_, vid_scratch_;
    NvFfDraw ff_scratch_;
    NvVpDraw vp_scratch_;
    // GPU vertex programs (ADR 0028 amendment 4): dirty bits for the program words and the transform constants, the
    // program's hash and the constants' generation handed to the renderer (NvVpDraw).
    bool vp_prog_dirty_ = true, vp_const_dirty_ = true;
    std::uint64_t vp_prog_hash_ = 0, vp_const_gen_ = 0;

    // Context DMA objects (RAMIN instance offsets).
    std::uint32_t dma_a_ = 0, dma_b_ = 0, dma_color_ = 0, dma_zeta_ = 0, dma_vtx_a_ = 0, dma_vtx_b_ = 0;
    // Surface.
    std::uint32_t clip_h_ = 0, clip_v_ = 0, surf_format_ = 0, surf_pitch_ = 0, color_offset_ = 0, zeta_offset_ = 0;
    // Clear.
    std::uint32_t clear_color_ = 0, clear_zs_ = 0, clear_rect_h_ = 0, clear_rect_v_ = 0;
    // Pixel pipeline.
    NvBlend blend_;
    std::uint32_t color_mask_ = 0x01010101, fog_color_ = 0;
    std::array<std::uint32_t, 8> color_icw_{}, color_ocw_{}, alpha_icw_{}, alpha_ocw_{}, factor0_{}, factor1_{};
    std::uint32_t final_cw0_ = 0, final_cw1_ = 0, spec_fog_factor_[2] = {0, 0}, combiner_ctl_ = 1, stage_program_ = 0;
    std::uint32_t other_stage_input_ = 0;   // SET_SHADER_OTHER_STAGE_INPUT: stage 2's source in bits 16-19, stage 3's in 20-23
    // SZ_G8B8 decoded and modes 6/7 drawn as bump-env stages (on since rc11, GFX-RC11-1). NGB_PGRAPH_BUMPMAP=0:
    // undecoded / project2d, the rc10 image. Read once.
    static bool bumpmap_enabled();
    std::array<Tex, 4> tex_{};
    // dma, offset, format, control1 (pitch), rect, palette
    using TexKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
    struct TexEntry {
        std::shared_ptr<NvTexture> tex;
        std::uint64_t src_hash = 0, frame = 0;
        // Movie detection (rc11): revalidations that found new bytes, each within kMovieWindow flips of the one before,
        // and the flip of the last one.
        unsigned changes = 0;
        std::uint64_t changed_at = 0;
    };
    static constexpr std::size_t kTexCacheMax = 2048;
    std::map<TexKey, TexEntry> tex_cache_;
    // rc8: the entry each texture stage found last (its key and iterator), so a stage whose registers did not change
    // since the previous draw skips the map search. A std::map iterator stays valid until its entry is erased, which
    // only clear_tex_cache() does (the epoch then voids every memo).
    struct TexMemo {
        TexKey key{};
        std::map<TexKey, TexEntry>::iterator it{};
        std::uint64_t epoch = 0;   // 0: never set
    };
    std::array<TexMemo, 4> tex_memo_{};
    std::uint64_t tex_cache_epoch_ = 1;
    void clear_tex_cache() {
        tex_cache_.clear();
        movies_.clear();
        ++tex_cache_epoch_;
    }
    // Movie frames (rc11): a linear A8R8G8B8 (0x12) key whose bytes changed kMoviePromote times, each within
    // kMovieWindow flips of the previous change, is a buffer the guest keeps rewriting (the SFD decoder's output). With
    // a renderer that takes movie frames it leaves the cache: from then on its bytes are copied as they are once per
    // frame (no hash, no decode) into a pooled NvTexture of the stream. Same frame contract as the cache (the bytes at
    // the first use in a frame).
    static constexpr unsigned kMoviePromote = 3;
    static constexpr std::uint64_t kMovieWindow = 60;
    static constexpr std::size_t kMovieMax = 4;   // streams; one not drawn for kMovieWindow flips goes at the next promotion
    struct Movie {
        std::uint32_t id = 0;
        std::uint64_t frame = 0;   // st_.flips of `cur` (set at promotion: movie_frame follows it)
        std::shared_ptr<NvTexture> cur;
        std::array<std::shared_ptr<NvTexture>, 4> pool{};
    };
    std::map<TexKey, Movie> movies_;
    std::uint32_t next_movie_id_ = 0;
    std::uint64_t movie_seq_ = 0;
    std::shared_ptr<NvTexture> movie_frame(Movie& m, const std::uint8_t* src, int w, int h, int pitch);
    void promote_movie(std::map<TexKey, TexEntry>::iterator ce);
    // Hashes taken in the current frame by guest range (source, bytes, palette): a second key over the same bytes in
    // the same frame reuses it, which is the frame contract above (a write within a frame is seen from the next one).
    struct RangeHash { const std::uint8_t* src; std::size_t bytes; const std::uint8_t* pal; std::size_t pal_n; std::uint64_t h; };
    std::vector<RangeHash> frame_hashes_;
    std::uint64_t frame_hashes_flip_ = 0;
    bool lighting_ = false, specular_ = false;
    // Depth/stencil, culling, alpha test (ADR 0025 slice 2).
    NvDepthStencil zs_;
    NvRaster raster_;
    NvAlphaTest alpha_;
    std::uint32_t control0_ = 0;
    std::uint32_t window_clip_type_ = 0;
    // Fixed-function transform state (slice 2b): matrices as the methods send them (16 floats, the output component
    // j is dot(input, m[4j..4j+3]), as for the composite matrix), texgen, texture matrices, fog.
    std::array<std::array<float, 16>, 4> mv_{}, inv_mv_{}, tex_mat_{};
    std::array<bool, 4> tex_mat_enable_{};
    std::array<std::array<std::uint32_t, 4>, 4> texgen_mode_{};   // [stage][S, T, R, Q] method values
    std::array<std::array<Vec4f, 4>, 4> tex_plane_{};             // [stage][S, T, R, Q]
    bool fog_enable_ = false, normalization_ = false, flat_shade_ = false;
    std::uint32_t fog_mode_ = 0x2601, fog_gen_ = 0, light_control_ = 0, skin_mode_ = 0;
    std::array<float, 3> fog_params_{};
    Vec4f fog_plane_{};
    // Fixed-function lighting (xemu vsh-ff.c, (1)): material and light state as the methods carry it (floats).
    struct Light {
        std::array<float, 3> amb{}, dif{}, spc{}, half{}, dir{}, pos{}, atten{};
        std::array<float, 3> bamb{}, bdif{}, bspc{};   // back-face colours (two-sided lighting)
        std::array<float, 3> falloff{0.0f, -0.494592f, 1.494592f};   // xemu's reset values (U)
        std::array<float, 4> spot_dir{};
        float range = 0;
    };
    std::array<Light, 8> lights_{};
    std::uint32_t light_mask_ = 0, color_material_ = 0, texgen_view_ = 0;
    bool two_side_ = false;
    std::array<float, 3> material_emission_{}, scene_ambient_{};
    float material_alpha_ = 0;
    std::array<float, 4> eye_position_{};
    std::array<float, 7> specular_params_{0.0f, -0.494592f, 1.494592f, 0, 0, 0, 0};
    // Two-sided lighting (Q-06): back scene ambient, back material, back specular parameters (SET_SPECULAR_PARAMS_BACK).
    std::array<float, 3> back_material_emission_{}, back_scene_ambient_{};
    float back_material_alpha_ = 0;
    std::array<float, 3> specular_params_back_{0.0f, -0.494592f, 1.494592f};
    Vec4f last_b0_{0, 0, 0, 1}, last_b1_{0, 0, 0, 1};   // back colours of the vertex transform() produced last
    std::vector<std::array<float, 8>> back_scratch_;     // per vertex of a draw: back v0 then v1 (two-sided only)
    std::vector<std::int32_t> back_dup_;                 // vertex -> its back-coloured copy, or -1
    bool light_method(std::uint32_t m, std::uint32_t p);
    void ff_lighting(const std::array<Vec4f, kVpInputs>& in, const Vec4f& tp, const Vec4f& tn, VpOutputs* o);
    void ff_transform(const std::array<Vec4f, kVpInputs>& in, VpOutputs* o);
    float fog_factor(float distance) const;
    std::array<std::uint32_t, 8> window_clip_h_{}, window_clip_v_{};
    // Frame capture: the last parameter written to each Kelvin method (index method / 4) and whether it was written.
    std::array<std::uint32_t, 0x800> raw_{};
    std::array<std::uint8_t, 0x800> raw_set_{};
    // Vertex pipeline.
    std::array<Attr, 16> attr_{};
    std::array<std::array<std::uint32_t, 4>, kVpMaxInstructions> program_{};
    std::array<Vec4f, kVpConstants> consts_{};
    unsigned prog_load_ = 0, const_load_ = 0, prog_start_ = 0, exec_mode_ = 0;
    float clip_min_ = 0, clip_max_ = 16777215.0f;
    // Primitive assembly.
    unsigned prim_ = 0;  // 0 = outside begin/end
    std::vector<std::uint32_t> inline_array_, elements_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges_;  // DRAW_ARRAYS start, count
    std::size_t range_vertices_ = 0;                                // sum of the counts in ranges_
    static constexpr std::size_t kMaxBatch = std::size_t(1) << 20;   // per list, per BEGIN/END (guest-controlled)
    std::vector<std::array<Vec4f, kVpInputs>> immediate_;
};

// Packs an ARGB8 word into a Vec4 (r, g, b, a in [0, 1]).
Vec4 nv_argb(std::uint32_t c);

}  // namespace ngb::gfx
