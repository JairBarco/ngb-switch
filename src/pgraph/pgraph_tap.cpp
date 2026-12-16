// SPDX-License-Identifier: GPL-3.0-or-later
#include "pgraph_tap.hpp"

#include <chrono>

namespace ngb::pgraph {

namespace {
constexpr int kFullWaitUs = 20000;
constexpr std::uint32_t kFlipIncrementWrite = 0x012C;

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
        // Overflowing (an earlier wait timed out and the ring has not drained since): drop at once, so a stalled
        // render thread costs the guest one bounded wait, not kFullWaitUs per method.
        if (overflowing_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const std::int64_t t0 = now_us();
        while (h - tail_.load(std::memory_order_acquire) > mask_) {
            if (now_us() - t0 > kFullWaitUs) {
                overflowing_ = true;
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::this_thread::yield();
        }
    }
    overflowing_ = false;
    ring_[h & mask_] = Rec{m.method, m.param, m.grclass};
    head_.store(h + 1, std::memory_order_release);
    if (m.grclass == 0x97 && m.method == kFlipIncrementWrite && opt_.flip_wait_ms > 0) {
        flip_waits_.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t t0 = now_us(), limit = static_cast<std::int64_t>(opt_.flip_wait_ms) * 1000;
        while (tail_.load(std::memory_order_acquire) <= h) {
            if (now_us() - t0 > limit) {
                flip_timeouts_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            std::this_thread::yield();
        }
    }
}

void PgraphTap::start(Consumer* c) {
    stop();
    consumer_ = c;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void PgraphTap::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
}

void PgraphTap::run() {
    while (running_.load(std::memory_order_acquire)) {
        std::uint64_t t = tail_.load(std::memory_order_relaxed);
        const std::uint64_t h = head_.load(std::memory_order_acquire);
        if (t == h) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        while (t != h) {
            const Rec r = ring_[t & mask_];
            // Release the slot before the (possibly slow) consumer runs only for non-flip records: a flip must be
            // fully processed (frame rendered) before the producer resumes.
            if (!(r.cls == 0x97 && r.method == kFlipIncrementWrite)) tail_.store(t + 1, std::memory_order_release);
            consumer_->method(r.cls, r.method, r.param);
            ++t;
            tail_.store(t, std::memory_order_release);
        }
    }
}

PgraphTap::Counters PgraphTap::counters() const {
    Counters c;
    c.pushed = head_.load(std::memory_order_acquire);
    c.consumed = tail_.load(std::memory_order_acquire);
    c.dropped = dropped_.load(std::memory_order_relaxed);
    c.flip_waits = flip_waits_.load(std::memory_order_relaxed);
    c.flip_timeouts = flip_timeouts_.load(std::memory_order_relaxed);
    return c;
}

}  // namespace ngb::pgraph
