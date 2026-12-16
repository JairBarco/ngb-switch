// SPDX-License-Identifier: GPL-3.0-or-later
// PgraphTap (ADR 0025): methods recorded by the producer (standing in for the MMIO handler) reach the render-thread
// consumer in order, the ring wraps, a flip waits until the consumer has processed it, and nothing is recorded
// before start(). Synthetic methods only; no GPU.
#include "../gfx/test_util.hpp"

#include "../../src/pgraph/pgraph_tap.hpp"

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
}

TEST(memory_without_model_is_null) {
    PgraphTap tap(PgraphTap::Options{8, 0});
    CHECK(tap.memory().map(0, 0, 4) == nullptr);
}

int main() { return ngbt::run_all("pgraph_tap"); }
