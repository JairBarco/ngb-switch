// SPDX-License-Identifier: GPL-3.0-or-later
// Host proxy for PERF-10 (ADR 0033): what the NV2A push-buffer parse costs the thread that writes DMA_PUT. A synthetic
// stream shaped like the gameplay frame of docs/perf/FRAME_BUDGET.md (per 16.7 ms frame: 70,972 words, 65,615
// methods, 15.5 kicks) is parsed by Nv2a::run_pusher with a MethodRecorder sink; the bench reports the guest-side time
// per frame (time inside the DMA_PUT writes) and per word. Synthetic data only.
//
//   make -C src/devices bench          (-O2, no sanitizers; prints one line per mode)
//
// The ADR 0033 implementation adds an `async` row: there the guest-side time is the PUT write alone and the parse
// moves to the pusher thread (reported as "pusher" time). Until then only `sync` exists.
#include "nv2a.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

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

int main() {
    std::vector<uint8_t> ram(4u << 20);
    Nv2a n;
    MethodRecorder rec;
    n.set_ram(RamView{&ram, &map}, uint32_t(ram.size()));
    n.set_method_sink(&rec);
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
    std::memcpy(&ram[kPbPhys], pb.data(), pb.size() * 4);
    const uint32_t end = uint32_t(pb.size() * 4) - 4;  // put just before the jump; the jump is taken next kick

    using clk = std::chrono::steady_clock;
    double guest_ns = 0;
    for (unsigned f = 0; f < kFrames; ++f) {
        for (unsigned k = 0; k < kKicksPerFrame; ++k) {
            const auto t0 = clk::now();
            w(n, USER_DMA_PUT, end);
            guest_ns += std::chrono::duration<double, std::nano>(clk::now() - t0).count();
            w(n, USER_DMA_PUT, 0);  // the wrap: the pusher takes the jump at `end` back to 0 (one word, untimed)
        }
    }
    const Nv2aStats s = n.stats();
    const double words = double(s.words - s.jumps), per_frame_ms = guest_ns / kFrames / 1e6;
    std::printf("bench_nv2a_pusher sync: %.0f words/frame, %.2f methods/word, guest-side %.3f ms/frame (H), "
                "%.2f ns/word, x10 stock %.1f ms (E), errors %llu\n",
                words / kFrames, double(s.methods) / words, per_frame_ms, guest_ns / words, per_frame_ms * 10,
                (unsigned long long)s.pusher_errors);
    return s.pusher_errors ? 1 : 0;
}
