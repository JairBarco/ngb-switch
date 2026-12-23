// SPDX-License-Identifier: GPL-3.0-or-later
// Render-thread pipeline split (rc8, on by default; NGB_RENDER_SPLIT=0 turns it off). The render thread runs the Kelvin decoder
// (method decode, PGRAPH state, vertex gather, texture decode: "parse") and the renderer (Vulkan command recording,
// submits, the flip's snapshot: "record") one after the other. RenderSplit is an NvRenderer that Kelvin draws through
// on the parse thread: every renderer call becomes a command in a bounded, ordered single-producer/single-consumer
// queue, and a record thread replays the commands on the real renderer in the same order, so the two halves overlap
// (frame N is recorded while frame N + 1 is parsed).
//
// Identical frames. A command owns everything the renderer reads: the draw state by value (textures are immutable
// shared NvTexture objects, render-to-texture sources are surface offsets), the triangle indices, CPU-transformed
// vertices, the fixed-function and vertex-program state blocks, the vertex program words, and a copy of the guest's
// vertex attribute bytes. Those are copied on the parse thread, at the moment the renderer would have read them, so the
// record thread never reads guest memory and nothing the guest writes later can reach a queued draw. The copy keeps
// what the renderer derives from the raw pointers (VkNvRenderer packs overlapping attribute ranges, gap 256 bytes, and
// keeps each range's address modulo 4): ranges the renderer would merge are copied as one block, blocks that it would
// not merge are placed more than 256 bytes apart in ascending order, and each block keeps its low two address bits, so
// the renderer's vertex ring receives the same bytes at the same offsets.
//
// Sync points. read() (a readback the caller needs now) drains the queue first. A flip (Kelvin's present callback) is
// queued as a call that runs on the record thread after the frame's draws; flip() then waits until at most
// `frames_ahead` flips are still unrecorded (default 1: the parse may be one frame ahead, never more), which bounds the
// added latency to one frame. stop() drains and joins. The guest-visible sync points of the NV2A model (fences,
// semaphores, the flip counters, DMA_GET) are not on this path: they are the pusher's (ADR 0033), and the tap's flip
// wait still releases the producer only after the parse thread has consumed the flip, i.e. after every guest read of
// the frame.
//
// Upload ring (rc9). When the target offers one (NvRenderer::upload_ring: VkNvRenderer), a raw draw's attribute bytes and
// its triangle list are written once, on the parse thread, straight into that GPU-readable ring with the same packing
// as the copy (blocks the renderer would merge stay merged, the rest more than 256 bytes apart, the low two address
// bits kept), and the record thread's draw names them there: no second copy into the renderer's vertex and index
// rings. Ring bytes are reused only after the GPU finished the submit of the last draw that named them (the record
// thread notes the target's gpu_next() after each such draw and publishes the ring position whose submit gpu_done()
// reports). A draw that does not fit (the GPU is behind) is copied as before; the parse thread never waits for the GPU.
// With the ring the split takes Kelvin's index description (index_gen): the list is built once, into the ring.
//
// Capabilities Kelvin asks per draw (gpu_ff, gpu_vp, texture_bc, fatal) are mirrored in atomics the record thread
// refreshes after each command, so the parse thread never touches renderer state.
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "../gfx/nv_renderer.hpp"

namespace ngb::pgraph {

// The NGB_RENDER_SPLIT switch (host env, console ngb-env.txt): on by default since rc8; exactly "0" turns it off (the way
// back to parse and record on one thread).
bool render_split_from_env();

class RenderSplit final : public gfx::NvRenderer {
public:
    struct Options {
        std::size_t slots = 512;                  // queued renderer calls (rounded up to a power of two)
        // Copied attribute bytes live in one ring of this size, retired in order (a hard bound on that memory); a draw
        // with more than half of it uses a buffer of its own, counted in max_bytes.
        std::size_t arena_bytes = 4u << 20;
        // Upload ring requested from the target at start() (0, or NGB_SPLIT_RING=0: none, every draw copies as before;
        // NGB_SPLIT_RING=<n>: n MiB).
        std::size_t ring_bytes = 32u << 20;   // fight route: 16 MiB missed 10 % of draws (GPU two submits behind), 32 none
        std::uint64_t max_bytes = 32ull << 20;    // other payload bytes queued (vertices, indices, oversized draws)
        unsigned frames_ahead = 1;                // flips the parse thread may be ahead of the record thread
        std::function<void()> on_record_thread;   // runs once on the record thread before its first command (pinning)
        // Automatic fallback (rc8 default on): checked at each flip over windows of watch_ms. A window is bad when the
        // split makes things worse in it: fewer than min_fps flips per second while the record thread worked for at
        // least busy_pct of it, or the parse thread stalled on a full queue for at least stall_pct of it. The record
        // thread's work is its busy time without the presents: a present waits for the GPU (the frame's fence), so a
        // GPU-bound scene keeps the record thread "busy" all the time and slow without the split being the cause
        // (rc11 console: one such window turned the split off for the rest of the session). After bad_windows bad
        // windows in a row the split stops itself and every later call goes inline on the parse thread.
        // watch_ms 0 = never.
        std::uint32_t watch_ms = 10000;
        double min_fps = 27.0;
        unsigned busy_pct = 95, stall_pct = 20;
        unsigned bad_windows = 2;
        // The fallback is a probation, not the rest of the session: after retry_ms inline, poll() starts the split
        // again. A split that falls back again before it had healthy_windows good windows in a row doubles the next
        // inline time (up to retry_max_ms); healthy_windows good windows reset it. retry_ms 0 (NGB_SPLIT_RETRY_MS=0):
        // the fallback lasts for the session, as before.
        std::uint32_t retry_ms = 30000, retry_max_ms = 240000;
        unsigned healthy_windows = 6;
    };
    enum class Fallback : std::uint8_t { kNone, kRecordBusy, kQueueStalls };
    static const char* fallback_name(Fallback f);
    struct Counters {
        std::uint64_t cmds = 0, flips = 0, drains = 0;
        std::uint64_t depth_max = 0, bytes_max = 0;          // queue high-water marks (commands, payload bytes)
        std::uint64_t depth_sum = 0, depth_samples = 0;      // queue depth sampled at each flip post
        std::uint64_t copy_bytes = 0;                        // payload bytes copied on the parse thread
        std::uint64_t state_bytes = 0;                       // of which FF/VP state-block deltas
        std::uint64_t ring_bytes = 0, ring_misses = 0;       // bytes written into the upload ring; draws that did not fit
        // Parse thread stalls: queue full (slots or bytes), flip-ahead bound, drains (read, stop).
        std::uint64_t parse_full_waits = 0, parse_full_us = 0, parse_flip_waits = 0, parse_flip_us = 0, parse_drain_us = 0;
        // Record thread: time executing commands (wall and thread CPU; CPU is 0 without a per-thread clock), time idle.
        std::uint64_t record_busy_us = 0, record_cpu_us = 0, record_idle_us = 0;
        // Flip lag: from the parse thread posting a flip to the record thread finishing it (the latency the split adds).
        std::uint64_t lag_us_sum = 0, lag_us_max = 0;
        // The flip lag in two parts: queue wait (posted until the record thread starts the flip: the frame's draws still
        // queued) and the flip call itself (the present).
        std::uint64_t lag_queue_us_max = 0, flip_exec_us_sum = 0, flip_exec_us_max = 0;
        // The part of a flip's lag spent finishing the previous frame (its flip still running when this one was posted):
        // the latency the one-frame lookahead adds over drawing inline, where the guest would have waited for it.
        std::uint64_t lag_prev_us_sum = 0, lag_prev_us_max = 0, lag_prev_flips = 0;
        std::uint64_t ahead_max = 0;                         // most flips posted and not yet finished (frames ahead)
        std::uint64_t fallbacks = 0;                         // automatic fallbacks to inline
        Fallback fallback = Fallback::kNone;                 // why it is inline now (kNone while the split runs)
        Fallback last_fallback = Fallback::kNone;            // why it fell back the last time
        std::uint64_t restarts = 0;                          // times the split started again after a fallback
        std::uint64_t inline_us = 0;                         // time inline after automatic fallbacks (to now, if inline)
        std::uint64_t bad_windows = 0;                       // watch windows judged bad
    };

    explicit RenderSplit(gfx::NvRenderer& target) : RenderSplit(target, Options()) {}
    RenderSplit(gfx::NvRenderer& target, Options o);
    ~RenderSplit() override;
    RenderSplit(const RenderSplit&) = delete;
    RenderSplit& operator=(const RenderSplit&) = delete;

    void start();
    // Drains the queue and joins the record thread. Afterwards every call goes straight to the target on the caller's
    // thread (the split is a pass-through), so an owner may stop it and keep drawing through it.
    void stop();
    // Parse thread, before each flip: starts the split again when an automatic fallback's inline time is over. Returns
    // running(). A split stopped by its owner (stop()) stays stopped.
    bool poll();
    bool running() const { return running_.load(std::memory_order_acquire); }
    gfx::NvRenderer& target() { return *target_; }

    // Parse thread (the only producer).
    bool gpu_ff() const override { return running() ? gpu_ff_.load(std::memory_order_relaxed) : target_->gpu_ff(); }
    bool gpu_vp() const override { return running() ? gpu_vp_.load(std::memory_order_relaxed) : target_->gpu_vp(); }
    bool texture_bc() const override { return running() ? bc_.load(std::memory_order_relaxed) : target_->texture_bc(); }
    bool texture_movie() const override { return running() ? movie_.load(std::memory_order_relaxed) : target_->texture_movie(); }
    bool shadow_maps() const override { return target_->shadow_maps(); }   // an atomic on the target (thread-safe)
    bool fatal() const override { return running() ? fatal_.load(std::memory_order_relaxed) : target_->fatal(); }
    bool index_gen() const override { return running() ? ring_gen_ : target_->index_gen(); }
    void clear(const gfx::NvSurface& s, const gfx::IRect& rect, const gfx::Vec4& rgba, unsigned channel_mask) override;
    void clear_zs(const gfx::NvSurface& s, const gfx::IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) override;
    void draw(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& tris) override;
    void draw_indexed(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                      const std::vector<std::uint32_t>& idx) override;
    void draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) override;
    void draw_vp(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvVpDraw& d) override;
    void set_quality(const gfx::NvQuality& q) override;
    bool read(const gfx::NvSurface& s, gfx::Image* out) override;
    // Runs fn on the record thread after every command queued before it (in order). flip() also counts a frame and
    // then waits until at most Options::frames_ahead flips are unfinished.
    void post(std::function<void()> fn);
    void flip(std::function<void()> fn);
    // Waits until the record thread has executed everything queued.
    void drain();

    Counters counters() const;

private:
    struct Cmd;
    Cmd& begin(std::uint64_t payload_bytes);   // waits for a free slot (and byte budget), returns it
    void commit(Cmd& c, bool flip);
    void run();
    void exec(Cmd& c);
    void refresh_caps();
    void wait_tail(std::uint64_t until_tail, std::uint64_t* us);   // parse side: until tail_ >= until_tail
    // Copies the attribute bytes the renderer would read into the arena (or c.big); returns the bytes counted in
    // max_bytes (0 for the arena).
    // With the upload ring, `idx_bytes` more (4-aligned) are reserved after the attribute blocks in the same allocation;
    // *idx_at receives where (null: the bytes went to the arena or c.big, or nothing fit in the ring).
    std::uint64_t copy_attrs(const std::array<gfx::NvFfAttr, 16>& in, Cmd& c, std::size_t idx_bytes = 0,
                             std::uint32_t** idx_at = nullptr);
    std::uint8_t* arena_alloc(std::size_t n, std::uint64_t* end_pos);   // parse thread; waits for retired space
    std::uint8_t* ring_alloc(std::size_t n, std::uint64_t* end_pos);    // parse thread; null when the GPU holds it
    // The indices of a raw draw (Kelvin's list or index description) into the ring, c.idx, or c.gen (sequential).
    void place_indices(const std::vector<std::uint32_t>* idx, const gfx::NvIndexGen& gen, std::uint32_t* ring_at, Cmd& c);
    void retire_ring();   // record thread: publishes ring positions whose GPU submit completed
    // State blocks as deltas (rc8): the parse thread keeps a shadow of the block as the record thread's scratch copy
    // holds it and queues only the 16-word chunks that differ; `from_chunk`.. are compared (earlier ones are known equal).
    template <std::size_t W>
    void delta(const std::array<std::uint32_t, W>& in, std::array<std::uint32_t, W>* shadow, std::size_t first_chunk,
               std::size_t chunks, Cmd& c);

    gfx::NvRenderer* target_;
    Options opt_;
    std::unique_ptr<Cmd[]> ring_;
    std::uint64_t mask_ = 0;
    std::atomic<std::uint64_t> head_{0}, tail_{0};
    std::atomic<std::uint64_t> bytes_retired_{0};     // record thread: payload bytes of retired commands (monotonic)
    std::unique_ptr<std::uint64_t[]> arena_;          // Options::arena_bytes, 8-aligned
    std::size_t arena_size_ = 0;
    std::uint64_t arena_pos_ = 0;                     // parse thread: next free byte (monotonic)
    std::atomic<std::uint64_t> arena_retired_{0};     // record thread: bytes before this are free again
    std::atomic<std::uint32_t> head_seq_{0}, tail_seq_{0};
    std::atomic<std::uint32_t> record_waiting_{0}, parse_waiting_{0};
    std::atomic<bool> running_{false}, stop_{false};
    std::atomic<bool> gpu_ff_{false}, gpu_vp_{false}, bc_{false}, movie_{false}, fatal_{false};
    std::thread thread_;
    // Parse-thread state. The cached copies of the record thread's positions are refreshed only when they would block,
    // so the parse thread does not pull those lines off the record thread's core per command.
    std::uint64_t flips_posted_ = 0;
    // Fallback window (parse thread): its start and the counters there.
    std::int64_t win_t0_ = 0;
    std::uint64_t win_flips0_ = 0, win_busy0_ = 0, win_full0_ = 0, win_present0_ = 0;
    unsigned bad_run_ = 0, good_run_ = 0, retry_level_ = 0;
    std::int64_t retry_at_ = 0;                       // when poll() may start the split again
    void watch();
    void halt();
    std::uint64_t tail_cache_ = 0, retired_cache_ = 0, bytes_pushed_ = 0, arena_cache_ = 0;
    std::shared_ptr<const std::vector<std::uint32_t>> last_prog_;   // the last vertex program copied, by program_hash
    std::uint64_t last_prog_hash_ = 0;
    // Upload ring (parse side): the target's ring, whether Kelvin hands index descriptions, the next free byte
    // (monotonic) and the last retired position read.
    gfx::NvUploadRing uring_;
    bool ring_gen_ = false;
    std::uint64_t ring_pos_ = 0, ring_cache_ = 0;
    std::atomic<std::uint64_t> ring_retired_{0};      // record thread: ring bytes before this are free again
    // Record side: ring positions waiting for their submit, one entry per submit serial (oldest first).
    struct RingPend {
        std::uint64_t serial, end;
    };
    static constexpr std::size_t kRingPend = 64;
    std::array<RingPend, kRingPend> pend_{};
    std::size_t pend_head_ = 0, pend_n_ = 0;
    std::array<std::uint32_t, gfx::kNvFfStateWords> ff_shadow_{};
    std::array<std::uint32_t, gfx::kNvVpStateWords> vp_shadow_{};
    std::uint64_t vp_shadow_gen_ = 0;
    // Record-thread scratch draws: the state blocks as the deltas built them (equal to the shadows once applied).
    std::unique_ptr<gfx::NvFfDraw> rec_ff_;
    std::unique_ptr<gfx::NvVpDraw> rec_vp_;
    // Counters (written by one thread each, read by counters()).
    std::atomic<std::uint64_t> flips_done_{0};
    std::atomic<std::uint64_t> c_cmds_{0}, c_drains_{0}, c_depth_max_{0}, c_bytes_max_{0}, c_depth_sum_{0}, c_depth_samples_{0},
        c_copy_bytes_{0}, c_state_bytes_{0}, c_full_waits_{0}, c_full_us_{0}, c_flip_waits_{0}, c_flip_us_{0}, c_drain_us_{0},
        c_busy_us_{0}, c_cpu_us_{0}, c_idle_us_{0}, c_lag_sum_{0}, c_lag_max_{0}, c_lag_queue_max_{0}, c_flip_exec_sum_{0},
        c_flip_exec_max_{0}, c_lag_prev_sum_{0}, c_lag_prev_max_{0}, c_lag_prev_flips_{0}, c_ahead_max_{0}, c_fallbacks_{0},
        c_ring_bytes_{0}, c_ring_misses_{0};
    std::atomic<std::uint8_t> fallback_{0}, last_fallback_{0};
    // Automatic fallback in force (stop() by the owner clears it), when it began, and the closed inline time.
    std::atomic<bool> auto_inline_{false};
    std::atomic<std::int64_t> inline_t0_{0};
    std::atomic<std::uint64_t> c_restarts_{0}, c_inline_us_{0}, c_bad_windows_{0};
};

}  // namespace ngb::pgraph
