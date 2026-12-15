// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-sched-bench: cost of the scheduler's mechanisms on the host it runs on (a proxy for the Switch, label (P)).
//   B1 raw fiber round trip (backend only)          B2 scheduler switch via event ping-pong (set + wait)
//   B3 scheduler switch via yield                    B4 checkpoint cost per back-edge vs poll interval
//   B5 asynchronous wake latency (host clock, interrupt from another host thread) vs poll interval
// Each measurement is repeated (interleaved rounds) and reported as median and min; CSV with --csv <path>.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "scheduler.hpp"

using namespace ngb::sched;

namespace {

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Row {
    std::string id, variant, unit;
    std::vector<double> samples;
    double median() const {
        std::vector<double> s = samples;
        std::sort(s.begin(), s.end());
        return s.empty() ? 0 : s[s.size() / 2];
    }
    double min() const { return samples.empty() ? 0 : *std::min_element(samples.begin(), samples.end()); }
    double pct(double p) const {
        std::vector<double> s = samples;
        std::sort(s.begin(), s.end());
        if (s.empty()) return 0;
        return s[std::min(s.size() - 1, static_cast<std::size_t>(p * static_cast<double>(s.size())))];
    }
};

std::vector<Row> g_rows;
Row& row(const std::string& id, const std::string& variant, const std::string& unit) {
    for (auto& r : g_rows)
        if (r.id == id && r.variant == variant) return r;
    g_rows.push_back(Row{id, variant, unit, {}});
    return g_rows.back();
}

// ---- B1 raw fiber round trip ----
struct RawCtx {
    FiberBackend* be;
    Fiber* self;
    Fiber* main;
    long iters;
};
void raw_entry(void* p) {
    auto* c = static_cast<RawCtx*>(p);
    for (long i = 0; i < c->iters; ++i) c->be->switch_to(c->self, c->main);
    c->be->exit_to(c->self, c->main);
}
double bench_raw(BackendKind k, long iters) {
    auto be = make_backend(k);
    RawCtx c{be.get(), nullptr, be->main_fiber(), iters};
    c.self = be->create(&raw_entry, &c, 64 * 1024);
    const int64_t t0 = now_ns();
    for (long i = 0; i < iters; ++i) be->switch_to(c.main, c.self);
    const int64_t t1 = now_ns();
    be->switch_to(c.main, c.self);  // let it finish
    be->destroy(c.self);
    return static_cast<double>(t1 - t0) / static_cast<double>(iters);
}

// ---- B2/B3 scheduler switches ----
double bench_pingpong(BackendKind k, long iters, bool trace) {
    Config cfg;
    cfg.backend = k;
    cfg.trace = trace;
    Scheduler s(cfg);
    ngb_handle ea, eb, h;
    s.create_event(false, false, &ea);
    s.create_event(false, false, &eb);
    s.create_thread([&] { for (long i = 0; i < iters; ++i) { s.set_event(eb, 0, nullptr); s.wait(ea, false, nullptr); } }, 8, &h);
    s.create_thread([&] { for (long i = 0; i < iters; ++i) { s.wait(eb, false, nullptr); s.set_event(ea, 0, nullptr); } }, 8, &h);
    const int64_t t0 = now_ns();
    s.run();
    const int64_t t1 = now_ns();
    return static_cast<double>(t1 - t0) / static_cast<double>(s.stats().switches);
}

double bench_yield(BackendKind k, long iters) {
    Config cfg;
    cfg.backend = k;
    Scheduler s(cfg);
    ngb_handle h;
    s.create_thread([&] { for (long i = 0; i < iters; ++i) s.yield(); }, 8, &h);
    s.create_thread([&] { for (long i = 0; i < iters; ++i) s.yield(); }, 8, &h);
    const int64_t t0 = now_ns();
    s.run();
    const int64_t t1 = now_ns();
    return static_cast<double>(t1 - t0) / static_cast<double>(s.stats().switches);
}

// ---- B4 checkpoint cost ----
// The loop body stands in for one guest basic block between back-edges: 8 dependent multiply-adds.
inline uint32_t body(uint32_t x) {
    for (int j = 0; j < 8; ++j) {
        x = x * 1664525u + 1013904223u;
        __asm__ volatile("" : "+r"(x));
    }
    return x;
}
volatile uint32_t g_sink;

__attribute__((noinline)) void loop_plain(long n) {
    uint32_t x = 1;
    for (long i = 0; i < n; ++i) x = body(x);
    g_sink = x;
}
__attribute__((noinline)) void loop_checkpoint(long n) {
    uint32_t x = 1;
    for (long i = 0; i < n; ++i) {
        x = body(x);
        ngb_sched_checkpoint();
    }
    g_sink = x;
}

double bench_checkpoint(BackendKind k, long n, int poll, bool with_cp, ClockMode clock) {
    Config cfg;
    cfg.backend = k;
    cfg.poll_interval = poll;
    cfg.clock = clock;
    Scheduler s(cfg);
    ngb_handle h;
    int64_t t0 = 0, t1 = 0;
    s.create_thread([&] {
        t0 = now_ns();
        if (with_cp) loop_checkpoint(n); else loop_plain(n);
        t1 = now_ns();
    }, 8, &h);
    s.run();
    return static_cast<double>(t1 - t0) / static_cast<double>(n);
}

// ---- B5 async wake latency on the host clock ----
struct LatCtx {
    Scheduler* s;
    ngb_handle ev;
    std::atomic<int64_t> raised_at{0};
    std::vector<double> lat_us;
    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
};
void bench_latency(BackendKind k, int poll, int samples, Row& r) {
    Config cfg;
    cfg.backend = k;
    cfg.poll_interval = poll;
    cfg.clock = ClockMode::Host;
    Scheduler s(cfg);
    LatCtx c;
    c.s = &s;
    s.create_event(false, false, &c.ev);
    s.connect_interrupt(1, [](void* p, uint32_t) {
        auto* cc = static_cast<LatCtx*>(p);
        cc->s->set_event(cc->ev, 0, nullptr);
    }, &c);
    ngb_handle h;
    s.create_thread([&] {
        for (int i = 0; i < samples; ++i) {
            c.ready = true;
            s.wait(c.ev, false, nullptr);
            c.lat_us.push_back(static_cast<double>(now_ns() - c.raised_at.load()) / 1000.0);
        }
        c.stop = true;
    }, 12, &h);
    s.create_thread([&] {  // CPU-bound low-priority guest code with back-edge checkpoints
        while (!c.stop.load(std::memory_order_relaxed)) loop_checkpoint(1000);
    }, 4, &h);
    std::thread irq([&] {
        uint32_t rnd = 12345;
        while (!c.stop.load()) {
            while (!c.ready.load() && !c.stop.load()) std::this_thread::yield();
            if (c.stop.load()) break;
            rnd = rnd * 1664525u + 1013904223u;
            std::this_thread::sleep_for(std::chrono::microseconds(200 + rnd % 800));
            c.ready = false;
            c.raised_at = now_ns();
            s.raise_interrupt(1);
        }
    });
    s.run();
    irq.join();
    for (double v : c.lat_us) r.samples.push_back(v);
}

}  // namespace

int main(int argc, char** argv) {
    const char* csv = nullptr;
    int rounds = 7;
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--csv") && i + 1 < argc) csv = argv[++i];
        else if (!std::strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--quick")) quick = true;
    }
    if (quick) rounds = 3;
    const long kRaw = quick ? 20'000 : 200'000;
    const long kPing = quick ? 10'000 : 100'000;
    const long kThreadIters = quick ? 2'000 : 10'000;  // the threads backend is ~1000x slower
    const long kLoop = quick ? 2'000'000 : 20'000'000;
    const int polls[] = {1, 4, 16, 64, 256, 1024, 4096};

    std::vector<BackendKind> bks;
    for (BackendKind k : {BackendKind::Asm, BackendKind::Threads})
        if (backend_available(k)) bks.push_back(k);

    for (int round = 0; round < rounds; ++round) {
        for (BackendKind k : bks) {
            const bool slow = k == BackendKind::Threads;
            const std::string b = to_string(k);
            row("B1 raw fiber round trip", b, "ns/round trip").samples.push_back(bench_raw(k, slow ? kThreadIters : kRaw));
            row("B2 event ping-pong", b, "ns/switch").samples.push_back(bench_pingpong(k, slow ? kThreadIters : kPing, false));
            row("B2 event ping-pong, trace on", b, "ns/switch").samples.push_back(bench_pingpong(k, slow ? kThreadIters : kPing, true));
            row("B3 yield", b, "ns/switch").samples.push_back(bench_yield(k, slow ? kThreadIters : kPing));
        }
        const BackendKind k = bks.front();
        // ABBA order within the round for the loop variants.
        const double plain_a = bench_checkpoint(k, kLoop, 64, false, ClockMode::Simulated);
        for (int p : polls) {
            row("B4 checkpoint, sim clock", "poll " + std::to_string(p), "ns/iteration")
                .samples.push_back(bench_checkpoint(k, kLoop, p, true, ClockMode::Simulated));
            row("B4 checkpoint, host clock", "poll " + std::to_string(p), "ns/iteration")
                .samples.push_back(bench_checkpoint(k, kLoop, p, true, ClockMode::Host));
        }
        const double plain_b = bench_checkpoint(k, kLoop, 64, false, ClockMode::Simulated);
        row("B4 no checkpoint (baseline)", "-", "ns/iteration").samples.push_back((plain_a + plain_b) / 2);
    }
    for (int p : {16, 64, 256, 1024, 4096})
        bench_latency(bks.front(), p, quick ? 50 : 300, row("B5 async wake latency, host clock", "poll " + std::to_string(p), "us"));

    std::printf("ngb-sched-bench (proxy (P): relative numbers on this host only; rounds=%d)\n", rounds);
    std::printf("%-36s %-10s %-14s %12s %12s %12s\n", "bench", "variant", "unit", "median", "min/p50", "max/p99");
    const double base = row("B4 no checkpoint (baseline)", "-", "ns/iteration").median();
    for (const Row& r : g_rows) {
        const bool lat = r.id.rfind("B5", 0) == 0;
        std::printf("%-36s %-10s %-14s %12.2f %12.2f %12.2f", r.id.c_str(), r.variant.c_str(), r.unit.c_str(),
                    r.median(), lat ? r.pct(0.5) : r.min(), lat ? r.pct(0.99) : r.pct(1.0));
        if (r.id.rfind("B4 checkpoint", 0) == 0) std::printf("   overhead %+.2f ns (%+.1f %%)", r.median() - base, 100.0 * (r.median() / base - 1));
        std::printf("\n");
    }
    if (csv) {
        FILE* f = std::fopen(csv, "w");
        if (!f) { std::perror(csv); return 1; }
        std::fprintf(f, "bench,variant,unit,median,min,p99,samples\n");
        for (const Row& r : g_rows)
            std::fprintf(f, "%s,%s,%s,%.3f,%.3f,%.3f,%zu\n", r.id.c_str(), r.variant.c_str(), r.unit.c_str(), r.median(),
                         r.min(), r.pct(0.99), r.samples.size());
        std::fclose(f);
    }
    return 0;
}
