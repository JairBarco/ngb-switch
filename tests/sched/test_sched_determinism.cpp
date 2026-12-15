// SPDX-License-Identifier: GPL-3.0-or-later
// Determinism and replay: the same program and config give the same trace, run after run and on every fiber backend.
// Also: one-guest-thread-at-a-time invariant, stress, host-clock smoke test, thread churn.
#define NGB_TEST_NAME "test_sched_determinism"
#include <atomic>

#include "sched_test.hpp"

using namespace schedtest;

TEST(every_scenario_replays_bit_for_bit) {
    for (const std::string& name : scenario_names()) {
        uint64_t ref = 0;
        std::string ref_csv;
        FOR_EACH_BACKEND(b) {
            for (int rep = 0; rep < 2; ++rep) {
                ScenarioResult r = run_scenario(name, cfg(b), 7);
                CHECK(r.ok);
                CHECK(!r.csv.empty());
                if (ref == 0) { ref = r.hash; ref_csv = r.csv; continue; }
                if (r.hash != ref) {
                    std::vector<TraceRecord> a, bb;
                    parse_csv(ref_csv, &a, nullptr);
                    parse_csv(r.csv, &bb, nullptr);
                    const CompareResult c = compare_traces(a, bb, CompareMode::Exact);
                    std::printf("  %s/%s rep %d: %s\n    a: %s\n    b: %s\n", name.c_str(), to_string(b), rep,
                                c.summary.c_str(), c.a_line.c_str(), c.b_line.c_str());
                }
                CHECK(r.hash == ref);
            }
        }
    }
}

TEST(golden_hashes_hold_on_this_platform) {
    // Recorded on macOS arm64 + clang; CI checks them on Linux x86_64 + gcc and Linux arm64. A mismatch means the
    // schedule changed: either a bug or an intended change (then update scenario_golden_hash in the same PR).
    FOR_EACH_BACKEND(b) {
        for (const std::string& name : scenario_names()) {
            const ScenarioResult r = run_scenario(name, cfg(b), 7);
            if (r.hash != scenario_golden_hash(name))
                std::printf("  %s/%s: hash %016llx, golden %016llx\n", name.c_str(), to_string(b),
                            static_cast<unsigned long long>(r.hash),
                            static_cast<unsigned long long>(scenario_golden_hash(name)));
            CHECK(r.hash == scenario_golden_hash(name));
        }
    }
}

TEST(mixed_seeds_differ_and_all_complete) {
    FOR_EACH_BACKEND(b) {
        std::vector<uint64_t> hashes;
        for (uint32_t seed = 1; seed <= 6; ++seed) {
            ScenarioResult r = scenario_mixed(cfg(b), seed, 10, 150);
            CHECK(r.ok);
            CHECK(r.stats.switches > 100);
            hashes.push_back(r.hash);
        }
        for (std::size_t i = 0; i < hashes.size(); ++i)
            for (std::size_t j = i + 1; j < hashes.size(); ++j) CHECK(hashes[i] != hashes[j]);
    }
}

TEST(config_changes_are_visible_to_the_replay_checker) {
    FOR_EACH_BACKEND(b) {
        Config a = cfg(b), c = cfg(b);
        c.poll_interval = 16;  // finer preemption points: async wakes land earlier
        ScenarioResult ra = scenario_mixed(a, 3), rc = scenario_mixed(c, 3);
        CHECK(ra.ok && rc.ok);
        std::vector<TraceRecord> ta, tc;
        CHECK(parse_csv(ra.csv, &ta, nullptr));
        CHECK(parse_csv(rc.csv, &tc, nullptr));
        const CompareResult exact = compare_traces(ta, tc, CompareMode::Exact);
        CHECK(!exact.equal);
        CHECK(exact.first_diff > 0);  // the runs agree on a prefix, then diverge
    }
}

TEST(only_one_guest_thread_runs_at_a_time) {
    FOR_EACH_BACKEND(b) {
        Scheduler s(cfg(b));
        std::atomic<int> running{0};
        std::atomic<int> violations{0};
        std::atomic<int> steps{0};
        ngb_handle sem, h;
        s.create_semaphore(2, 2, &sem);
        for (int i = 0; i < 16; ++i) {
            s.create_thread([&, i] {
                for (int k = 0; k < 200; ++k) {
                    if (running.fetch_add(1) != 0) violations.fetch_add(1);
                    volatile int spin = 0;
                    for (int j = 0; j < 200; ++j) spin = spin + j;
                    steps.fetch_add(1);
                    running.fetch_sub(1);
                    switch ((k + i) % 4) {
                        case 0: s.consume(us(30)); break;
                        case 1: s.yield(); break;
                        case 2: s.wait(sem, false, nullptr); s.consume(us(10)); s.release_semaphore(sem, 1, 0, nullptr); break;
                        default: for (int j = 0; j < 100; ++j) ngb_sched_checkpoint();
                    }
                }
            }, 6 + i % 5, &h);
            s.close(h);
        }
        CHECK(s.run() == RunResult::AllExited);
        CHECK(violations.load() == 0);
        CHECK(steps.load() == 16 * 200);
    }
}

TEST(producer_consumer_stress) {
    FOR_EACH_BACKEND(b) {
        ScenarioResult r = scenario_prodcons(cfg(b), 8, 8, 4000);
        CHECK(r.ok);
        CHECK(r.values[0] == 4000 && r.values[1] == 4000);
    }
}

TEST(frame_loop_keeps_vblank_cadence) {
    FOR_EACH_BACKEND(b) {
        ScenarioResult light = scenario_frame_loop(cfg(b), 120, ms(10), ms(4));
        CHECK(light.ok);
        CHECK(light.values[2] <= 16'666'667 + 200'000);  // one vblank per frame (+ jitter: audio, prio 15, may hold the CPU 0.2 ms)
        ScenarioResult heavy = scenario_frame_loop(cfg(b), 60, ms(20), ms(4));
        CHECK(heavy.ok);
        CHECK(heavy.values[2] >= 2 * 16'666'667 - 200'000);  // over budget: frames take two vblanks
    }
}

TEST(host_clock_mode_completes) {
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.clock = ClockMode::Host;
        ScenarioResult r = scenario_mixed(c, 11, 6, 40);
        CHECK(r.ok);
        ScenarioResult p = scenario_prodcons(c, 2, 2, 200);
        CHECK(p.ok);
    }
}

TEST(thread_churn_reaps_fibers) {
    FOR_EACH_BACKEND(b) {
        Config c = cfg(b);
        c.trace = false;
        c.max_threads = 4;
        Scheduler s(c);
        int created = 0, ran = 0;
        ngb_handle h;
        s.create_thread([&] {
            for (int i = 0; i < 2000; ++i) {
                ngb_handle t;
                if (s.create_thread([&] { ++ran; }, 9, &t) != NGB_STATUS_SUCCESS) break;
                ++created;
                s.close(t);
            }
        }, 8, &h);
        CHECK(s.run() == RunResult::AllExited);
        CHECK(created == 2000);
        CHECK(ran == 2000);
    }
}
