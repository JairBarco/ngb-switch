// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-sched: runs the guest-thread scheduler on a real Switch (asm fiber backend, own aarch64 context switch).
//   1. Replay check: every synthetic scenario must reproduce the trace hash recorded on the host (simulated clock).
//   2. Micro-bench: fiber round trip, scheduler switch (event ping-pong, yield), checkpoint cost per poll interval.
// Writes sched.csv (timings and hashes only) and one trace CSV per scenario to sdmc:/switch/ngb-sched/.
// No game data, no clock or console state changes.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <string>
#include <vector>

#include <switch.h>

#include "ngb/version.h"
#include "scenarios.hpp"
#include "scheduler.hpp"

using namespace ngb::sched;

namespace {

const char* kDir = "sdmc:/switch/ngb-sched";

int64_t now_ns() { return static_cast<int64_t>(armTicksToNs(armGetSystemTick())); }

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

double bench_raw(long iters) {
    auto be = make_backend(BackendKind::Asm);
    RawCtx c{be.get(), nullptr, be->main_fiber(), iters};
    c.self = be->create(&raw_entry, &c, 64 * 1024);
    const int64_t t0 = now_ns();
    for (long i = 0; i < iters; ++i) be->switch_to(c.main, c.self);
    const int64_t t1 = now_ns();
    be->switch_to(c.main, c.self);
    be->destroy(c.self);
    return static_cast<double>(t1 - t0) / static_cast<double>(iters);
}

double bench_pingpong(long iters, bool yield_only) {
    Config cfg;
    Scheduler s(cfg);
    ngb_handle ea, eb, h;
    s.create_event(false, false, &ea);
    s.create_event(false, false, &eb);
    if (yield_only) {
        s.create_thread([&] { for (long i = 0; i < iters; ++i) s.yield(); }, 8, &h);
        s.create_thread([&] { for (long i = 0; i < iters; ++i) s.yield(); }, 8, &h);
    } else {
        s.create_thread([&] { for (long i = 0; i < iters; ++i) { s.set_event(eb, 0, nullptr); s.wait(ea, false, nullptr); } }, 8, &h);
        s.create_thread([&] { for (long i = 0; i < iters; ++i) { s.wait(eb, false, nullptr); s.set_event(ea, 0, nullptr); } }, 8, &h);
    }
    const int64_t t0 = now_ns();
    s.run();
    const int64_t t1 = now_ns();
    return static_cast<double>(t1 - t0) / static_cast<double>(s.stats().switches);
}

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
__attribute__((noinline)) void loop_cp(long n) {
    uint32_t x = 1;
    for (long i = 0; i < n; ++i) { x = body(x); ngb_sched_checkpoint(); }
    g_sink = x;
}

double bench_checkpoint(long n, int poll, bool with_cp, ClockMode clock) {
    Config cfg;
    cfg.poll_interval = poll;
    cfg.clock = clock;
    Scheduler s(cfg);
    ngb_handle h;
    int64_t t0 = 0, t1 = 0;
    s.create_thread([&] {
        t0 = now_ns();
        if (with_cp) loop_cp(n); else loop_plain(n);
        t1 = now_ns();
    }, 8, &h);
    s.run();
    return static_cast<double>(t1 - t0) / static_cast<double>(n);
}

void write_file(const std::string& path, const std::string& text) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}

}  // namespace

int main(int, char**) {
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    mkdir("sdmc:/switch", 0777);
    mkdir(kDir, 0777);

    char ver[64];
    ngb_version_string(ver, sizeof ver);
    printf("%s ngb-sched: guest-thread scheduler self-test (synthetic, no game data)\n\n", ver);
    consoleUpdate(nullptr);
    std::string csv = "kind,name,variant,value,expected,ok\n";
    int failures = 0;

    for (const std::string& name : scenario_names()) {
        Config cfg;
        cfg.trace = true;
        const ScenarioResult r = run_scenario(name, cfg, 7);
        const uint64_t golden = scenario_golden_hash(name);
        const bool ok = r.ok && r.hash == golden;
        failures += ok ? 0 : 1;
        printf("replay %-13s hash %016llx  golden %016llx  %s\n", name.c_str(), (unsigned long long)r.hash,
               (unsigned long long)golden, ok ? "OK" : "MISMATCH");
        char line[200];
        snprintf(line, sizeof line, "replay,%s,-,%016llx,%016llx,%d\n", name.c_str(), (unsigned long long)r.hash,
                 (unsigned long long)golden, ok ? 1 : 0);
        csv += line;
        write_file(std::string(kDir) + "/trace-" + name + ".csv", r.csv);
        consoleUpdate(nullptr);
    }

    printf("\nbench (ns; median of 5)\n");
    consoleUpdate(nullptr);
    auto median5 = [](auto fn) {
        double v[5];
        for (double& x : v) x = fn();
        for (int i = 0; i < 5; ++i)
            for (int j = i + 1; j < 5; ++j)
                if (v[j] < v[i]) { double t = v[i]; v[i] = v[j]; v[j] = t; }
        return v[2];
    };
    struct Item { std::string name, variant; double v; };
    std::vector<Item> items;
    items.push_back({"B1 raw fiber round trip", "asm", median5([] { return bench_raw(200000); })});
    items.push_back({"B2 event ping-pong ns/switch", "asm", median5([] { return bench_pingpong(100000, false); })});
    items.push_back({"B3 yield ns/switch", "asm", median5([] { return bench_pingpong(100000, true); })});
    const double base = median5([] { return bench_checkpoint(5000000, 64, false, ClockMode::Simulated); });
    items.push_back({"B4 no checkpoint ns/iter", "-", base});
    for (int p : {1, 4, 16, 64, 256, 1024}) {
        items.push_back({"B4 checkpoint sim ns/iter", "poll " + std::to_string(p),
                         median5([p] { return bench_checkpoint(5000000, p, true, ClockMode::Simulated); })});
        items.push_back({"B4 checkpoint host ns/iter", "poll " + std::to_string(p),
                         median5([p] { return bench_checkpoint(5000000, p, true, ClockMode::Host); })});
    }
    for (const Item& it : items) {
        printf("%-30s %-9s %10.2f\n", it.name.c_str(), it.variant.c_str(), it.v);
        char line[200];
        snprintf(line, sizeof line, "bench,%s,%s,%.3f,,\n", it.name.c_str(), it.variant.c_str(), it.v);
        csv += line;
    }
    write_file(std::string(kDir) + "/sched.csv", csv);
    printf("\n%s. Results in %s/sched.csv. Press + to exit.\n", failures ? "REPLAY MISMATCH" : "All replays match",
           kDir);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    return 0;
}
