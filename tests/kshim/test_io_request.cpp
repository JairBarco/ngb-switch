// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 5.2: the scene-prefetch request table (io_request.hpp): states, coalescing, priority classes, bounds and
// backpressure, waiting for readiness, the missed-prefetch path, deferred eviction and scene changes. No I/O.
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "io_request.hpp"
#include "kshim_test.hpp"

using namespace ngb::kshim;
using io::BlockKey;
using io::ReqClass;
using io::ReqState;
using io::RequestTable;

TEST(request_walks_every_state_and_bad_transitions_are_refused) {
    RequestTable t;
    std::vector<std::pair<ReqState, ReqState>> seen;
    t.set_trace([&](const BlockKey&, ReqState a, ReqState b, ReqClass, int64_t ns) {
        CHECK(ns > 0);
        seen.emplace_back(a, b);
    });
    const BlockKey k{1, 7};
    CHECK(t.submit(k, ReqClass::Speculative, 1000).accepted);
    CHECK(!t.advance(k, ReqState::CpuReady));   // Queued -> CpuReady skips the read
    BlockKey got{};
    CHECK(t.next(got) && got == k);
    CHECK(t.advance(k, ReqState::Decoding));
    CHECK(t.advance(k, ReqState::CpuReady));
    CHECK(!t.advance(k, ReqState::Failed));     // a ready block cannot fail any more
    CHECK(t.advance(k, ReqState::Uploading));
    CHECK(t.advance(k, ReqState::GpuReady));
    CHECK(!t.advance(k, ReqState::Uploading));
    CHECK(!t.advance(BlockKey{9, 9}, ReqState::Reading));
    const auto s = t.stats();
    CHECK(s.bad_transitions == 3 && s.in_state[static_cast<int>(ReqState::GpuReady)] == 1);
    CHECK(seen.size() == 6 && seen.back().second == ReqState::GpuReady);   // the submit, then five changes
    CHECK(t.spec_bytes() == 0);
}

TEST(duplicates_coalesce_and_demand_outranks_audio_outranks_speculative) {
    RequestTable t;
    const BlockKey a{1, 0}, b{1, 1}, c{2, 0}, d{3, 0};
    t.submit(a, ReqClass::Speculative, 10);
    t.submit(b, ReqClass::Speculative, 10);
    t.submit(c, ReqClass::Audio, 10);
    t.submit(d, ReqClass::Demand, 10);
    const auto dup = t.submit(a, ReqClass::Speculative, 10);
    CHECK(dup.accepted && dup.coalesced && t.queued() == 4);
    CHECK(t.submit(b, ReqClass::Demand, 10).coalesced);   // upgraded: moves to the demand queue, behind d
    std::vector<BlockKey> order;
    BlockKey k{};
    ReqClass cls;
    while (t.next(k, &cls)) order.push_back(k);
    CHECK(order.size() == 4);
    CHECK(order[0] == d && order[1] == b && order[2] == c && order[3] == a);
    const auto s = t.stats();
    CHECK(s.coalesced == 2 && s.upgraded == 1);
    CHECK(t.spec_bytes() == 10);   // only a is still speculative and not ready
}

TEST(queue_and_budget_bound_speculative_work_never_demand) {
    io::ReqTableConfig c;
    c.max_queued = 4;
    c.spec_budget_bytes = 250;
    RequestTable t(c);
    CHECK(t.submit({1, 0}, ReqClass::Speculative, 100).accepted);
    CHECK(t.submit({1, 1}, ReqClass::Speculative, 100).accepted);
    CHECK(!t.submit({1, 2}, ReqClass::Speculative, 100).accepted);   // 300 > 250 bytes: refused
    CHECK(t.submit({2, 0}, ReqClass::Demand, 100).accepted);
    CHECK(t.submit({2, 1}, ReqClass::Demand, 100).accepted);
    // Full (4 queued): a demand submit pushes out the newest speculative request.
    CHECK(t.submit({2, 2}, ReqClass::Demand, 100).accepted);
    io::ReqState st;
    CHECK((!t.find({1, 1}, st) && t.find({1, 0}, st)));
    CHECK(!t.submit({1, 3}, ReqClass::Speculative, 10).accepted);   // queue full: refused
    // Repeated direction changes stay bounded.
    for (uint32_t i = 0; i < 1000; ++i) t.submit({7, i}, ReqClass::Speculative, 1);
    CHECK(t.queued() <= c.max_queued);
    const auto s = t.stats();
    CHECK(s.displaced == 1 && s.refused >= 2 && s.max_queued_seen <= c.max_queued);
    CHECK(t.spec_bytes() <= c.spec_budget_bytes);
}

TEST(demand_reader_waits_for_an_in_flight_prefetch_and_a_failure_is_not_ready) {
    RequestTable t;
    const BlockKey k{4, 2};
    t.submit(k, ReqClass::Speculative, 64);
    BlockKey got{};
    CHECK(t.next(got));
    std::thread worker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        t.advance(k, ReqState::Decoding);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        t.advance(k, ReqState::CpuReady);
    });
    CHECK(t.wait_ready(k, std::chrono::seconds(5)) == ReqState::CpuReady);
    worker.join();
    // Missed prefetch: the worker failed; the reader is told so and reads the block itself (never a fake success).
    const BlockKey f{4, 3};
    t.submit(f, ReqClass::Speculative, 64);
    CHECK(t.next(got) && got == f);
    std::thread failer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        t.advance(f, ReqState::Failed);
    });
    CHECK(t.wait_ready(f, std::chrono::seconds(5)) == ReqState::Failed);
    failer.join();
    CHECK((t.wait_ready(BlockKey{99, 0}, std::chrono::milliseconds(1)) == ReqState::Queued));   // unknown: no wait
    // A failed request is retried by the next submit (from Queued, as a demand now).
    const auto r = t.submit(f, ReqClass::Demand, 64);
    CHECK(r.accepted && r.coalesced && r.state == ReqState::Queued);
    const auto s = t.stats();
    CHECK(s.failed == 1 && s.ready_waits == 2 && t.spec_bytes() == 0);
}

TEST(eviction_waits_for_the_last_pin) {
    RequestTable t;
    std::vector<BlockKey> evicted;
    t.set_on_evict([&](const BlockKey& k) { evicted.push_back(k); });
    const BlockKey k{5, 0};
    t.submit(k, ReqClass::Demand, 32);
    BlockKey got{};
    t.next(got);
    t.advance(k, ReqState::CpuReady);
    CHECK(t.pin(k) && t.pin(k));   // a reader copying it and an upload in flight
    CHECK(!t.evict(k));            // deferred
    CHECK(!t.evict(k));
    t.unpin(k);
    CHECK(evicted.empty());
    t.unpin(k);
    CHECK(evicted.size() == 1 && evicted[0] == k);
    io::ReqState st;
    CHECK(!t.find(k, st));
    CHECK(t.stats().evict_deferred == 1 && t.stats().evicted == 1);
    // An unpinned one goes at once.
    t.submit({5, 1}, ReqClass::Speculative, 32);
    CHECK((t.evict({5, 1}) && t.queued() == 0 && t.spec_bytes() == 0));
}

TEST(scene_change_drops_queued_speculative_work_only) {
    RequestTable t;
    t.submit({1, 0}, ReqClass::Speculative, 10);
    t.submit({1, 1}, ReqClass::Speculative, 10);
    t.submit({1, 2}, ReqClass::Speculative, 10);
    t.submit({2, 0}, ReqClass::Audio, 10);
    BlockKey got{};
    CHECK((t.next(got) && got == BlockKey{2, 0}));
    CHECK((t.next(got) && got == BlockKey{1, 0}));   // in progress: keeps going
    CHECK(t.scene_changed() == 2);
    io::ReqState st;
    CHECK((t.find({1, 0}, st) && st == ReqState::Reading));
    CHECK((!t.find({1, 1}, st) && !t.find({1, 2}, st)));
    CHECK(t.spec_bytes() == 10);
    CHECK((t.advance({1, 0}, ReqState::CpuReady) && t.spec_bytes() == 0));
}

TEST(concurrent_submitters_and_workers_keep_the_counts_straight) {
    io::ReqTableConfig c;
    c.max_queued = 64;
    c.spec_budget_bytes = 1u << 20;
    RequestTable t(c);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> done{0};
    std::vector<std::thread> workers;
    for (int w = 0; w < 3; ++w)
        workers.emplace_back([&] {
            BlockKey k{};
            while (!stop.load()) {
                if (!t.next(k)) {
                    std::this_thread::yield();
                    continue;
                }
                t.advance(k, (k.block % 7) ? ReqState::Decoding : ReqState::Failed);
                if (k.block % 7) t.advance(k, ReqState::CpuReady);
                done.fetch_add(1);
            }
        });
    std::vector<std::thread> subs;
    for (int s = 0; s < 3; ++s)
        subs.emplace_back([&, s] {
            for (uint32_t i = 0; i < 2000; ++i)
                t.submit({static_cast<uint64_t>(i % 50), i % 300}, s == 0 ? ReqClass::Demand : ReqClass::Speculative, 100);
        });
    for (auto& th : subs) th.join();
    while (t.queued()) std::this_thread::yield();
    stop = true;
    for (auto& th : workers) th.join();
    const auto st = t.stats();
    uint64_t live = 0;
    for (int i = 0; i < io::kReqStates; ++i) live += st.in_state[i];
    CHECK(st.in_state[static_cast<int>(ReqState::Queued)] == 0);
    CHECK(st.in_state[static_cast<int>(ReqState::Reading)] == 0 && st.in_state[static_cast<int>(ReqState::Decoding)] == 0);
    CHECK(live > 0 && done.load() > 0);
    CHECK(t.spec_bytes() == 0);
    CHECK(st.max_spec_queued_seen <= c.max_queued);   // speculative work stays bounded; demand may overflow (counted)
    CHECK(st.max_queued_seen <= c.max_queued || st.overflow > 0);
}
