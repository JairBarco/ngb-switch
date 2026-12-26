// SPDX-License-Identifier: GPL-3.0-or-later
// Property tests of the scheduler on seeded random programs (Lex audit R28): properties that must hold for any program, not
// one scripted schedule. Every seed runs on every available fiber backend.
//   1. Sleepers wake in order of their wake-up time (ties: creation order), never before it, and the guest clock never goes back.
//   2. The same seed gives the same trace hash, run after run and on both backends (determinism, including the random choices).
//   3. A set of equal-priority CPU burners all finish, their total CPU time is conserved, and no thread finishes before its work.
#define NGB_TEST_NAME "test_sched_property"
#include <algorithm>
#include <cstdint>
#include <utility>

#include "sched_test.hpp"

using namespace schedtest;

namespace {
// splitmix64: a tiny generator whose output does not depend on the C++ library.
struct Rng {
    uint64_t s;
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    int64_t range(int64_t lo, int64_t hi) { return lo + static_cast<int64_t>(next() % static_cast<uint64_t>(hi - lo + 1)); }
};

struct SleepRun {
    std::vector<int> order;                  // thread index in wake order
    std::vector<int64_t> woke_at, asked;     // per thread
    std::vector<int64_t> clock_seen;         // guest clock at each wake, in wake order
    uint64_t hash = 0;
    bool ok = false;
};

SleepRun run_sleepers(ngb::sched::BackendKind b, uint64_t seed, int n) {
    SleepRun r;
    Rng rng{seed};
    r.asked.resize(static_cast<std::size_t>(n));
    r.woke_at.assign(static_cast<std::size_t>(n), -1);
    Scheduler s(cfg(b));
    for (int i = 0; i < n; ++i) {
        r.asked[static_cast<std::size_t>(i)] = ms(rng.range(1, 200));   // whole ms, so ties happen
        ngb_handle h;
        s.create_thread([&, i] {
            s.sleep_ns(r.asked[static_cast<std::size_t>(i)]);
            r.woke_at[static_cast<std::size_t>(i)] = s.now_ns();
            r.order.push_back(i);
            r.clock_seen.push_back(s.now_ns());
        }, 8, &h, "S");
    }
    r.ok = s.run() == RunResult::AllExited;
    r.hash = trace_hash(s.trace().records());
    return r;
}
}  // namespace

TEST(sleepers_wake_in_deadline_order_and_never_early) {
    for (uint64_t seed = 1; seed <= 25; ++seed) {
        FOR_EACH_BACKEND(b) {
            const int n = 3 + static_cast<int>(seed % 14);
            const SleepRun r = run_sleepers(b, seed, n);
            CHECK(r.ok);
            CHECK(static_cast<int>(r.order.size()) == n);
            for (int i = 0; i < n; ++i) CHECK(r.woke_at[static_cast<std::size_t>(i)] >= r.asked[static_cast<std::size_t>(i)]);   // never early
            CHECK(std::is_sorted(r.clock_seen.begin(), r.clock_seen.end()));   // the guest clock never goes back
            for (std::size_t k = 1; k < r.order.size(); ++k) {   // deadline order, ties by creation order
                const int a = r.order[k - 1], c = r.order[k];
                const int64_t da = r.asked[static_cast<std::size_t>(a)], dc = r.asked[static_cast<std::size_t>(c)];
                CHECK(da < dc || (da == dc && a < c));
            }
        }
    }
}

TEST(same_seed_same_trace_on_every_backend) {
    for (uint64_t seed = 100; seed < 112; ++seed) {
        uint64_t ref = 0;
        FOR_EACH_BACKEND(b) {
            for (int rep = 0; rep < 2; ++rep) {
                const SleepRun r = run_sleepers(b, seed, 12);
                CHECK(r.ok);
                if (ref == 0) ref = r.hash;
                CHECK(r.hash == ref);
            }
        }
    }
}

TEST(equal_priority_burners_all_finish_and_cpu_time_is_conserved) {
    for (uint64_t seed = 200; seed < 215; ++seed) {
        FOR_EACH_BACKEND(b) {
            Rng rng{seed};
            const int n = 2 + static_cast<int>(seed % 5);
            std::vector<int64_t> work(static_cast<std::size_t>(n)), done(static_cast<std::size_t>(n), -1);
            int64_t total = 0;
            for (auto& w : work) { w = ms(rng.range(1, 60)); total += w; }
            Scheduler s(cfg(b));
            for (int i = 0; i < n; ++i) {
                ngb_handle h;
                s.create_thread([&, i] {
                    s.consume(work[static_cast<std::size_t>(i)]);
                    done[static_cast<std::size_t>(i)] = s.now_ns();
                }, 8, &h, "B");
            }
            CHECK(s.run() == RunResult::AllExited);
            int64_t last = 0;
            for (int i = 0; i < n; ++i) {
                CHECK(done[static_cast<std::size_t>(i)] >= work[static_cast<std::size_t>(i)]);   // not before its own work
                last = std::max(last, done[static_cast<std::size_t>(i)]);
            }
            CHECK(last == total);   // one CPU: the last finisher ends exactly when all the work is done (no idle gaps, no loss)
        }
    }
}
