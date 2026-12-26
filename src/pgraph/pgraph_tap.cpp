// SPDX-License-Identifier: GPL-3.0-or-later
#include "pgraph_tap.hpp"

#include <algorithm>
#include <chrono>

#include "../devices/addr_wait.hpp"
#include "../platform/prof_hooks.hpp"
#include "../platform/profiler.hpp"   // prof::SceneClass (UNDER30 classes)
#include <ctime>

namespace ngb::pgraph {

namespace {
constexpr std::uint32_t kFlipIncrementWrite = 0x012C;

// Render-thread CPU time (busy_cpu_us). 0 where the C library has no per-thread clock (newlib on the Switch).
inline std::int64_t thread_cpu_us() {
#ifdef CLOCK_THREAD_CPUTIME_ID
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
#else
    return 0;
#endif
}

inline std::int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::atomic<FlipProbe> g_flip_probe{nullptr};
}  // namespace

void set_flip_probe(FlipProbe p) { g_flip_probe.store(p, std::memory_order_release); }

PgraphTap::PgraphTap(Options o) : opt_(o) {
    if (opt_.ring_log2 < 8) opt_.ring_log2 = 8;
    if (opt_.ring_log2 > 26) opt_.ring_log2 = 26;
    ring_.reset(new Rec[std::size_t(1) << opt_.ring_log2]);
    mask_ = (std::uint64_t(1) << opt_.ring_log2) - 1;
    mem_.n = &nv2a_;
    under30_scene_ = ngb::prof::g_scene_closed.load(std::memory_order_acquire);   // scenes closed before this tap are not ours
}

void PgraphTap::park_on_tail(std::uint64_t seen_tail, std::int64_t max_us) {
    // Dekker pairing with release_tail(): the waiter count is raised before the re-check, the render thread stores the
    // tail before it reads the count (both seq_cst), so either this thread sees the new tail or the render thread wakes it.
    tail_waiters_.fetch_add(1, std::memory_order_seq_cst);
    const std::uint32_t seq = tail_seq_.load(std::memory_order_seq_cst);
    if (tail_.load(std::memory_order_seq_cst) == seen_tail) dev::addr::wait(tail_seq_, seq, max_us * 1000);
    tail_waiters_.fetch_sub(1, std::memory_order_relaxed);
}

void PgraphTap::release_tail(std::uint64_t t) {
    tail_.store(t, std::memory_order_seq_cst);
    tail_seq_.fetch_add(1, std::memory_order_seq_cst);
    if (tail_waiters_.load(std::memory_order_seq_cst) != 0) dev::addr::wake_all(tail_seq_);
}

bool PgraphTap::wait_room(std::uint64_t h, std::size_t need, const std::atomic<bool>* cancel) {
    if (h - tail_.load(std::memory_order_acquire) + need <= mask_ + 1) return true;
    // Hung render thread (an earlier wait saw no progress and the ring has not drained since): drop at once.
    if (overflowing_) return false;
    // Backpressure: wait while the render thread makes progress (slots released or heartbeats, i.e. it is still
    // decoding, however slowly); give up only after stall_ms without any.
    full_waits_.fetch_add(1, std::memory_order_relaxed);
    ngb::prof::GuestScope zone(ngb::prof::kWaitRing);
    const std::int64_t t0 = now_us(), stall = static_cast<std::int64_t>(opt_.stall_ms) * 1000;
    std::int64_t last_progress = t0;
    std::uint64_t seen = tail_.load(std::memory_order_acquire);
    std::uint64_t beat = heartbeat_.load(std::memory_order_relaxed);
    unsigned spins = 0;
    while (h - seen + need > mask_ + 1) {
        const std::int64_t t = now_us();
        if (t - last_progress > stall) {
            overflowing_ = true;
            if (!first_drop_batch_.load(std::memory_order_relaxed))
                first_drop_batch_.store(batches_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            full_wait_us_.fetch_add(static_cast<std::uint64_t>(t - t0), std::memory_order_relaxed);
            return false;
        }
        if (!running_.load(std::memory_order_acquire) || (cancel && cancel->load(std::memory_order_acquire))) {
            // stop() or a cancel while waiting: the ring never drains again (or nobody wants the room any more)
            full_wait_us_.fetch_add(static_cast<std::uint64_t>(t - t0), std::memory_order_relaxed);
            return false;
        }
        // Spin briefly, then park until the render thread releases slots (1 ms bound: heartbeats and the cancel flag
        // are re-read at least that often).
        if (++spins < 32) std::this_thread::yield();
        else park_on_tail(seen, 1000);
        const std::uint64_t now_tail = tail_.load(std::memory_order_acquire);
        const std::uint64_t now_beat = heartbeat_.load(std::memory_order_relaxed);
        if (now_tail != seen || now_beat != beat) {
            seen = now_tail;
            beat = now_beat;
            last_progress = now_us();
        }
    }
    full_wait_us_.fetch_add(static_cast<std::uint64_t>(now_us() - t0), std::memory_order_relaxed);
    overflowing_ = false;
    return true;
}

void PgraphTap::wait_flip(std::uint64_t h, const std::atomic<bool>* cancel) {
    ngb::prof::GuestScope zone(ngb::prof::kWaitFlip);
    const std::uint32_t nflip = ngb::prof::g_guest_flips.fetch_add(1, std::memory_order_relaxed) + 1;
    ngb::etrace::event(ngb::etrace::kGuestFlip, 0, nflip, 0);   // RC12 event trace (nothing while off)
    flip_waits_.fetch_add(1, std::memory_order_relaxed);
    {   // Flip spacing in vblanks (Counters::flip_vbl). Counters only.
        const std::int64_t t = now_us();
        if (last_flip_us_) {
            const std::int64_t v = (t - last_flip_us_ + 8333) / 16667;   // nearest 60 Hz vblank count
            flip_vbl_[v <= 1 ? 0 : v >= 5 ? 4 : v - 1].fetch_add(1, std::memory_order_relaxed);
        }
        last_flip_us_ = t;
        // UNDER30 (src/gfx/under30.hpp): O(1), no allocation, no lock; it only reads the timestamp.
        static_assert(int{gfx::Under30::kMenu} == int{ngb::prof::kClsMenu} && int{gfx::Under30::kMovie} == int{ngb::prof::kClsMovie} &&
                          int{gfx::Under30::kLoading} == int{ngb::prof::kClsLoading} &&
                          int{gfx::Under30::kGameplay} == int{ngb::prof::kClsGameplay},
                      "Under30 classes follow prof::SceneClass");
        const std::uint32_t sc = ngb::prof::g_scene_closed.load(std::memory_order_acquire);
        if (sc != under30_scene_) {
            under30_scene_ = sc;
            under30_->close_scene(static_cast<int>(sc & 15u));
        }
        under30_->flip(t, ngb::prof::g_prof_active.load(std::memory_order_relaxed));
    }
    // A frame takes milliseconds to render: after a short spin the waiting thread parks until the render thread
    // releases the flip (addr_wait.hpp), bounded at 1 ms so the cancel flag and the limit are re-read. It used to sleep
    // in 100 us steps (a yield loop before that cost the guest core about as much CPU as the frame took; perf report on
    // #87), which woke it about 100 times per frame and up to 100 us late. Parking takes no lock, so it stays legal in
    // the MMIO handler (ADR 0025).
    const std::int64_t t0 = now_us(), limit = static_cast<std::int64_t>(opt_.flip_wait_ms) * 1000;
    unsigned spins = 0;
    for (;;) {
        const std::uint64_t t = tail_.load(std::memory_order_acquire);
        if (t > h) break;
        if (cancel && cancel->load(std::memory_order_acquire)) break;
        const std::int64_t waited = now_us() - t0;
        if (waited > limit) {
            flip_timeouts_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (++spins < 32) std::this_thread::yield();
        else park_on_tail(t, std::min<std::int64_t>(1000, limit - waited + 1));
    }
    flip_wait_us_.fetch_add(static_cast<std::uint64_t>(now_us() - t0), std::memory_order_relaxed);
}

bool PgraphTap::reserve(std::size_t n, const std::atomic<bool>& cancel) {
    if (!running_.load(std::memory_order_acquire)) return true;  // method() drops everything anyway
    if (n > mask_ + 1) n = static_cast<std::size_t>(mask_ + 1);
    return wait_room(head_.load(std::memory_order_relaxed), n, &cancel);
}

void PgraphTap::after_flip(const std::atomic<bool>& cancel) {
    if (!flip_pending_) return;
    flip_pending_ = false;
    if (!running_.load(std::memory_order_acquire) || opt_.flip_wait_ms <= 0) return;
    wait_flip(flip_head_, &cancel);
}

void PgraphTap::method(const dev::Nv2aMethod& m) {
    if (!running_.load(std::memory_order_acquire)) return;
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) > mask_) {
        // Sync path (or an async chunk whose reserve() found no room): the wait or the drop happens here.
        if (!wait_room(h, 1, nullptr)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    overflowing_ = false;
    ring_[h & mask_] = Rec{m.method, m.param, m.grclass};
    head_.store(h + 1, std::memory_order_release);
    if (m.grclass == 0x97 && m.method == kFlipIncrementWrite && opt_.flip_wait_ms > 0) {
        if (deferred_flip_.load(std::memory_order_acquire)) {
            flip_head_ = h;  // the pusher waits in after_flip(), outside the device lock
            flip_pending_ = true;
        } else {
            wait_flip(h, nullptr);
        }
    }
}

void PgraphTap::methods(const dev::Nv2aMethod* m, std::size_t n) {
    if (!running_.load(std::memory_order_acquire)) return;
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) + n <= mask_ + 1) {
        // One pass: write the records into the free slots and note a flip method on the way. Nothing is published until
        // head_ moves, so a run holding a flip leaves no trace of this attempt (method() rewrites the same slots).
        overflowing_ = false;
        bool flip = false;
        for (std::size_t i = 0; i < n; ++i) {
            ring_[(h + i) & mask_] = Rec{m[i].method, m[i].param, m[i].grclass};
            flip |= m[i].grclass == 0x97 && m[i].method == kFlipIncrementWrite;
        }
        if (!flip) {
            head_.store(h + n, std::memory_order_release);
            return;
        }
    }
    // A wait, a drop or a flip may happen part way: exactly the per-method path.
    for (std::size_t i = 0; i < n; ++i) method(m[i]);
}

void PgraphTap::start(Consumer* c) {
    stop();
    consumer_ = c;
    if (c) c->heartbeat_ = &heartbeat_;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void PgraphTap::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
}

void PgraphTap::run() {
    std::unique_ptr<Rec[]> buf(new Rec[kBatch]);
    unsigned idle = 0;
    while (running_.load(std::memory_order_acquire)) {
        const std::uint64_t t = tail_.load(std::memory_order_relaxed);
        const std::uint64_t h = head_.load(std::memory_order_acquire);
        if (t == h) {
            // Short spin first (the producer is usually mid-frame), then sleep so an idle title costs no CPU.
            if (++idle < 256) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
        }
        idle = 0;
        std::size_t n = static_cast<std::size_t>(h - t < kBatch ? h - t : kBatch);
        bool flip = false;
        // rc8: a batch that does not wrap is decoded in place, its slots released after decoding instead of copied out
        // first (about 50,000 records per flip in a fight). Only with a ring of at least 4 batches, so the producer
        // keeps nearly all of it. A wrapping batch is copied as before.
        const std::size_t at = static_cast<std::size_t>(t & mask_);
        const bool in_place = mask_ + 1 >= 4 * kBatch && at + n <= mask_ + 1;
        const Rec* src = in_place ? &ring_[at] : buf.get();
        for (std::size_t i = 0; i < n; ++i) {
            const Rec& r = ring_[(t + i) & mask_];
            if (!in_place) buf[i] = r;
            if (r.cls == 0x97 && r.method == kFlipIncrementWrite) {
                n = i + 1;   // a flip ends its batch
                flip = true;
                break;
            }
        }
        // A copied batch releases its slots before decoding, except a flip: it must be fully processed (frame
        // rendered) before the producer, which waits for it, resumes.
        if (!in_place) release_tail(t + n - (flip ? 1 : 0));
        const std::int64_t t0 = now_us(), c0 = thread_cpu_us();
        {
            ngb::prof::RenderScope phase(ngb::prof::kParse);
            consumer_->batch(src, n);
        }
        if (in_place && !flip) release_tail(t + n);
        if (flip) {
            if (FlipProbe p = g_flip_probe.load(std::memory_order_acquire)) p();
        }
        const std::uint64_t took = static_cast<std::uint64_t>(now_us() - t0);
        busy_us_.fetch_add(took, std::memory_order_relaxed);
        if (took > batch_max_us_.load(std::memory_order_relaxed)) batch_max_us_.store(took, std::memory_order_relaxed);
        if (took > 500000) slow_batches_.fetch_add(1, std::memory_order_relaxed);
        busy_cpu_us_.fetch_add(static_cast<std::uint64_t>(thread_cpu_us() - c0), std::memory_order_relaxed);
        batches_.fetch_add(1, std::memory_order_relaxed);
        heartbeat_.fetch_add(1, std::memory_order_relaxed);
        if (flip) release_tail(t + n);
    }
}

PgraphTap::Counters PgraphTap::counters() const {
    Counters c;
    c.pushed = head_.load(std::memory_order_acquire);
    c.consumed = tail_.load(std::memory_order_acquire);
    c.dropped = dropped_.load(std::memory_order_relaxed);
    c.flip_waits = flip_waits_.load(std::memory_order_relaxed);
    c.flip_timeouts = flip_timeouts_.load(std::memory_order_relaxed);
    c.flip_wait_us = flip_wait_us_.load(std::memory_order_relaxed);
    for (int i = 0; i < 5; ++i) c.flip_vbl[i] = flip_vbl_[i].load(std::memory_order_relaxed);
    c.full_waits = full_waits_.load(std::memory_order_relaxed);
    c.full_wait_us = full_wait_us_.load(std::memory_order_relaxed);
    c.batches = batches_.load(std::memory_order_relaxed);
    c.busy_us = busy_us_.load(std::memory_order_relaxed);
    c.busy_cpu_us = busy_cpu_us_.load(std::memory_order_relaxed);
    c.batch_max_us = batch_max_us_.load(std::memory_order_relaxed);
    c.slow_batches = slow_batches_.load(std::memory_order_relaxed);
    c.first_drop_batch = first_drop_batch_.load(std::memory_order_relaxed);
    return c;
}

}  // namespace ngb::pgraph
