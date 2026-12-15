// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-rt-bench: runtime hot paths that sit between lifted game code and the platform (ADR 0021, gate G0).
// Everything is synthetic; numbers are proxy (P) on the host that runs it, never Switch numbers.
//   R1 guest-memory list walk    shim (kshim::GuestMemory) / fast (perf::GuestMemFast, checked) / window (unchecked)
//   R2 push-buffer style parse   same three accessors, sequential command words (NV2A FIFO-like shape)
//   R3 kshim call                dispatch_icall through Kernel::call for a few hot exports, and Kernel::tick alone
//   R4 lifted call ABI           how eax/ecx/edx/esp cross a call (rt_cc.hpp)
//   R6 audio mix                 platform::Mixer, 16.7 ms of 48 kHz stereo output with N resampled voices
// Protocol: every variant of a bench runs in each round, forward order on even rounds and reverse on odd ones; round
// 0 is warm-up and dropped; medians over rounds. Within one bench, variants must give the same checksum (oracle);
// a mismatch exits with status 2. CSV columns match ngb-sched-bench: bench,variant,unit,median,min,p99,samples.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "audio_mixer.hpp"
#include "binding.hpp"
#include "guest_mem_fast.hpp"
#include "kernel.hpp"
#include "rt_cc.hpp"
#include "sched_stub.hpp"
#include "vfs.hpp"

using namespace ngb;

namespace {

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

volatile uint64_t g_sink;  // keeps results alive

struct Variant {
    std::string name;
    std::function<uint64_t()> run;  // one repetition; returns the checksum
    std::vector<double> samples;
    uint64_t checksum = 0;
    bool have_checksum = false;
};

struct Bench {
    std::string id, unit;
    double ops = 1;       // operations per repetition (samples are ns / ops * unit_scale)
    double unit_scale = 1;  // 1 for ns/op, 1e-3 for us/op
    bool oracle = true;
    std::vector<Variant> variants;
};

struct Options {
    int rounds = 7;
    double scale = 1.0;
    std::string csv;
    std::string only;
};

double pct(std::vector<double> s, double p) {
    if (s.empty()) return 0;
    std::sort(s.begin(), s.end());
    return s[std::min(s.size() - 1, static_cast<size_t>(p * static_cast<double>(s.size())))];
}

bool run_bench(Bench& b, int rounds) {
    bool ok = true;
    for (int r = 0; r <= rounds; ++r) {
        const size_t n = b.variants.size();
        for (size_t j = 0; j < n; ++j) {
            Variant& v = b.variants[(r % 2) ? n - 1 - j : j];
            const int64_t t0 = now_ns();
            const uint64_t c = v.run();
            const int64_t t1 = now_ns();
            g_sink = c;
            if (!v.have_checksum) { v.checksum = c; v.have_checksum = true; }
            else if (v.checksum != c) { std::fprintf(stderr, "%s/%s: checksum changed between reps\n", b.id.c_str(), v.name.c_str()); ok = false; }
            if (r > 0) v.samples.push_back(double(t1 - t0) / b.ops * b.unit_scale);
        }
    }
    if (b.oracle)
        for (auto& v : b.variants)
            if (v.checksum != b.variants[0].checksum) {
                std::fprintf(stderr, "%s: variant %s checksum %llx != baseline %s %llx\n", b.id.c_str(), v.name.c_str(),
                             (unsigned long long)v.checksum, b.variants[0].name.c_str(),
                             (unsigned long long)b.variants[0].checksum);
                ok = false;
            }
    return ok;
}

// ---------------- R1 / R2: guest memory ----------------
constexpr uint32_t kWindow = 16u << 20, kRam = 8u << 20;
constexpr uint32_t kListVa = 0x100000, kPbVa = 0x400000;

struct GuestMemSetup {
    kshim::Diag diag;
    kshim::GuestMemory slow{kWindow, kRam, diag};
    perf::GuestMemFast fast{slow.host_base(), slow.window(), slow.ram()};
    uint32_t nodes = 0, pb_words = 0;

    GuestMemSetup(uint32_t n_nodes, uint32_t n_pb_words) : nodes(n_nodes), pb_words(n_pb_words) {
        diag.sink = [](kshim::Sev, const std::string&) {};
        // R1: a random cyclic permutation of 16-byte nodes {next, a, b, out}.
        std::vector<uint32_t> order(nodes);
        for (uint32_t i = 0; i < nodes; ++i) order[i] = i;
        std::mt19937 rng(42);
        std::shuffle(order.begin() + 1, order.end(), rng);
        for (uint32_t i = 0; i < nodes; ++i) {
            const uint32_t va = kListVa + 16 * order[i];
            slow.wr32(va, kListVa + 16 * order[(i + 1) % nodes]);
            slow.wr32(va + 4, rng());
            slow.wr32(va + 8, rng());
        }
        // R2: method headers (count in bits 18..28, method in bits 2..12) followed by `count` data words.
        uint32_t w = 0;
        while (w < pb_words) {
            const uint32_t count = std::min<uint32_t>(1 + rng() % 15, pb_words - w - 1);
            if (w + 1 >= pb_words) { slow.wr32(kPbVa + 4 * w++, 0); break; }
            slow.wr32(kPbVa + 4 * w++, (count << 18) | ((rng() & 0x7FF) << 2));
            for (uint32_t k = 0; k < count; ++k) slow.wr32(kPbVa + 4 * w++, rng());
        }
    }
};

template <class Rd, class Wr>
uint64_t list_walk(uint32_t nodes, Rd rd, Wr wr) {
    uint32_t va = kListVa;
    uint64_t acc = 0;
    for (uint32_t i = 0; i < nodes; ++i) {
        const uint32_t next = rd(va), a = rd(va + 4), b = rd(va + 8);
        wr(va + 12, a + b);
        acc = acc * 31 + (a ^ b);
        va = next;
    }
    return acc ^ va;
}

// Throughput-shaped like a real FIFO parser: each data word lands in a state array indexed by method (the HLE
// state shadow), so the loop is bound by loads and stores, not by a dependency chain that would hide the accessor.
template <class Rd>
uint64_t pb_parse(uint32_t words, Rd rd) {
    static uint32_t state[0x800];
    uint32_t w = 0, methods = 0;
    while (w < words) {
        const uint32_t h = rd(kPbVa + 4 * w++);
        const uint32_t count = (h >> 18) & 0x7FF, method = (h >> 2) & 0x7FF;
        if (!count) break;
        ++methods;
        for (uint32_t k = 0; k < count && w < words; ++k) state[(method + k) & 0x7FF] = rd(kPbVa + 4 * w++);
    }
    uint64_t acc = methods;
    for (uint32_t i = 0; i < 0x800; ++i) acc = acc * 31 + state[i];
    return acc;
}

// ---------------- R3: kshim calls ----------------
struct KernelSetup {
    kshim::MemVfs vfs;
    kshim::SchedStub sched;
    kshim::Kernel k;
    uint32_t stack_top = 0, counter = 0;
    static kshim::KernelConfig cfg() {
        kshim::KernelConfig c;
        c.window = kWindow;
        c.ram = kRam;
        c.roots.root = "sd";
        c.roots.title_id = "4E470001";
        return c;
    }
    KernelSetup() : k(cfg(), vfs, sched) {
        k.diag.sink = [](kshim::Sev, const std::string&) {};
        k.diag.on_fatal = [](const std::string& m) { std::fprintf(stderr, "fatal in bench: %s\n", m.c_str()); std::exit(3); };
        const uint32_t scratch = k.mm.alloc_pages(0x10000, kshim::MemKind::System, kshim::prot::READWRITE, "rt bench");
        stack_top = scratch + 0x8000;
        counter = scratch + 0x9000;
    }
    uint64_t calls(uint32_t ordinal, long n, bool fast_arg) {
        kshim::CpuRegs r;
        uint64_t acc = 0;
        const uint32_t token = kshim::fn_token(ordinal);
        for (long i = 0; i < n; ++i) {
            r.esp = stack_top;
            k.mem.wr32(r.esp, 0x00012340);  // return address the lifted caller pushed
            if (fast_arg) r.ecx = counter;
            sched.now += 10;              // 1 us of simulated time per call
            kshim::dispatch_icall(k, token, r);
            acc += r.eax + (r.esp - stack_top);
        }
        return acc;
    }
};

// ---------------- R6: audio ----------------
struct AudioSetup {
    std::vector<std::vector<uint8_t>> pcm;
    AudioSetup() {
        for (int v = 0; v < 64; ++v) {
            std::vector<uint8_t> b(22050 * 2);  // 1 s mono s16 at 22.05 kHz, synthetic tone
            for (size_t i = 0; i < b.size() / 2; ++i) {
                const int16_t s = static_cast<int16_t>(8000 * std::sin(0.01 * double(i) * (1 + v % 7)));
                b[2 * i] = uint8_t(s);
                b[2 * i + 1] = uint8_t(uint16_t(s) >> 8);
            }
            pcm.push_back(std::move(b));
        }
    }
    uint64_t mix(int voices, int frames_of_video) {
        platform::Mixer m;
        for (int v = 0; v < voices; ++v) {
            platform::BufferDesc d;
            d.channels = 1;
            d.sample_rate = 22050;
            d.data = pcm[v].data();
            d.bytes = pcm[v].size();
            const platform::VoiceId id = m.create(d);
            m.set_volume(id, -600);
            m.set_pan(id, (v % 5 - 2) * 2000);
            m.play(id, true);
        }
        std::vector<int16_t> out(800 * 2);
        uint64_t acc = 0;
        for (int f = 0; f < frames_of_video; ++f) {
            m.mix(out.data(), 800);  // 800 frames = 16.7 ms at 48 kHz
            for (size_t i = 0; i < out.size(); i += 61) acc = acc * 3 + uint16_t(out[i]);
        }
        return acc;
    }
};

void print_and_csv(const std::vector<Bench>& benches, const Options& o) {
    std::printf("ngb-rt-bench (proxy (P): relative numbers on this host only; rounds=%d, scale=%.2f)\n", o.rounds, o.scale);
    std::printf("%-30s %-14s %-12s %12s %12s %12s\n", "bench", "variant", "unit", "median", "min", "p99");
    FILE* f = o.csv.empty() ? nullptr : std::fopen(o.csv.c_str(), "w");
    if (f) std::fprintf(f, "bench,variant,unit,median,min,p99,samples\n");
    for (const auto& b : benches)
        for (const auto& v : b.variants) {
            const double med = pct(v.samples, 0.5), mn = pct(v.samples, 0), p99 = pct(v.samples, 0.99);
            std::printf("%-30s %-14s %-12s %12.3f %12.3f %12.3f\n", b.id.c_str(), v.name.c_str(), b.unit.c_str(), med, mn, p99);
            if (f) std::fprintf(f, "%s,%s,%s,%.4f,%.4f,%.4f,%zu\n", b.id.c_str(), v.name.c_str(), b.unit.c_str(), med, mn, p99, v.samples.size());
        }
    if (f) std::fclose(f);
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--rounds" && i + 1 < argc) o.rounds = std::max(1, std::atoi(argv[++i]));
        else if (a == "--scale" && i + 1 < argc) o.scale = std::max(0.01, std::atof(argv[++i]));
        else if (a == "--csv" && i + 1 < argc) o.csv = argv[++i];
        else if (a == "--only" && i + 1 < argc) o.only = argv[++i];
        else if (a == "--quick") { o.rounds = 2; o.scale = 0.05; }
        else {
            std::fprintf(stderr, "usage: ngb-rt-bench [--rounds N] [--scale X] [--quick] [--csv out.csv] [--only R1]\n");
            return 1;
        }
    }
    auto S = [&](double n) { return std::max(1L, static_cast<long>(n * o.scale)); };

    GuestMemSetup gm(1u << 16, 1u << 16);
    KernelSetup ks;
    AudioSetup au;
    std::vector<Bench> benches;

    {  // R1
        const long reps = S(40);
        Bench b{"R1 guest mem list walk", "ns/access", double(reps) * gm.nodes * 4, 1, true, {}};
        auto mk = [&](const char* name, auto fn) { b.variants.push_back(Variant{name, fn, {}, 0, false}); };
        mk("shim", [&, reps] {
            uint64_t c = 0;
            for (long r = 0; r < reps; ++r)
                c += list_walk(gm.nodes, [&](uint32_t va) { return gm.slow.rd32(va); }, [&](uint32_t va, uint32_t v) { gm.slow.wr32(va, v); });
            return c;
        });
        mk("fast", [&, reps] {
            uint64_t c = 0;
            perf::GuestMemFast m = gm.fast;  // base and limits in locals (ADR 0009 B1)
            for (long r = 0; r < reps; ++r)
                c += list_walk(gm.nodes, [&](uint32_t va) { return m.rd32(va); }, [&](uint32_t va, uint32_t v) { m.wr32(va, v); });
            return c;
        });
        mk("window", [&, reps] {
            uint64_t c = 0;
            const perf::GuestMemFast m = gm.fast;
            for (long r = 0; r < reps; ++r)
                c += list_walk(gm.nodes, [&](uint32_t va) { return m.rd32_window(va); }, [&](uint32_t va, uint32_t v) { m.wr32_window(va, v); });
            return c;
        });
        benches.push_back(std::move(b));
    }
    {  // R2
        const long reps = S(80);
        Bench b{"R2 push-buffer parse", "ns/word", double(reps) * gm.pb_words, 1, true, {}};
        auto mk = [&](const char* name, auto fn) { b.variants.push_back(Variant{name, fn, {}, 0, false}); };
        mk("shim", [&, reps] {
            uint64_t c = 0;
            for (long r = 0; r < reps; ++r) c += pb_parse(gm.pb_words, [&](uint32_t va) { return gm.slow.rd32(va); });
            return c;
        });
        mk("fast", [&, reps] {
            uint64_t c = 0;
            perf::GuestMemFast m = gm.fast;
            for (long r = 0; r < reps; ++r) c += pb_parse(gm.pb_words, [&](uint32_t va) { return m.rd32(va); });
            return c;
        });
        mk("window", [&, reps] {
            uint64_t c = 0;
            const perf::GuestMemFast m = gm.fast;
            for (long r = 0; r < reps; ++r) c += pb_parse(gm.pb_words, [&](uint32_t va) { return m.rd32_window(va); });
            return c;
        });
        benches.push_back(std::move(b));
    }
    {  // R3: no oracle across variants (different exports)
        const long n = S(400000);
        Bench b{"R3 kshim call", "ns/call", double(n), 1, false, {}};
        auto call = [&](const char* name, uint32_t ord, bool fast_arg) {
            b.variants.push_back(Variant{name, [&ks, ord, n, fast_arg] { ks.sched.now = 0; ks.k.mem.wr32(ks.counter, 0); return ks.calls(ord, n, fast_arg); }, {}, 0, false});
        };
        call("irql_std0", 103, false);              // KeGetCurrentIrql: stdcall, no args (the floor)
        call("interlocked_inc", 53, true);          // InterlockedIncrement: fastcall, guest RMW
        call("perf_counter", 126, false);           // KeQueryPerformanceCounter: 64-bit result
        call("stub_std0", 1, false);                // AvGetSavedDataAddress: a STUB export (debug trace path)
        b.variants.push_back(Variant{"tick_only", [&ks, n] {
            uint64_t a = 0;
            ks.sched.now = 0;
            for (long i = 0; i < n; ++i) { ks.sched.now += 10; ks.k.tick(); a += ks.sched.now; }
            return a;
        }, {}, 0, false});
        benches.push_back(std::move(b));
    }
    {  // R4
        const long n = S(4000000);
        Bench b{"R4 lifted call ABI", "ns/call", double(n), 1, true, {}};
        static std::vector<uint8_t> stack(1u << 16);
        rtcc::g_base = stack.data();
        uint32_t sp = 0x8000;  // not const: captured by value in every compiler
        b.variants.push_back(Variant{"ctx_global", [n, sp] { return uint64_t(rtcc::run_spill_global(n, sp)); }, {}, 0, false});
        b.variants.push_back(Variant{"args", [n, sp] { return uint64_t(rtcc::run_args(n, sp)); }, {}, 0, false});
        b.variants.push_back(Variant{"ctx_param", [n, sp] { return uint64_t(rtcc::run_ctx_param(n, sp)); }, {}, 0, false});
        b.variants.push_back(Variant{"ctx_tls", [n, sp] { return uint64_t(rtcc::run_spill_tls(n, sp)); }, {}, 0, false});
        benches.push_back(std::move(b));
    }
    {  // R6: us per 16.7 ms of output
        const int frames = static_cast<int>(S(120));
        Bench b{"R6 audio mix 16.7ms", "us/frame", double(frames), 1e-3, false, {}};
        for (int voices : {16, 32, 64})
            b.variants.push_back(Variant{"voices" + std::to_string(voices), [&au, voices, frames] { return au.mix(voices, frames); }, {}, 0, false});
        benches.push_back(std::move(b));
    }

    bool ok = true;
    std::vector<Bench> ran;
    for (auto& b : benches) {
        if (!o.only.empty() && b.id.rfind(o.only, 0) != 0) continue;
        ok = run_bench(b, o.rounds) && ok;
        ran.push_back(std::move(b));
    }
    print_and_csv(ran, o);
    if (!ok) { std::fprintf(stderr, "ngb-rt-bench: ORACLE FAILURE (variants disagree)\n"); return 2; }
    return 0;
}
