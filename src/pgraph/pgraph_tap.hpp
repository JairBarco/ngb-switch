// SPDX-License-Identifier: GPL-3.0-or-later
// Bridge from the NV2A puller to the renderer (ADR 0025). The puller runs inside the MMIO write handler (fault-handler
// context, RENDERER.md §18.3), so method() only copies the method into a preallocated single-producer/single-consumer
// ring: no allocation, no locks, no Vulkan. A render thread started by start() pops the methods and hands them to a
// Consumer (the Kelvin decoder plus a renderer). Guest memory for vertex arrays and textures is read on the render
// thread through Nv2a::dma_map().
//
// Ring full: backpressure. The producer waits for the render thread as long as the render thread makes progress (the
// guest runs at the renderer's speed, as a console's pusher stalls on a full FIFO); it drops (counted as
// `dropped`) only when the render thread made no progress for Options::stall_ms, i.e. it is hung, and then drops
// without waiting until the ring has room again, so a hung render thread costs the guest one bounded wait. Progress is
// a slot released or a heartbeat: the consumer beats once per method it decodes, so a render thread that is slow (a
// long batch waiting on the GPU) never counts as hung; only one that stops decoding does (a deadlock, a lost device
// that never returns). stall_ms is above the renderer's 5 s fence timeout, after which a lost device fails fast.
// The render thread pops methods in batches (Consumer::batch), copying up to kBatch records out of the ring before
// it releases their slots, so the producer refills while the batch is decoded.
// Flip (FLIP_INCREMENT_WRITE): the producer waits until the render thread has consumed everything up to it, bounded by
// Options::flip_wait_ms, so data read from guest RAM is at most one frame old.
// Async pusher (ADR 0033): the producer is the NV2A pusher thread. It calls reserve() before each chunk, outside the
// device lock, so method() finds room and never blocks while the lock is held; with set_deferred_flip(true) the flip
// wait moves out of method() into after_flip(), also outside the lock. Both watch the pusher's cancel flag.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>

#include "../devices/nv2a.hpp"
#include "../gfx/kelvin.hpp"
#include "../gfx/under30.hpp"

namespace ngb::pgraph {

// Harness only (tools/host-boot --load render/gpu, --flip-log): called on the render thread after it decoded a batch that
// ends with a flip, inside the busy time and before the producer's flip wait is released, so a sleep there stands in
// for a slower render thread or a GPU fence wait. nullptr (the default, and always on the console): nothing is called.
using FlipProbe = void (*)();
void set_flip_probe(FlipProbe p);

class PgraphTap final : public dev::MethodTap {
public:
    class Consumer {
    public:
        virtual ~Consumer() = default;
        virtual void method(std::uint32_t grclass, std::uint32_t method, std::uint32_t param) = 0;
        // A run of methods in order (at most kBatch; a flip is always the last one of its batch). The default calls
        // method() for each; consumers take their locks once per batch instead of once per method.
        struct Item {
            std::uint32_t method, param, cls;
        };
        virtual void batch(const Item* m, std::size_t n) {
            for (std::size_t i = 0; i < n; ++i) {
                method(m[i].cls, m[i].method, m[i].param);
                beat();
            }
        }
        // Liveness for the producer's stall rule; consumers that override batch() call it per method (cheap: one
        // relaxed increment the producer reads only while the ring is full).
        void beat() {
            if (heartbeat_) heartbeat_->fetch_add(1, std::memory_order_relaxed);
        }

    private:
        friend class PgraphTap;
        std::atomic<std::uint64_t>* heartbeat_ = nullptr;
    };
    static constexpr std::size_t kBatch = 1024;
    struct Options {
        unsigned ring_log2 = 20;  // 1 Mi records of 12 bytes
        int flip_wait_ms = 50;
        int stall_ms = 6000;      // ring full, no slot released and no heartbeat for this long: the render thread is hung
    };
    struct Counters {
        std::uint64_t pushed = 0, consumed = 0, dropped = 0, flip_waits = 0, flip_timeouts = 0;
        std::uint64_t flip_wait_us = 0;                   // wall time the producer (the guest in sync mode) waited for flips
        // rc11: wall spacing of consecutive guest flips in 60 Hz vblanks (index 0: one vblank or less, 1: two, 2: three,
        // 3: four, 4: five and more). A 30 fps scene is all twos; threes paired with ones are judder (a frame flipped one
        // vblank late, the next one early) that the 10 s GUEST_FPS windows average away.
        std::uint64_t flip_vbl[5] = {};
        std::uint64_t full_waits = 0, full_wait_us = 0;   // backpressure: times the ring was full, guest time spent waiting
        std::uint64_t batches = 0, busy_us = 0;           // render thread: batches decoded, time inside the consumer
        std::uint64_t busy_cpu_us = 0;                    // the same in render-thread CPU time (fence waits excluded)
        std::uint64_t batch_max_us = 0, slow_batches = 0;  // longest batch; batches over 500 ms (stall triage)
        std::uint64_t first_drop_batch = 0;               // batches decoded when the first method was dropped (0: none)
    };

    explicit PgraphTap(Options o);
    ~PgraphTap() override { stop(); }

    // Producer side (MMIO handler).
    void attach(dev::Nv2a& n) override { nv2a_.store(&n, std::memory_order_release); }
    void method(const dev::Nv2aMethod& m) override;
    // A run in one ring write and one release of head_ when it fits and holds no flip; otherwise method() on each.
    void methods(const dev::Nv2aMethod* m, std::size_t n) override;
    bool reserve(std::size_t n, const std::atomic<bool>& cancel) override;
    void after_flip(const std::atomic<bool>& cancel) override;
    void set_deferred_flip(bool deferred) override { deferred_flip_.store(deferred, std::memory_order_release); }
    std::uint64_t consumer_busy_us() const override { return busy_us_.load(std::memory_order_relaxed); }

    // Render thread. The consumer is called on that thread only.
    void start(Consumer* c);
    void stop();

    // Guest memory for the consumer (render thread): the DMA object at `inst`.
    gfx::NvMemory& memory() { return mem_; }
    // The NV2A model the producer attached (nullptr before attach): frame capture reads RAMIN and guest RAM through it.
    dev::Nv2a* nv2a() const { return nv2a_.load(std::memory_order_acquire); }
    Counters counters() const;
    // rc11: UNDER30 lines (src/gfx/under30.hpp), fed at every flip with the same timestamp as flip_vbl and the profiler's
    // scene classes (prof_hooks.hpp g_scene_closed). Read from any thread; note_gap() too.
    const gfx::Under30& under30() const { return *under30_; }
    gfx::Under30& under30() { return *under30_; }

private:
    using Rec = Consumer::Item;
    struct Mem final : gfx::NvMemory {
        std::atomic<dev::Nv2a*>* n = nullptr;
        const std::uint8_t* map(std::uint32_t inst, std::uint32_t off, std::uint32_t len) override {
            dev::Nv2a* p = n->load(std::memory_order_acquire);
            return p ? p->dma_map(inst, off, len) : nullptr;
        }
    };
    void run();
    // Waits until the ring has `need` free slots under the stall rule. true: room. false: dropping (hung render
    // thread, overflowing_ set), or stopped / cancelled.
    bool wait_room(std::uint64_t h, std::size_t need, const std::atomic<bool>* cancel);
    void wait_flip(std::uint64_t h, const std::atomic<bool>* cancel);
    void park_on_tail(std::uint64_t seen_tail, std::int64_t max_us);  // producer: until tail_ moves (or max_us)
    void release_tail(std::uint64_t t);                                // render thread: tail_ = t, wake a parked producer

    Options opt_;
    std::unique_ptr<Rec[]> ring_;
    std::uint64_t mask_;
    std::atomic<std::uint64_t> head_{0}, tail_{0}, heartbeat_{0};
    // Producer parking (addr_wait.hpp): the render thread bumps tail_seq_ after every tail_ store and wakes it while a
    // producer waits (tail_waiters_), so a flip or ring-full wait ends when the slot is released, not at a sleep tick.
    std::atomic<std::uint32_t> tail_seq_{0}, tail_waiters_{0};
    std::atomic<std::uint64_t> dropped_{0}, flip_waits_{0}, flip_timeouts_{0}, flip_wait_us_{0}, full_waits_{0}, full_wait_us_{0};
    std::atomic<std::uint64_t> flip_vbl_[5] = {};
    std::int64_t last_flip_us_ = 0;   // producer thread only
    std::unique_ptr<gfx::Under30> under30_{new gfx::Under30()};
    std::uint32_t under30_scene_ = 0;   // producer only: the last g_scene_closed value handed to under30_
    std::atomic<std::uint64_t> batches_{0}, busy_us_{0}, busy_cpu_us_{0}, batch_max_us_{0}, slow_batches_{0};
    std::atomic<std::uint64_t> first_drop_batch_{0};
    bool overflowing_ = false;  // producer only: last full-ring wait timed out
    std::atomic<bool> deferred_flip_{false};
    std::uint64_t flip_head_ = 0;   // producer only: ring position of the last flip whose wait was deferred
    bool flip_pending_ = false;
    std::atomic<bool> running_{false};
    std::atomic<dev::Nv2a*> nv2a_{nullptr};
    Mem mem_;
    Consumer* consumer_ = nullptr;
    std::thread thread_;
};

}  // namespace ngb::pgraph
