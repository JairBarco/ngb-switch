// SPDX-License-Identifier: GPL-3.0-or-later
#include "pgraph_tap.hpp"

#include <chrono>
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
}  // namespace

PgraphTap::PgraphTap(Options o) : opt_(o) {
    if (opt_.ring_log2 < 8) opt_.ring_log2 = 8;
    if (opt_.ring_log2 > 26) opt_.ring_log2 = 26;
    ring_.reset(new Rec[std::size_t(1) << opt_.ring_log2]);
    mask_ = (std::uint64_t(1) << opt_.ring_log2) - 1;
    mem_.n = &nv2a_;
}

void PgraphTap::method(const dev::Nv2aMethod& m) {
    if (!running_.load(std::memory_order_acquire)) return;
    const std::uint64_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) > mask_) {
        // Hung render thread (an earlier wait saw no progress and the ring has not drained since): drop at once.
        if (overflowing_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Backpressure: wait while the render thread makes progress (slots released or heartbeats, i.e. it is still
        // decoding, however slowly); give up only after stall_ms without any.
        full_waits_.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t t0 = now_us(), stall = static_cast<std::int64_t>(opt_.stall_ms) * 1000;
        std::int64_t last_progress = t0;
        std::uint64_t seen = tail_.load(std::memory_order_acquire);
        std::uint64_t beat = heartbeat_.load(std::memory_order_relaxed);
        unsigned spins = 0;
        while (h - seen > mask_) {
            const std::int64_t t = now_us();
            if (t - last_progress > stall) {
                overflowing_ = true;
                if (!first_drop_batch_.load(std::memory_order_relaxed))
                    first_drop_batch_.store(batches_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                full_wait_us_.fetch_add(static_cast<std::uint64_t>(t - t0), std::memory_order_relaxed);
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (!running_.load(std::memory_order_acquire)) {   // stop() while waiting: the ring never drains again
                full_wait_us_.fetch_add(static_cast<std::uint64_t>(t - t0), std::memory_order_relaxed);
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (++spins < 32) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(100));
            const std::uint64_t now_tail = tail_.load(std::memory_order_acquire);
            const std::uint64_t now_beat = heartbeat_.load(std::memory_order_relaxed);
            if (now_tail != seen || now_beat != beat) {
                seen = now_tail;
                beat = now_beat;
                last_progress = now_us();
            }
        }
        full_wait_us_.fetch_add(static_cast<std::uint64_t>(now_us() - t0), std::memory_order_relaxed);
    }
    overflowing_ = false;
    ring_[h & mask_] = Rec{m.method, m.param, m.grclass};
    head_.store(h + 1, std::memory_order_release);
    if (m.grclass == 0x97 && m.method == kFlipIncrementWrite && opt_.flip_wait_ms > 0) {
        flip_waits_.fetch_add(1, std::memory_order_relaxed);
        // A frame takes milliseconds to render: after a short spin the guest thread sleeps in 100 us steps instead of
        // yielding in a loop (the yield loop cost the guest core about as much CPU as the frame took; perf report on
        // #87). Sleeping takes no lock, so it stays legal in the MMIO handler (ADR 0025).
        const std::int64_t t0 = now_us(), limit = static_cast<std::int64_t>(opt_.flip_wait_ms) * 1000;
        unsigned spins = 0;
        while (tail_.load(std::memory_order_acquire) <= h) {
            if (now_us() - t0 > limit) {
                flip_timeouts_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (++spins < 32) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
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
        for (std::size_t i = 0; i < n; ++i) {
            buf[i] = ring_[(t + i) & mask_];
            if (buf[i].cls == 0x97 && buf[i].method == kFlipIncrementWrite) {
                n = i + 1;   // a flip ends its batch
                flip = true;
                break;
            }
        }
        // Release the copied slots before decoding, except a flip: it must be fully processed (frame rendered)
        // before the producer, which waits for it, resumes.
        tail_.store(t + n - (flip ? 1 : 0), std::memory_order_release);
        const std::int64_t t0 = now_us(), c0 = thread_cpu_us();
        consumer_->batch(buf.get(), n);
        const std::uint64_t took = static_cast<std::uint64_t>(now_us() - t0);
        busy_us_.fetch_add(took, std::memory_order_relaxed);
        if (took > batch_max_us_.load(std::memory_order_relaxed)) batch_max_us_.store(took, std::memory_order_relaxed);
        if (took > 500000) slow_batches_.fetch_add(1, std::memory_order_relaxed);
        busy_cpu_us_.fetch_add(static_cast<std::uint64_t>(thread_cpu_us() - c0), std::memory_order_relaxed);
        batches_.fetch_add(1, std::memory_order_relaxed);
        heartbeat_.fetch_add(1, std::memory_order_relaxed);
        if (flip) tail_.store(t + n, std::memory_order_release);
    }
}

PgraphTap::Counters PgraphTap::counters() const {
    Counters c;
    c.pushed = head_.load(std::memory_order_acquire);
    c.consumed = tail_.load(std::memory_order_acquire);
    c.dropped = dropped_.load(std::memory_order_relaxed);
    c.flip_waits = flip_waits_.load(std::memory_order_relaxed);
    c.flip_timeouts = flip_timeouts_.load(std::memory_order_relaxed);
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
