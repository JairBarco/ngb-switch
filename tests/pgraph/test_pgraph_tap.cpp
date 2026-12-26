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
    for (int spin = 0; spin < 2000 && tap.counters().consumed < 5000; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    CHECK_EQ(c.params.size(), 5000u);
    bool ordered = true;
    for (std::uint32_t i = 0; i < c.params.size(); ++i) ordered = ordered && c.params[i] == i;
    CHECK(ordered);
    CHECK_EQ(tap.counters().dropped, 0u);
}

// NGB_PUSHER_FAST: methods() hands a run over in one ring write; a run that does not fit, or holds a flip, takes the
// per-method path. Either way the consumer sees the same records in the same order and the flip still waits.
TEST(method_runs_match_single_methods) {
    PgraphTap tap(PgraphTap::Options{8, 1000});  // 256 records
    Collect c;
    tap.start(&c);
    std::vector<ngb::dev::Nv2aMethod> run;
    std::uint32_t next = 0;
    for (int r = 0; r < 300; ++r) {               // runs of 1..200 records: many wrap, some exceed the free room
        run.clear();
        const std::uint32_t n = 1 + static_cast<std::uint32_t>((r * 37) % 200);
        for (std::uint32_t i = 0; i < n; ++i) run.push_back(meth(0x1818, next++));
        tap.methods(run.data(), run.size());
    }
    run.assign({meth(0x1818, next), meth(0x012C, 0), meth(0x1818, next + 1)});   // a flip inside a run
    tap.methods(run.data(), run.size());
    CHECK_EQ(c.flips.load(), 1);                   // methods() returned after the consumer handled the flip
    next += 2;
    for (int spin = 0; spin < 2000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.stop();
    CHECK_EQ(tap.counters().dropped, 0u);
    CHECK_EQ(c.params.size(), static_cast<std::size_t>(next) + 1);   // + the flip's parameter
    bool ordered = true;
    std::uint32_t want = 0;
    for (std::size_t i = 0; i < c.params.size(); ++i) {
        if (i + 1 == c.params.size() - 1) continue;   // the flip's 0, second to last
        ordered = ordered && c.params[i] == want++;
    }
    CHECK(ordered);
    CHECK_EQ(tap.counters().flip_waits, 1u);
}

// The fused single-pass methods(): the consumer sees exactly what per-method calls give, whatever the ring offset and
// wherever the flip sits in the run (first, middle, last, none), including runs that do not fit the free room.
TEST(method_runs_equal_per_method_calls_at_every_offset_and_flip_position) {
    for (std::uint32_t offset : {0u, 1u, 100u, 250u, 255u}) {
        for (int flip_at : {-1, 0, 3, 7}) {
            PgraphTap a(PgraphTap::Options{8, 1000}), b(PgraphTap::Options{8, 1000});   // 256 records
            Collect ca, cb;
            a.start(&ca);
            b.start(&cb);
            std::uint32_t next = 0;
            for (std::uint32_t i = 0; i < offset; ++i, ++next) {   // move both heads to the offset
                a.method(meth(0x1818, next));
                b.method(meth(0x1818, next));
            }
            for (int r = 0; r < 12; ++r) {
                std::vector<ngb::dev::Nv2aMethod> run;
                const std::uint32_t n = r < 6 ? 8 : 90 + 40 * (r - 6);   // later runs do not fit the free room
                for (std::uint32_t i = 0; i < n; ++i, ++next)
                    run.push_back(meth(flip_at >= 0 && r == 4 && int(i) == flip_at ? 0x012C : 0x1818, next));
                a.methods(run.data(), run.size());
                for (const auto& m : run) b.method(m);
            }
            for (int spin = 0; spin < 3000 && (a.counters().consumed < a.counters().pushed ||
                                               b.counters().consumed < b.counters().pushed); ++spin)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            a.stop();
            b.stop();
            CHECK(ca.params == cb.params);
            CHECK_EQ(ca.flips.load(), cb.flips.load());
            CHECK_EQ(a.counters().pushed, b.counters().pushed);
            CHECK_EQ(a.counters().dropped, b.counters().dropped);
            CHECK_EQ(a.counters().flip_waits, b.counters().flip_waits);
        }
    }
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

// rc11: the wall spacing of consecutive flips, in 60 Hz vblanks (the GFRAME_VBL diag line).
TEST(flip_spacing_is_binned_in_vblanks) {
    PgraphTap tap(PgraphTap::Options{10, 1000});
    Collect c;
    tap.start(&c);
    tap.method(meth(0x012C, 0));   // the first flip has no spacing
    std::this_thread::sleep_for(std::chrono::milliseconds(25));   // + the consumer's 5 ms: about two vblanks (33 ms)
    tap.method(meth(0x012C, 0));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));  // five and more
    tap.method(meth(0x012C, 0));
    tap.method(meth(0x012C, 0));   // right after the previous one returned: one vblank or less
    tap.stop();
    const PgraphTap::Counters k = tap.counters();
    CHECK_EQ(k.flip_waits, 4u);
    CHECK_EQ(k.flip_vbl[0] + k.flip_vbl[1] + k.flip_vbl[2] + k.flip_vbl[3] + k.flip_vbl[4], 3u);
    CHECK_EQ(k.flip_vbl[4], 1u);
    CHECK_EQ(k.flip_vbl[0], 1u);
    CHECK(k.flip_vbl[1] + k.flip_vbl[2] == 1u);   // a loaded CI host may stretch the 30 ms to three vblanks
    // UNDER30 sees the same flips (no profiler here: only the all class): three intervals, none a gap.
    const ngb::gfx::Under30::Stats u = tap.under30().stats(ngb::gfx::Under30::kAll);
    CHECK_EQ(u.frames, 3u);
    CHECK_EQ(u.gaps, 0u);
    CHECK(u.time_us >= 175000u);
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
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 1000);  // without the overflow state: ~1700 waits of 50 ms
    CHECK(tap.counters().dropped > 1000u);
    c.release.store(true);
    for (int spin = 0; spin < 2000 && tap.counters().consumed < tap.counters().pushed; ++spin)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    tap.method(meth(0x1818, 1));  // room again: recorded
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
