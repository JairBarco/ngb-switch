// SPDX-License-Identifier: GPL-3.0-or-later
// Render-thread pipeline split (rc8, NGB_RENDER_SPLIT=1, off by default). The render thread runs the Kelvin decoder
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

// The NGB_RENDER_SPLIT switch: exactly "1" turns the split on (host env, console ngb-env.txt); anything else is off.
bool render_split_from_env();

class RenderSplit final : public gfx::NvRenderer {
public:
    struct Options {
        std::size_t slots = 512;                  // queued renderer calls (rounded up to a power of two)
        // Copied attribute bytes live in one ring of this size, retired in order (a hard bound on that memory); a draw
        // with more than half of it uses a buffer of its own, counted in max_bytes.
        std::size_t arena_bytes = 16u << 20;
        std::uint64_t max_bytes = 32ull << 20;    // other payload bytes queued (vertices, indices, oversized draws)
        unsigned frames_ahead = 1;                // flips the parse thread may be ahead of the record thread
        std::function<void()> on_record_thread;   // runs once on the record thread before its first command (pinning)
    };
    struct Counters {
        std::uint64_t cmds = 0, flips = 0, drains = 0;
        std::uint64_t depth_max = 0, bytes_max = 0;          // queue high-water marks (commands, payload bytes)
        std::uint64_t depth_sum = 0, depth_samples = 0;      // queue depth sampled at each flip post
        std::uint64_t copy_bytes = 0;                        // payload bytes copied on the parse thread
        // Parse thread stalls: queue full (slots or bytes), flip-ahead bound, drains (read, stop).
        std::uint64_t parse_full_waits = 0, parse_full_us = 0, parse_flip_waits = 0, parse_flip_us = 0, parse_drain_us = 0;
        // Record thread: time executing commands (wall and thread CPU; CPU is 0 without a per-thread clock), time idle.
        std::uint64_t record_busy_us = 0, record_cpu_us = 0, record_idle_us = 0;
        // Flip lag: from the parse thread posting a flip to the record thread finishing it (the latency the split adds).
        std::uint64_t lag_us_sum = 0, lag_us_max = 0;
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
    bool running() const { return running_.load(std::memory_order_acquire); }
    gfx::NvRenderer& target() { return *target_; }

    // Parse thread (the only producer).
    bool gpu_ff() const override { return running() ? gpu_ff_.load(std::memory_order_relaxed) : target_->gpu_ff(); }
    bool gpu_vp() const override { return running() ? gpu_vp_.load(std::memory_order_relaxed) : target_->gpu_vp(); }
    bool texture_bc() const override { return running() ? bc_.load(std::memory_order_relaxed) : target_->texture_bc(); }
    bool fatal() const override { return running() ? fatal_.load(std::memory_order_relaxed) : target_->fatal(); }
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
    std::uint64_t copy_attrs(const std::array<gfx::NvFfAttr, 16>& in, std::array<gfx::NvFfAttr, 16>* out, Cmd& c);
    std::uint8_t* arena_alloc(std::size_t n, std::uint64_t* end_pos);   // parse thread; waits for retired space

    gfx::NvRenderer* target_;
    Options opt_;
    std::unique_ptr<Cmd[]> ring_;
    std::uint64_t mask_ = 0;
    std::atomic<std::uint64_t> head_{0}, tail_{0};
    std::atomic<std::uint64_t> queued_bytes_{0};
    std::unique_ptr<std::uint64_t[]> arena_;          // Options::arena_bytes, 8-aligned
    std::size_t arena_size_ = 0;
    std::uint64_t arena_pos_ = 0;                     // parse thread: next free byte (monotonic)
    std::atomic<std::uint64_t> arena_retired_{0};     // record thread: bytes before this are free again
    std::atomic<std::uint32_t> head_seq_{0}, tail_seq_{0};
    std::atomic<std::uint32_t> record_waiting_{0}, parse_waiting_{0};
    std::atomic<bool> running_{false}, stop_{false};
    std::atomic<bool> gpu_ff_{false}, gpu_vp_{false}, bc_{false}, fatal_{false};
    std::thread thread_;
    // Parse-thread state.
    std::uint64_t flips_posted_ = 0;
    std::shared_ptr<const std::vector<std::uint32_t>> last_prog_;   // the last vertex program copied, by program_hash
    std::uint64_t last_prog_hash_ = 0;
    // Counters (written by one thread each, read by counters()).
    std::atomic<std::uint64_t> flips_done_{0};
    std::atomic<std::uint64_t> c_cmds_{0}, c_drains_{0}, c_depth_max_{0}, c_bytes_max_{0}, c_depth_sum_{0}, c_depth_samples_{0},
        c_copy_bytes_{0}, c_full_waits_{0}, c_full_us_{0}, c_flip_waits_{0}, c_flip_us_{0}, c_drain_us_{0}, c_busy_us_{0},
        c_cpu_us_{0}, c_idle_us_{0}, c_lag_sum_{0}, c_lag_max_{0};
};

}  // namespace ngb::pgraph
