// SPDX-License-Identifier: GPL-3.0-or-later
// Host proxy for PERF-10 (ADR 0033): what the NV2A push-buffer parse costs the thread that writes DMA_PUT. A synthetic
// stream shaped like the gameplay frame of docs/perf/FRAME_BUDGET.md (per 16.7 ms frame: 70,972 words, 65,615
// methods, 15.5 kicks) is parsed by Nv2a::run_pusher with a MethodRecorder sink; the bench reports the guest-side time
// per frame (time inside the DMA_PUT writes) and per word. Synthetic data only.
//
//   make -C src/devices bench          (-O2, no sanitizers; prints one line per mode; NGB_PUSHER_FAST=1 for the runs)
//
// Rows (ADR 0033): `sync` parses inside the PUT write; `async paced` parses on the pusher thread and the guest waits
// (untimed) for it between kicks, as a guest that does other work between kicks would, so the guest-side time is the
// PUT write alone; `async polled` instead polls GET (an MMIO read per iteration, untimed) until it reaches PUT, the XDK's
// wait-for-space pattern, which contends for the device lock with the pusher. The async rows also report the pusher
// thread's CPU time per frame.
#include "nv2a.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <pthread.h>
#include <time.h>
#endif

using namespace ngb::dev;
using namespace ngb::dev::nv2a;

namespace {
constexpr uint32_t kRamht = 0x10000, kObj = 0x20000, kDmaPb = 0x30000, kPbPhys = 0x100000, kPbSize = 0x80000;
constexpr uint32_t kHandleKelvin = 0x97;
constexpr unsigned kFrames = 300, kKicksPerFrame = 16, kCount = 12;  // 12 data words per header: 0.92 methods/word

uint8_t* map(void* u, uint32_t phys, uint32_t len) {
    auto* v = static_cast<std::vector<uint8_t>*>(u);
    return phys < v->size() && len <= v->size() - phys ? v->data() + phys : nullptr;
}
void w(Nv2a& n, uint32_t off, uint32_t v) { Nv2a::mmio_write(&n, off, 4, v); }
}  // namespace

namespace {
// CPU time of the pusher thread (user + system), captured by the thread-start hook. 0 where the host has no way to ask.
struct CpuProbe {
#if defined(__APPLE__)
    mach_port_t th = MACH_PORT_NULL;
    static void start(void* u) { static_cast<CpuProbe*>(u)->th = mach_thread_self(); }
    double us() const {
        thread_basic_info_data_t i;
        mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
        if (th == MACH_PORT_NULL || thread_info(th, THREAD_BASIC_INFO, thread_info_t(&i), &n) != KERN_SUCCESS) return 0;
        return i.user_time.seconds * 1e6 + i.user_time.microseconds + i.system_time.seconds * 1e6 + i.system_time.microseconds;
    }
#elif defined(__linux__)
    pthread_t th{};
    bool ok = false;
    static void start(void* u) { auto* p = static_cast<CpuProbe*>(u); p->th = pthread_self(); p->ok = true; }
    double us() const {
        clockid_t c;
        timespec ts;
        if (!ok || pthread_getcpuclockid(th, &c) != 0 || clock_gettime(c, &ts) != 0) return 0;
        return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
    }
#else
    static void start(void*) {}
    double us() const { return 0; }
#endif
};

void poll_get(Nv2a& n, uint32_t until) {
    uint64_t v = 0;
    do Nv2a::mmio_read(&n, USER_DMA_GET, 4, v);
    while (uint32_t(v) != until);
}

struct Result {
    double guest_ms = 0, pusher_cpu_ms = 0, words = 0, methods = 0;
    uint64_t errors = 0;
    SpinLockStats lock;
    Nv2a::IdleStats idle;
};

enum class Row { Sync, AsyncPaced, AsyncPolled };

Result run(Row row, const std::vector<uint32_t>& pb, uint32_t end) {
    std::vector<uint8_t> ram(4u << 20);
    Nv2a n;
    MethodRecorder rec;
    CpuProbe probe;
    n.set_ram(RamView{&ram, &map}, uint32_t(ram.size()));
    n.set_method_sink(&rec);
    // NGB_PUSHER_FAST=1: runs of plain methods (RC13 C1); compare with the same rows without it.
    if (const char* e = std::getenv("NGB_PUSHER_FAST")) n.set_fast_pull(e[0] == '1' && e[1] == '\0');
    w(n, PFIFO_RAMHT, (kRamht >> 12) << 4);
    w(n, kPramin + kObj, kKelvin);
    uint32_t h = 0;
    for (uint32_t x = kHandleKelvin; x; x >>= 11) h ^= x & 0x7FF;
    w(n, kPramin + kRamht + h * 8, kHandleKelvin);
    w(n, kPramin + kRamht + h * 8 + 4, 0x80000000u | (1u << 16) | (kObj >> 4));
    w(n, kPramin + kDmaPb, 0x3D);
    w(n, kPramin + kDmaPb + 4, kPbSize - 1);
    w(n, kPramin + kDmaPb + 8, kPbPhys);
    w(n, PFIFO_CACHE1_DMA_INSTANCE, kDmaPb >> 4);
    w(n, PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
    w(n, PGRAPH_CTX_USER, 0);
    w(n, PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);
    w(n, PFIFO_CACHE1_PULL0, PULL0_ACCESS);
    w(n, PFIFO_CACHE1_DMA_PUSH, DMA_PUSH_ACCESS);
    w(n, PFIFO_CACHE1_PUSH0, PUSH0_ACCESS);
    std::memcpy(&ram[kPbPhys], pb.data(), pb.size() * 4);
    constexpr int64_t kSec = 1'000'000'000;
    if (row != Row::Sync) {
        PusherOptions o;
        o.mode = PusherMode::Async;
        o.on_thread_start = &CpuProbe::start;
        o.user = &probe;
        // NGB_PUSHER_PARK=1: the adaptive spin-then-park rows (same bound on the guest-side share).
        if (const char* e = std::getenv("NGB_PUSHER_PARK")) o.park = e[0] == '1';
        n.set_pusher(o);
    }
    using clk = std::chrono::steady_clock;
    double guest_ns = 0;
    const double cpu0 = probe.us();
    for (unsigned f = 0; f < kFrames; ++f) {
        for (unsigned k = 0; k < kKicksPerFrame; ++k) {
            const auto t0 = clk::now();
            w(n, USER_DMA_PUT, end);
            guest_ns += std::chrono::duration<double, std::nano>(clk::now() - t0).count();
            if (row == Row::AsyncPaced) n.wait_quiescent(kSec);
            else if (row == Row::AsyncPolled) poll_get(n, end);
            w(n, USER_DMA_PUT, 0);  // the wrap: the pusher takes the jump at `end` back to 0 (one word, untimed)
            if (row == Row::AsyncPaced) n.wait_quiescent(kSec);
            else if (row == Row::AsyncPolled) poll_get(n, 0);
        }
    }
    n.wait_quiescent(kSec);
    const double cpu1 = probe.us();
    n.stop_pusher();
    const Nv2aStats s = n.stats();
    Result r;
    r.words = double(s.words - s.jumps) / kFrames;
    r.methods = double(s.methods) / double(s.words - s.jumps);
    r.guest_ms = guest_ns / kFrames / 1e6;
    r.pusher_cpu_ms = (cpu1 - cpu0) / kFrames / 1e3;
    r.errors = s.pusher_errors;
    r.lock = n.lock_stats();
    r.idle = n.idle_stats();
    return r;
}
}  // namespace

int main() {
    // One kick's worth of words: a bind, then headers of kCount increasing Kelvin methods in a harmless range
    // (0x0300.. are recorded only by the stub PGRAPH), then a jump back to the start (the ring wrap the XDK writes).
    const uint32_t words_per_kick = 70972 / kKicksPerFrame;
    std::vector<uint32_t> pb;
    pb.push_back((1u << 18) | M_SET_OBJECT);
    pb.push_back(kHandleKelvin);
    while (pb.size() + kCount + 2 <= words_per_kick) {
        pb.push_back((kCount << 18) | 0x0300);
        for (unsigned i = 0; i < kCount; ++i) pb.push_back(0x3F800000u + i);
    }
    pb.push_back(0x1);  // jump to offset 0
    const uint32_t end = uint32_t(pb.size() * 4) - 4;  // put just before the jump; the jump is taken next kick

    bool bad = false;
    struct { Row row; const char* name; } rows[] = {{Row::Sync, "sync"}, {Row::AsyncPaced, "async paced"}, {Row::AsyncPolled, "async polled"}};
    for (auto& rw : rows) {
        const Result r = run(rw.row, pb, end);
        std::printf("bench_nv2a_pusher %s: %.0f words/frame, %.2f methods/word, guest-side %.3f ms/frame (H), "
                    "%.2f ns/word, x10 stock %.1f ms (E)",
                    rw.name, r.words, r.methods, r.guest_ms, r.guest_ms * 1e6 / r.words, r.guest_ms * 10);
        if (rw.row != Row::Sync) std::printf(", pusher thread CPU %.3f ms/frame (H)", r.pusher_cpu_ms);
        std::printf(", errors %llu\n", (unsigned long long)r.errors);
        if (rw.row != Row::Sync)
            std::printf("  park=%d per frame: lock contended %.0f spins %.0f parks %.1f wake %.1f us (max %.1f); idle yields "
                        "%.0f sleeps %.1f wake %.1f us (max %.1f)\n",
                        r.idle.park ? 1 : 0, double(r.lock.contended) / kFrames, double(r.lock.spins) / kFrames,
                        double(r.lock.parks) / kFrames, r.lock.wakes ? r.lock.wake_ns / 1e3 / double(r.lock.wakes) : 0.0,
                        r.lock.max_wake_ns / 1e3, double(r.idle.spins) / kFrames, double(r.idle.parks) / kFrames,
                        r.idle.wakes ? r.idle.wake_ns / 1e3 / double(r.idle.wakes) : 0.0, r.idle.max_wake_ns / 1e3);
        if (r.errors) bad = true;
        if (rw.row != Row::Sync && r.guest_ms > 0.05) {
            std::printf("  FAIL: async guest-side share %.3f ms/frame is above the 0.05 ms bound of ADR 0033\n", r.guest_ms);
            bad = true;
        }
    }
    return bad ? 1 : 0;
}
