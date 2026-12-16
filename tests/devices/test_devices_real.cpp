// SPDX-License-Identifier: GPL-3.0-or-later
// The device models behind real CPU faults (arm64 Linux/macOS), like tests/platform/mem/test_posix_fault.cpp: a
// reserved 4 GB guest window with no access, the three device windows on the bus, and inline-asm loads and stores
// against them. Each access faults, the ADR 0018 handler decodes it, the device serves it, execution resumes. On
// other hosts the test reports a skip. Synthetic values only.
#include "posix_fault_host.hpp"
#include "xbox_devices.hpp"

#include <cstdio>

#if defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
#include <sys/mman.h>
#define HAVE_REAL 1
#endif

#include "../platform/check.hpp"

extern "C" const char* __asan_default_options() { return "handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1"; }

using namespace ngb;
using namespace ngb::dev;

#if HAVE_REAL
namespace {

constexpr uint64_t kWindow = 0x100000000ull;

struct World {
    uint8_t* base = nullptr;
    XboxDevices dev;
    IrqLatch irq;
    mem::MmioBus bus;
    mem::ExceptionSlotPool pool{8, 16 * 1024};
    mem::FaultLog log;
    bool ok = false;

    World() {
        void* p = mmap(nullptr, kWindow, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return;
        base = static_cast<uint8_t*>(p);
        if (!dev.attach(bus)) return;
        dev.set_irq_sink(&irq);
        ok = mem::posix::install(&bus, mem::GuestWindow{reinterpret_cast<uint64_t>(base), kWindow}, &pool, &log);
    }
    ~World() {
        mem::posix::uninstall();
        if (base) munmap(base, kWindow);
    }
    uint8_t* at(uint32_t guest) const { return base + guest; }
    uint32_t ld(uint32_t guest) const {
        uint32_t v;
        asm volatile("ldr %w0, [%1]" : "=r"(v) : "r"(at(guest)) : "memory");
        return v;
    }
    void st(uint32_t guest, uint32_t v) const { asm volatile("str %w0, [%1]" : : "r"(v), "r"(at(guest)) : "memory"); }
    // ADR 0009 B2 form: [xbase, wN, uxtw]
    uint32_t ld_b2(uint32_t guest) const {
        uint32_t v;
        asm volatile("ldr %w0, [%1, %w2, uxtw]" : "=r"(v) : "r"(base), "r"(guest) : "memory");
        return v;
    }
    void st_b2(uint32_t guest, uint32_t v) const {
        asm volatile("str %w0, [%1, %w2, uxtw]" : : "r"(v), "r"(base), "r"(guest) : "memory");
    }
};

World& world() {
    static World w;
    return w;
}

constexpr uint32_t NV = kNv2aBase;

}  // namespace

TEST(real_nv2a_boot_and_irq_pair) {
    World& w = world();
    CHECK(w.ok);
    const uint64_t h0 = mem::posix::handled_count();
    CHECK(w.ld(NV + nv2a::PMC_BOOT_0) == nv2a::kBoot0);
    w.st_b2(NV + nv2a::PCRTC_INTR_EN_0, nv2a::PCRTC_INTR_VBLANK);
    w.st(NV + nv2a::PMC_INTR_EN_0, 1);
    CHECK(!w.irq.asserted(IrqSource::Nv2a));
    w.dev.nv2a.raise_vblank();
    CHECK(w.irq.asserted(IrqSource::Nv2a));
    CHECK(w.ld_b2(NV + nv2a::PMC_INTR_0) == nv2a::PMC_INTR_PCRTC);
    w.st(NV + nv2a::PCRTC_INTR_0, nv2a::PCRTC_INTR_VBLANK);  // acknowledge (W1C)
    CHECK(!w.irq.asserted(IrqSource::Nv2a));
    CHECK(w.ld(NV + nv2a::PCRTC_INTR_0) == 0);
    CHECK(mem::posix::handled_count() - h0 == 6);
    CHECK(mem::posix::last_result() == mem::FaultResult::Handled);
}

TEST(real_nv2a_pushbuffer_pointers) {
    World& w = world();
    const uint64_t k0 = w.dev.nv2a.stats().kicks;
    w.st(NV + nv2a::USER_DMA_PUT, 0x00012000);
    CHECK(w.ld(NV + nv2a::USER_DMA_GET) == 0x00012000);
    // Put and get in one store pair, as a 64-bit write would also do.
    const uint32_t put = 0x00012100, get = 0x00012100;
    asm volatile("stp %w0, %w1, [%2]" : : "r"(put), "r"(get), "r"(w.at(NV + nv2a::USER_DMA_PUT)) : "memory");
    CHECK(w.dev.nv2a.dma_put() == 0x12100 && w.dev.nv2a.dma_get() == 0x12100);
    CHECK(w.dev.nv2a.stats().kicks - k0 == 2);
}

TEST(real_apu_ac97_stubs) {
    World& w = world();
    w.st(kApuBase + 0x20, 0xA5A5A5A5);
    CHECK(w.ld_b2(kApuBase + 0x20) == 0xA5A5A5A5);
    const uint32_t b = 0x3C;
    asm volatile("strb %w0, [%1]" : : "r"(b), "r"(w.at(kAc97Base + 0x2C)) : "memory");
    uint32_t back = 0;
    asm volatile("ldrh %w0, [%1]" : "=r"(back) : "r"(w.at(kAc97Base + 0x2C)) : "memory");
    CHECK(back == 0x3C);
    CHECK(w.dev.apu.regs().log().total() == 2 && w.dev.ac97.log().total() == 2);
    AccessRecord rec[2];
    CHECK(w.dev.ac97.log().snapshot(rec, 2) == 2 && rec[0].size == 2 && rec[1].size == 1 && rec[1].write);
}

#else

TEST(real_fault_path_skipped_on_this_host) {
    CHECK(!mem::posix::supported());
    std::printf("  skip: the real-fault test needs an arm64 Linux or macOS host\n");
}

#endif
