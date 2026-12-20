// SPDX-License-Identifier: GPL-3.0-or-later
// PgraphTap producer cost (local bench, not in CI): the pusher thread records methods while the render thread drains
// them, shaped like a fight frame (about 50,000 methods per flip, the consumer slower per method than the producer).
// Prints producer ns per method (wall and thread CPU) and the consumer's; median of the rounds.
#include "../../src/pgraph/pgraph_tap.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

using ngb::pgraph::PgraphTap;

namespace {
double thread_cpu_ns() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return double(ts.tv_sec) * 1e9 + double(ts.tv_nsec);
}
struct Drain final : PgraphTap::Consumer {
    std::uint64_t sum = 0;
    unsigned work = 0;  // simulated decode cost per method (dependent ALU chain)
    void method(std::uint32_t, std::uint32_t, std::uint32_t p) override { sum += p; }
    void batch(const Item* m, std::size_t n) override {
        for (std::size_t i = 0; i < n; ++i) {
            std::uint64_t x = m[i].param;
            for (unsigned k = 0; k < work; ++k) x = x * 6364136223846793005ull + 1442695040888963407ull;
            sum += x;
            if ((i & 63) == 63) beat();
        }
        beat();
    }
};
}  // namespace

int main(int argc, char** argv) {
    const unsigned rounds = argc > 1 ? unsigned(std::atoi(argv[1])) : 7;
    const unsigned work = argc > 2 ? unsigned(std::atoi(argv[2])) : 8;
    const std::uint64_t n = 20'000'000;
    std::vector<double> wall, cpu;
    for (unsigned r = 0; r < rounds; ++r) {
        PgraphTap tap(PgraphTap::Options{20, 0});  // no flip waits: steady recording
        Drain d;
        d.work = work;
        tap.start(&d);
        const auto t0 = std::chrono::steady_clock::now();
        const double c0 = thread_cpu_ns();
        for (std::uint64_t i = 0; i < n; ++i) tap.method(ngb::dev::Nv2aMethod{0, 0x97, 0x1800, std::uint32_t(i), true});
        const double c1 = thread_cpu_ns();
        const auto t1 = std::chrono::steady_clock::now();
        tap.stop();
        wall.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count() / double(n));
        cpu.push_back((c1 - c0) / double(n));
        if (tap.counters().dropped) std::printf("dropped=%llu\n", (unsigned long long)tap.counters().dropped);
    }
    std::sort(wall.begin(), wall.end());
    std::sort(cpu.begin(), cpu.end());
    std::printf("pgraph_tap producer: %.2f ns/method wall, %.2f ns/method cpu (median of %u, consumer work %u)\n",
                wall[rounds / 2], cpu[rounds / 2], rounds, work);
    return 0;
}
