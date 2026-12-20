// SPDX-License-Identifier: GPL-3.0-or-later
// PgraphTap (ADR 0025): methods recorded by the producer (standing in for the MMIO handler) reach the render-thread
// consumer in order, the ring wraps, a flip waits until the consumer has processed it, and nothing is recorded
// before start(). Synthetic methods only; no GPU.
#include "../gfx/test_util.hpp"

#include "../../src/pgraph/frame_dir.hpp"
#include "../../src/pgraph/pgraph_tap.hpp"

#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <thread>
#include <vector>

using ngb::pgraph::PgraphTap;

namespace {
struct Collect final : PgraphTap::Consumer {
    std::vector<std::uint32_t> params;
    std::atomic<int> flips{0};
    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        if (cls == 0x97 && m == 0x012C) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));  // a slow "render"
            flips.fetch_add(1);
        }
        params.push_back(p);
    }
};
ngb::dev::Nv2aMethod meth(std::uint32_t m, std::uint32_t p) { return ngb::dev::Nv2aMethod{0, 0x97, m, p, false}; }
}  // namespace

TEST(in_order_with_wrap) {
    PgraphTap tap(PgraphTap::Options{8, 50});  // 256 records: wraps many times
    Collect c;
    tap.method(meth(0x0100, 99));  // before start: ignored
    tap.start(&c);
    for (std::uint32_t i = 0; i < 5000; ++i) tap.method(meth(0x1818, i));
    tap.flush();  // the end of a pusher run: held-back records become visible
    for (int spin = 0; spin < 2000 && tap.counters().consumed < 5000; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    CHECK_EQ(c.params.size(), 5000u);
    bool ordered = true;
    for (std::uint32_t i = 0; i < c.params.size(); ++i) ordered = ordered && c.params[i] == i;
    CHECK(ordered);
    CHECK_EQ(tap.counters().dropped, 0u);
}

TEST(flip_waits_for_the_render_thread) {
    PgraphTap tap(PgraphTap::Options{10, 1000});
    Collect c;
    tap.start(&c);
    tap.method(meth(0x1818, 1));
    tap.method(meth(0x012C, 0));  // returns only after the consumer has handled the flip
    CHECK_EQ(c.flips.load(), 1);
    tap.stop();
    CHECK_EQ(tap.counters().flip_waits, 1u);
    CHECK_EQ(tap.counters().flip_timeouts, 0u);
    // The wait is timed: the consumer's 5 ms "render" of the flip is time the producer spent blocked.
    CHECK(tap.counters().flip_wait_us >= 4000u);
    CHECK(tap.counters().flip_wait_us < 1000000u);
}

namespace {
struct Blocked final : PgraphTap::Consumer {
    std::atomic<bool> release{false};
    std::atomic<std::uint64_t> seen{0};
    void method(std::uint32_t, std::uint32_t, std::uint32_t) override {
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        seen.fetch_add(1);
    }
};
}  // namespace

// A hung render thread (no progress for stall_ms) costs the producer one bounded wait, then methods are dropped
// (counted) without waiting.
TEST(full_ring_drops_without_waiting_again) {
    PgraphTap tap(PgraphTap::Options{8, 0, 50});  // 256 records, hung after 50 ms without progress
    Blocked c;
    tap.start(&c);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint32_t i = 0; i < 2000; ++i) tap.method(meth(0x1818, i));
    tap.flush();  // the end of a pusher run: held-back records become visible
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 1000);  // without the overflow state: ~1700 waits of 50 ms
    CHECK(tap.counters().dropped > 1000u);
    c.release.store(true);
    for (int spin = 0; spin < 2000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.method(meth(0x1818, 1));  // room again: recorded
    tap.flush();  // the end of a pusher run: held-back records become visible
    for (int spin = 0; spin < 2000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    CHECK_EQ(tap.counters().pushed + tap.counters().dropped, 2001u);
    CHECK_EQ(c.seen.load(), tap.counters().pushed);
}

namespace {
struct Slow final : PgraphTap::Consumer {
    std::atomic<std::uint64_t> seen{0}, batches{0};
    void method(std::uint32_t, std::uint32_t, std::uint32_t) override {
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        seen.fetch_add(1);
    }
    void batch(const Item* it, std::size_t n) override {
        batches.fetch_add(1);
        for (std::size_t i = 0; i < n; ++i) method(it[i].cls, it[i].method, it[i].param);
    }
};
}  // namespace

// A render thread slower than the producer but still making progress: backpressure, never a drop (gameplay rule).
TEST(slow_render_thread_gets_backpressure_not_drops) {
    PgraphTap tap(PgraphTap::Options{8, 0, 200});  // 256 records
    Slow c;
    tap.start(&c);
    for (std::uint32_t i = 0; i < 5000; ++i) tap.method(meth(0x1818, i));
    tap.flush();  // the end of a pusher run: held-back records become visible
    for (int spin = 0; spin < 5000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    const PgraphTap::Counters k = tap.counters();
    CHECK_EQ(k.dropped, 0u);
    CHECK_EQ(k.pushed, 5000u);
    CHECK_EQ(c.seen.load(), 5000u);
    CHECK(k.full_waits > 0u && k.full_wait_us > 0u);
    CHECK(c.batches.load() < 5000u);   // popped in batches
    CHECK(k.batches == c.batches.load());
}

namespace {
// One batch far longer than stall_ms (a GPU-bound frame), still decoding: it beats per method.
struct LongBatch final : PgraphTap::Consumer {
    std::atomic<std::uint64_t> seen{0};
    void method(std::uint32_t, std::uint32_t, std::uint32_t) override {
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        seen.fetch_add(1);
    }
    void batch(const Item* it, std::size_t n) override {
        for (std::size_t i = 0; i < n; ++i) {
            method(it[i].cls, it[i].method, it[i].param);
            beat();
        }
    }
};
}  // namespace

// A slow but live render thread (each 256-record batch takes about 130 ms, stall_ms is 30) is never treated as hung:
// the heartbeat counts as progress although no ring slot is released during the batch.
TEST(long_batch_with_heartbeat_is_not_a_stall) {
    PgraphTap tap(PgraphTap::Options{8, 0, 30});
    LongBatch c;
    tap.start(&c);
    for (std::uint32_t i = 0; i < 1200; ++i) tap.method(meth(0x1818, i));
    tap.flush();  // the end of a pusher run: held-back records become visible
    for (int spin = 0; spin < 5000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    CHECK_EQ(tap.counters().dropped, 0u);
    CHECK_EQ(c.seen.load(), 1200u);
    CHECK(tap.counters().batch_max_us > 30000u);
}

// A flip ends its batch, and the producer resumes only after it was handled.
TEST(flip_ends_its_batch) {
    PgraphTap tap(PgraphTap::Options{10, 1000});
    Slow c;
    tap.start(&c);
    for (std::uint32_t i = 0; i < 300; ++i) tap.method(meth(0x1818, i));
    tap.method(meth(0x012C, 0));
    CHECK_EQ(c.seen.load(), 301u);
    tap.stop();
}

// Harness load models (tools/host-boot --load render/gpu, --flip-log): the flip probe runs on the render thread once per
// flip, after the flip's batch and before the producer's flip wait returns, so a sleep in it holds the producer.
namespace {
std::atomic<int> g_probe_calls{0};
void probe() {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    g_probe_calls.fetch_add(1);
}
}  // namespace
TEST(flip_probe_runs_once_per_flip_before_the_producer_resumes) {
    PgraphTap tap(PgraphTap::Options{10, 1000});
    Collect c;
    ngb::pgraph::set_flip_probe(&probe);
    tap.start(&c);
    tap.method(meth(0x1818, 1));
    const auto t0 = std::chrono::steady_clock::now();
    tap.method(meth(0x012C, 0));
    CHECK_EQ(g_probe_calls.load(), 1);  // already ran when the flip wait returned
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(14));  // 5 ms render + 10 ms probe
    tap.method(meth(0x1818, 2));  // not a flip: no call
    tap.method(meth(0x012C, 0));
    CHECK_EQ(g_probe_calls.load(), 2);
    ngb::pgraph::set_flip_probe(nullptr);
    tap.method(meth(0x012C, 0));
    CHECK_EQ(g_probe_calls.load(), 2);  // removed: never called
    tap.stop();
}

// ADR 0033: the async pusher reserves room before a chunk and waits for a flip after it, both outside the device lock.
TEST(deferred_flip_returns_at_once_and_after_flip_waits) {
    PgraphTap tap(PgraphTap::Options{10, 1000});
    Collect c;
    tap.start(&c);
    tap.set_deferred_flip(true);
    std::atomic<bool> cancel{false};
    tap.method(meth(0x1818, 1));
    const auto t0 = std::chrono::steady_clock::now();
    tap.method(meth(0x012C, 0));  // deferred: method() does not wait for the 5 ms "render"
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(4));
    tap.after_flip(cancel);  // this one waits until the consumer handled the flip
    CHECK_EQ(c.flips.load(), 1);
    tap.after_flip(cancel);  // nothing pending: returns at once
    tap.stop();
    CHECK_EQ(tap.counters().flip_waits, 1u);
    CHECK_EQ(tap.counters().flip_timeouts, 0u);
}

TEST(reserve_makes_room_and_honours_cancel) {
    PgraphTap tap(PgraphTap::Options{8, 0});  // 256 records
    Blocked c;
    std::atomic<bool> cancel{false};
    tap.start(&c);
    CHECK(tap.reserve(100, cancel));  // room in an empty ring
    tap.method(meth(0x1818, 0));  // the consumer takes this one and sticks on it
    tap.flush();  // the end of a pusher run: held-back records become visible
    for (int spin = 0; spin < 2000 && tap.counters().consumed < 1; ++spin) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(tap.counters().consumed, 1u);
    for (std::uint32_t i = 0; i < 256; ++i) tap.method(meth(0x1818, i));  // fills the ring: nobody drains it
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        cancel.store(true);
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!tap.reserve(10, cancel));  // no room, nobody drains: waits until cancelled, then reports it
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    t.join();
    c.release.store(true);
    tap.stop();
    CHECK_EQ(tap.counters().dropped, 0u);
}

// The producer publishes in groups of 64 records (one release store each), at every flip and at flush() (the end of a
// pusher run); a held-back record is never lost, only handed over at the next of those points.
TEST(records_publish_in_groups_at_flips_and_at_flush) {
    PgraphTap tap(PgraphTap::Options{10, 0});
    Collect c;
    tap.start(&c);
    auto settle = [&](std::uint64_t n) {
        for (int spin = 0; spin < 2000 && tap.counters().consumed < n; ++spin)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    for (std::uint32_t i = 0; i < 70; ++i) tap.method(meth(0x1818, i));
    settle(64);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(tap.counters().pushed, 64u);  // the first group; 6 held back
    CHECK_EQ(tap.counters().consumed, 64u);
    tap.flush();
    settle(70);
    CHECK_EQ(tap.counters().consumed, 70u);
    tap.flush();  // nothing held back: no change
    CHECK_EQ(tap.counters().pushed, 70u);
    tap.method(meth(0x1818, 70));
    tap.method(meth(0x012C, 0));  // a flip publishes at once (flip_wait_ms 0: no wait)
    settle(72);
    tap.stop();
    CHECK_EQ(tap.counters().consumed, 72u);
    CHECK_EQ(c.params.size(), 72u);
    bool ordered = c.params.size() == 72u;
    for (std::size_t i = 0; ordered && i < 71; ++i) ordered = c.params[i] == i;
    CHECK(ordered);
}

TEST(memory_without_model_is_null) {
    PgraphTap tap(PgraphTap::Options{8, 0});
    CHECK(tap.memory().map(0, 0, 4) == nullptr);
}

// The frame dump writes only under <home>/ngb-local: other paths, ".." escapes and symlinks out are refused.
TEST(frame_dir_only_under_ngb_local) {
    char tmpl[] = "/tmp/ngb-framedir-XXXXXX";
    const char* made = mkdtemp(tmpl);
    CHECK(made != nullptr);
    if (!made) return;
    const std::string home = made, other = home + "/elsewhere";
    std::string err;
    CHECK(ngb::pgraph::prepare_frame_dir(home + "/ngb-local/host-boot/frames", home, &err));
    CHECK(!ngb::pgraph::prepare_frame_dir(other, home, &err));
    CHECK(!ngb::pgraph::prepare_frame_dir(home + "/ngb-local/../elsewhere", home, &err));
    CHECK(!ngb::pgraph::prepare_frame_dir(home + "/ngb-local-x", home, &err));
    CHECK(!ngb::pgraph::prepare_frame_dir("ngb-local/frames", home, &err));
    CHECK(!ngb::pgraph::prepare_frame_dir(home + "/ngb-local/frames", "", &err));
    CHECK(ngb::pgraph::prepare_frame_dir(home + "/ngb-local", home, &err));
    // A symlink under ngb-local that points outside it.
    CHECK(::mkdir(other.c_str(), 0755) == 0);
    CHECK(::symlink(other.c_str(), (home + "/ngb-local/out").c_str()) == 0);
    CHECK(!ngb::pgraph::prepare_frame_dir(home + "/ngb-local/out/frames", home, &err));
    struct stat st;
    CHECK(::stat((other + "/frames").c_str(), &st) != 0);  // nothing created through the symlink
    const std::string cmd = "rm -rf '" + home + "'";
    CHECK(std::system(cmd.c_str()) == 0);
}

int main() { return ngbt::run_all("pgraph_tap"); }
