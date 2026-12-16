// SPDX-License-Identifier: GPL-3.0-or-later
// NV2A, APU and AC97 device models driven by guest-style loads and stores through the ADR 0018 fault core
// (handle_mmio_fault on synthetic register contexts, as tests/platform/mem/test_mmio_fault.cpp does). Runs on any
// host. Instruction words come from the LLVM assembler (clang -c -arch arm64; listed next to each use). All values
// are synthetic.
#include "xbox_devices.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include "../platform/check.hpp"
#include "mmio_fault.hpp"

using namespace ngb;
using namespace ngb::dev;
using mem::FaultResult;

namespace {

constexpr uint64_t kHostBase = 0x0000001000000000ull;  // fake host base of the guest window (never dereferenced)

constexpr uint32_t LDR_W0_X1 = 0xb9400020;       // ldr  w0, [x1]
constexpr uint32_t STR_W0_X1 = 0xb9000020;       // str  w0, [x1]
constexpr uint32_t LDR_X0_X1 = 0xf9400020;       // ldr  x0, [x1]
constexpr uint32_t STR_X0_X1 = 0xf9000020;       // str  x0, [x1]
constexpr uint32_t LDRB_W0_X1 = 0x39400020;      // ldrb w0, [x1]
constexpr uint32_t STRB_W0_X1 = 0x39000020;      // strb w0, [x1]
constexpr uint32_t STRH_W0_X1 = 0x79000020;      // strh w0, [x1]
constexpr uint32_t STP_W2_W3_X1 = 0x29000c22;    // stp  w2, w3, [x1]
constexpr uint32_t LDR_W0_X2_W1 = 0xb8614840;    // ldr  w0, [x2, w1, uxtw]   (ADR 0009 B2 form)
constexpr uint32_t STR_W0_X2_W1 = 0xb8214840;    // str  w0, [x2, w1, uxtw]

struct Rig {
    XboxDevices dev;
    IrqLatch irq;
    mem::MmioBus bus;
    mem::GuestWindow win{kHostBase, 0x100000000ull};
    mem::FaultContext ctx;
    mem::FaultLog log;
    bool ok = false;

    Rig() {
        ok = dev.attach(bus);
        dev.set_irq_sink(&irq);
    }
    // Guest 32-bit load / store at a physical address, as a missed MMIO site would do it.
    uint32_t ld32(uint32_t guest) {
        ctx.x[1] = kHostBase + guest;
        ctx.x[0] = 0xDEADDEADDEADDEADull;
        last = mem::handle_mmio_fault(bus, win, ctx, LDR_W0_X1, kHostBase + guest, &log);
        return uint32_t(ctx.x[0]);
    }
    void st32(uint32_t guest, uint32_t v) {
        ctx.x[0] = v;
        ctx.x[1] = kHostBase + guest;
        last = mem::handle_mmio_fault(bus, win, ctx, STR_W0_X1, kHostBase + guest, &log);
    }
    // B2 form: base register holds the window base, w1 the 32-bit guest address.
    uint32_t ld32_b2(uint32_t guest) {
        ctx.x[2] = kHostBase;
        ctx.x[1] = guest;
        last = mem::handle_mmio_fault(bus, win, ctx, LDR_W0_X2_W1, kHostBase + guest, &log);
        return uint32_t(ctx.x[0]);
    }
    void st32_b2(uint32_t guest, uint32_t v) {
        ctx.x[0] = v;
        ctx.x[2] = kHostBase;
        ctx.x[1] = guest;
        last = mem::handle_mmio_fault(bus, win, ctx, STR_W0_X2_W1, kHostBase + guest, &log);
    }
    FaultResult run(uint32_t insn, uint32_t guest) {
        ctx.x[1] = kHostBase + guest;
        last = mem::handle_mmio_fault(bus, win, ctx, insn, kHostBase + guest, &log);
        return last;
    }
    FaultResult last = FaultResult::Handled;
};

constexpr uint32_t NV = kNv2aBase;

struct RecordingSink final : PushbufferSink {
    struct Kick { uint32_t get, put; };
    std::vector<Kick> kicks;
    uint32_t advance_to_put = 1;  // 1: consume everything; 0: consume nothing
    RecordingSink() { kicks.reserve(16); }
    uint32_t kick(uint32_t get, uint32_t put) override {
        if (kicks.size() < kicks.capacity()) kicks.push_back({get, put});
        return advance_to_put ? put : get;
    }
};

}  // namespace

TEST(windows_attach_to_bus) {
    Rig r;
    CHECK(r.ok);
    CHECK(r.bus.devices() == 3);
    CHECK(r.bus.find(0xFD000000u, 4) == 0 && r.bus.find(0xFDFFFFFCu, 4) == 0);
    CHECK(r.bus.find(0xFE800000u, 4) == 1 && r.bus.find(0xFE87FFFCu, 4) == 1 && r.bus.find(0xFE880000u, 4) < 0);
    CHECK(r.bus.find(0xFEC00000u, 4) == 2 && r.bus.find(0xFEC00FFCu, 4) == 2 && r.bus.find(0xFEC01000u, 4) < 0);
    CHECK(std::string(r.bus.name(0)) == "NV2A" && std::string(r.bus.name(1)) == "APU" &&
          std::string(r.bus.name(2)) == "AC97");
    // A second set cannot be attached on top (overlap), and a failed attach adds nothing.
    XboxDevices again;
    CHECK(!again.attach(r.bus));
    CHECK(r.bus.devices() == 3);
}

TEST(nv2a_reset_values_through_fault_path) {
    Rig r;
    CHECK(r.ld32(NV + nv2a::PMC_BOOT_0) == nv2a::kBoot0);
    CHECK(r.last == FaultResult::Handled);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == 0);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_EN_0) == 0);
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_0) == 0 && r.ld32(NV + nv2a::PFIFO_INTR_EN_0) == 0);
    CHECK(r.ld32(NV + nv2a::PGRAPH_INTR) == 0 && r.ld32(NV + nv2a::PGRAPH_INTR_EN) == 0);
    CHECK(r.ld32(NV + nv2a::PCRTC_INTR_0) == 0 && r.ld32(NV + nv2a::PCRTC_INTR_EN_0) == 0);
    CHECK(r.ld32(NV + nv2a::USER_DMA_PUT) == 0 && r.ld32(NV + nv2a::USER_DMA_GET) == 0);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    CHECK(r.ld32_b2(NV + nv2a::PMC_BOOT_0) == nv2a::kBoot0);  // same through the B2 register-offset form
    CHECK(r.log.total() == 12);
}

TEST(nv2a_vblank_interrupt_status_enable_pair) {
    Rig r;
    // Vblank pending but not enabled: no PMC bit, no line.
    r.dev.nv2a.raise_vblank();
    CHECK(r.ld32(NV + nv2a::PCRTC_INTR_0) == nv2a::PCRTC_INTR_VBLANK);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == 0);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    // Enable in the block: PMC shows PCRTC, line still low until PMC_INTR_EN_0.
    r.st32(NV + nv2a::PCRTC_INTR_EN_0, nv2a::PCRTC_INTR_VBLANK);
    CHECK(r.last == FaultResult::Handled);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == nv2a::PMC_INTR_PCRTC);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    r.st32_b2(NV + nv2a::PMC_INTR_EN_0, 1);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_EN_0) == 1);
    CHECK(r.irq.asserted(IrqSource::Nv2a) && r.dev.nv2a.irq_line());
    CHECK(r.irq.rising_edges(IrqSource::Nv2a) == 1);
    // Writing 0 to the status register clears nothing; writing the bit (W1C) acknowledges it and drops the line.
    r.st32(NV + nv2a::PCRTC_INTR_0, 0);
    CHECK(r.irq.asserted(IrqSource::Nv2a));
    r.st32(NV + nv2a::PCRTC_INTR_0, nv2a::PCRTC_INTR_VBLANK);
    CHECK(r.ld32(NV + nv2a::PCRTC_INTR_0) == 0 && r.ld32(NV + nv2a::PMC_INTR_0) == 0);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    // Next vblank re-asserts: a second rising edge. Masking at PMC drops it without acknowledging.
    r.dev.nv2a.raise_vblank();
    CHECK(r.irq.asserted(IrqSource::Nv2a) && r.irq.rising_edges(IrqSource::Nv2a) == 2);
    r.st32(NV + nv2a::PMC_INTR_EN_0, 0);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    CHECK(r.ld32(NV + nv2a::PCRTC_INTR_0) == nv2a::PCRTC_INTR_VBLANK);
    CHECK(r.dev.nv2a.stats().vblanks == 2);
}

TEST(nv2a_pfifo_and_pgraph_interrupts) {
    Rig r;
    r.st32(NV + nv2a::PMC_INTR_EN_0, 1);
    r.st32(NV + nv2a::PFIFO_INTR_EN_0, 0x11);
    r.st32(NV + nv2a::PGRAPH_INTR_EN, 0x100);
    r.dev.nv2a.raise_pfifo(0x10);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == nv2a::PMC_INTR_PFIFO);
    r.dev.nv2a.raise_pgraph(0x100 | 0x2);  // 0x2 is pending but not enabled
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == (nv2a::PMC_INTR_PFIFO | nv2a::PMC_INTR_PGRAPH));
    CHECK(r.ld32(NV + nv2a::PGRAPH_INTR) == 0x102);
    CHECK(r.irq.asserted(IrqSource::Nv2a));
    r.st32(NV + nv2a::PFIFO_INTR_0, 0x10);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == nv2a::PMC_INTR_PGRAPH);
    CHECK(r.irq.asserted(IrqSource::Nv2a));  // PGRAPH still holds the line
    r.st32(NV + nv2a::PGRAPH_INTR, 0x100);
    CHECK(r.ld32(NV + nv2a::PGRAPH_INTR) == 0x2);
    CHECK(!r.irq.asserted(IrqSource::Nv2a));
    // Writes to PMC_INTR_0 do not clear block bits (they are derived).
    r.dev.nv2a.raise_pfifo(0x1);
    r.st32(NV + nv2a::PMC_INTR_0, 0xFFFFFFFF);
    CHECK(r.ld32(NV + nv2a::PMC_INTR_0) == nv2a::PMC_INTR_PFIFO && r.irq.asserted(IrqSource::Nv2a));
    CHECK(r.irq.rising_edges(IrqSource::Nv2a) == 2);
}

TEST(nv2a_pushbuffer_put_get_drain_without_sink) {
    Rig r;
    // Guest writes put through the channel-0 USER area; with no consumer the pusher drains (get = put).
    r.st32(NV + nv2a::USER_DMA_PUT, 0x00001000);
    CHECK(r.dev.nv2a.dma_put() == 0x1000 && r.dev.nv2a.dma_get() == 0x1000);
    CHECK(r.ld32(NV + nv2a::USER_DMA_GET) == 0x1000);
    CHECK(r.ld32(NV + nv2a::PFIFO_CACHE1_DMA_GET) == 0x1000);  // same pointer through CACHE1
    r.st32_b2(NV + nv2a::PFIFO_CACHE1_DMA_PUT, 0x00001400);
    CHECK(r.ld32(NV + nv2a::USER_DMA_PUT) == 0x1400 && r.ld32(NV + nv2a::USER_DMA_GET) == 0x1400);
    const Nv2aStats s = r.dev.nv2a.stats();
    CHECK(s.kicks == 2 && s.bytes_drained == 0x1400);
}

TEST(nv2a_pushbuffer_feeds_sink) {
    Rig r;
    RecordingSink sink;
    r.dev.nv2a.set_pushbuffer_sink(&sink);
    r.st32(NV + nv2a::USER_DMA_GET, 0x2000);  // guest sets up the ring start: no kick
    CHECK(sink.kicks.empty() && r.dev.nv2a.dma_get() == 0x2000);
    r.st32(NV + nv2a::USER_DMA_PUT, 0x2040);
    CHECK(sink.kicks.size() == 1);
    CHECK(sink.kicks[0].get == 0x2000 && sink.kicks[0].put == 0x2040);
    CHECK(r.ld32(NV + nv2a::USER_DMA_GET) == 0x2040);
    // A consumer that is behind leaves get where it is; the guest sees the backlog.
    sink.advance_to_put = 0;
    r.st32(NV + nv2a::USER_DMA_PUT, 0x2080);
    CHECK(r.ld32(NV + nv2a::USER_DMA_GET) == 0x2040 && r.ld32(NV + nv2a::USER_DMA_PUT) == 0x2080);
    CHECK(sink.kicks.back().get == 0x2040 && sink.kicks.back().put == 0x2080);
    CHECK(r.dev.nv2a.stats().bytes_drained == 0);
}

TEST(nv2a_widths_and_unmodelled_registers) {
    Rig r;
    // 64-bit store = two registers, low first: PFIFO_INTR_EN_0 is at +0x140, the next dword is unmodelled.
    r.ctx.x[0] = 0x00000000'00000005ull;
    CHECK(r.run(STR_X0_X1, NV + nv2a::PFIFO_INTR_EN_0) == FaultResult::Handled);
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_EN_0) == 5);
    // Pair store: put then get in one instruction (USER +0x40/+0x44).
    r.ctx.x[2] = 0x3000;
    r.ctx.x[3] = 0x3000;
    CHECK(r.run(STP_W2_W3_X1, NV + nv2a::USER_DMA_PUT) == FaultResult::Handled);
    CHECK(r.dev.nv2a.dma_put() == 0x3000 && r.dev.nv2a.dma_get() == 0x3000);
    // 64-bit load of BOOT_0 and the dword after it.
    CHECK(r.run(LDR_X0_X1, NV + nv2a::PMC_BOOT_0) == FaultResult::Handled);
    CHECK(r.ctx.x[0] == nv2a::kBoot0);
    // Byte accesses address part of one register (ADR 0023): a read extracts the byte, a write is read-modify-write.
    CHECK(r.run(LDRB_W0_X1, NV + nv2a::PMC_BOOT_0 + 1) == FaultResult::Handled);
    CHECK(r.ctx.x[0] == ((nv2a::kBoot0 >> 8) & 0xFF));
    r.ctx.x[0] = 1;
    CHECK(r.run(STRB_W0_X1, NV + nv2a::PMC_INTR_EN_0) == FaultResult::Handled);
    uint64_t en = 0;
    CHECK(r.bus.read(NV + nv2a::PMC_INTR_EN_0, 4, en) && en == 1);
    // Sub-word writes keep the other bytes (little-endian lanes); halfword reads extract the right lane.
    r.st32(NV + nv2a::PFIFO_INTR_EN_0, 0x11223344);
    CHECK(r.bus.write(NV + nv2a::PFIFO_INTR_EN_0 + 2, 1, 0xAB));
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_EN_0) == 0x11AB3344);
    CHECK(r.bus.write(NV + nv2a::PFIFO_INTR_EN_0, 2, 0xBEEF));
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_EN_0) == 0x11ABBEEF);
    CHECK(r.bus.read(NV + nv2a::PFIFO_INTR_EN_0 + 2, 2, en) && en == 0x11AB);
    r.st32(NV + nv2a::PFIFO_INTR_EN_0, 0);
    // A byte write to a write-1-to-clear status register clears only the bits it carries, not the other bytes'.
    r.dev.nv2a.raise_pfifo(0x0101);
    CHECK(r.bus.write(NV + nv2a::PFIFO_INTR_0 + 1, 1, 0x01));
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_0) == 0x0001);
    CHECK(r.bus.write(NV + nv2a::PFIFO_INTR_0, 1, 0x01));
    CHECK(r.ld32(NV + nv2a::PFIFO_INTR_0) == 0);
    // Unaligned accesses are still rejected, so such a fault stays fatal.
    uint64_t v2 = 0;
    CHECK(!r.bus.read(NV + nv2a::PMC_BOOT_0 + 1, 2, v2));
    CHECK(r.bus.stats(0).rejected == 1);
    // Unmodelled register: reads 0, writes dropped, both logged with their offset.
    const uint64_t before = r.dev.nv2a.unmodelled_log().total();
    r.st32(NV + 0x008800, 0xABCD);
    CHECK(r.last == FaultResult::Handled);
    CHECK(r.ld32(NV + 0x008800) == 0);
    CHECK(r.dev.nv2a.unmodelled_log().total() - before == 2);
    AccessRecord rec[2];
    CHECK(r.dev.nv2a.unmodelled_log().snapshot(rec, 2) == 2);
    CHECK(rec[0].off == 0x008800 && !rec[0].write);
    CHECK(rec[1].off == 0x008800 && rec[1].write && rec[1].value == 0xABCD);
}

TEST(apu_and_ac97_stubs_log_accesses) {
    Rig r;
    r.st32(kApuBase + 0x2040, 0x12345678);
    CHECK(r.last == FaultResult::Handled);
    CHECK(r.ld32(kApuBase + 0x2040) == 0x12345678);
    CHECK(r.ld32_b2(kApuBase + 0x7FFFC) == 0);  // last dword of the window, reset value 0
    r.ctx.x[0] = 0x5A;
    CHECK(r.run(STRB_W0_X1, kAc97Base + 0x2C) == FaultResult::Handled);
    CHECK(r.run(LDRB_W0_X1, kAc97Base + 0x2C) == FaultResult::Handled && r.ctx.x[0] == 0x5A);
    r.st32_b2(kAc97Base + 0x100, 0xCAFE);
    CHECK(r.dev.ac97.peek(0x100, 4) == 0xCAFE);
    CHECK(r.dev.apu.reads() == 2 && r.dev.apu.writes() == 1);
    CHECK(r.dev.ac97.reads() == 1 && r.dev.ac97.writes() == 2);
    AccessRecord rec[8];
    CHECK(r.dev.apu.regs().log().snapshot(rec, 8) == 3);
    CHECK(rec[2].off == 0x2040 && rec[2].write && rec[2].size == 4 && rec[2].value == 0x12345678);
    CHECK(rec[0].off == 0x7FFFC && !rec[0].write);
    CHECK(r.dev.ac97.log().snapshot(rec, 8) == 3);
    CHECK(rec[0].off == 0x100 && rec[0].value == 0xCAFE);
    CHECK(rec[1].off == 0x2C && rec[1].size == 1 && !rec[1].write);
    // Stubs never raise their lines.
    CHECK(!r.irq.asserted(IrqSource::Apu) && !r.irq.asserted(IrqSource::Ac97));
    // Reset clears storage.
    r.dev.reset();
    CHECK(r.ld32(kApuBase + 0x2040) == 0);
}

TEST(gaps_between_windows_still_fault) {
    Rig r;
    // Between the AC97 and APU windows and just past NV2A: no device, so NotMmio (the process would die).
    r.ctx.x[0] = 1;
    CHECK(r.run(LDR_W0_X1, 0xFE880000u) == FaultResult::NotMmio);
    CHECK(r.run(LDR_W0_X1, 0xFEC01000u) == FaultResult::NotMmio);
    CHECK(r.run(LDR_W0_X1, 0xFE000000u) == FaultResult::NotMmio);
    CHECK(r.ctx.x[0] == 1);
    CHECK(r.log.total() == 3);  // each one recorded for the lifter feedback loop
}

TEST(late_sink_learns_current_level) {
    XboxDevices d;
    mem::MmioBus bus;
    CHECK(d.attach(bus));
    uint64_t v = 0;
    CHECK(bus.write(kNv2aBase + nv2a::PMC_INTR_EN_0, 4, 1));
    CHECK(bus.write(kNv2aBase + nv2a::PCRTC_INTR_EN_0, 4, 1));
    d.nv2a.raise_vblank();  // no sink yet
    CHECK(bus.read(kNv2aBase + nv2a::PMC_INTR_0, 4, v) && v == nv2a::PMC_INTR_PCRTC);
    IrqLatch latch;
    d.set_irq_sink(&latch);
    CHECK(latch.asserted(IrqSource::Nv2a));
}

// APU minimal model (apu.hpp): PIO FIFO always free, ISTS write-1-to-clear driving the line, the front end's notifier
// write to guest RAM, and the 48 kHz sample counter. Synthetic values only.
TEST(apu_pio_free_notifier_ists_and_sample_counter) {
    Rig r;
    CHECK(r.ld32(kApuBase + Apu::kVpPioFree) == Apu::kPioFreeValue);
    CHECK(r.ld32(kApuBase + Apu::kVpPioFree) == Apu::kPioFreeValue);  // still free after a read
    CHECK(r.dev.apu.pio_free_reads() == 2);

    // ISTS: a raised bit with IEN clear keeps the line low; enabling raises it; writing 1 clears it.
    r.dev.apu.raise(0x10);
    CHECK(r.ld32(kApuBase + Apu::kIsts) == 0x10 && !r.irq.asserted(IrqSource::Apu));
    r.st32(kApuBase + Apu::kIen, 0x10);
    CHECK(r.irq.asserted(IrqSource::Apu));
    r.dev.apu.raise(0x20);
    r.st32(kApuBase + Apu::kIsts, 0x10);
    CHECK(r.ld32(kApuBase + Apu::kIsts) == 0x20 && !r.irq.asserted(IrqSource::Apu));

    // FEMEMDATA stores its value at the physical address in FEMEMADDR.
    static uint8_t ram[0x1000];
    r.dev.apu.set_ram(RamView{nullptr, [](void*, uint32_t phys, uint32_t len) -> uint8_t* {
        return phys < sizeof ram && len <= sizeof ram - phys ? ram + phys : nullptr;
    }});
    r.st32(kApuBase + Apu::kFeMemAddr, 0x100);
    r.st32(kApuBase + Apu::kFeMemData, 0xA1B2C3D4);
    CHECK(ram[0x100] == 0xD4 && ram[0x101] == 0xC3 && ram[0x102] == 0xB2 && ram[0x103] == 0xA1);
    CHECK(r.dev.apu.notifier_writes() == 1);
    r.st32(kApuBase + Apu::kFeMemAddr, 0x2000);  // outside RAM: ignored, no write
    r.st32(kApuBase + Apu::kFeMemData, 1);
    CHECK(r.dev.apu.notifier_writes() == 1);

    // XGSCNT: 48 kHz samples, whole 32-sample frames. 1 s -> 48000; 1 ms + 0.5 frame -> 48 rounded down to 32.
    static int64_t now = 1000000000;
    r.dev.apu.set_clock(Apu::Clock{nullptr, [](void*) { return now; }});
    CHECK(r.ld32(kApuBase + Apu::kXgsCnt) == 48000);
    now = 1000000 + 333333;
    CHECK(r.ld32(kApuBase + Apu::kXgsCnt) == 32);
}

// AC97 minimal model (ac97.hpp): the primary codec reads ready in the global status, the bus-master channels start
// halted, and other registers stay plain storage. Synthetic values only.
// AC97 status registers: write 1 to clear at 8-, 16- and 32-bit width; read-only bits survive (synthetic values).
TEST(ac97_status_write_one_to_clear) {
    Rig r;
    r.dev.ac97.set_status(Ac97::kPoSr, 0x1D);  // halted + LVBCI + BCIS + FIFOE
    r.ctx.x[0] = 0x08;                           // 8-bit write: clear BCIS only
    CHECK(r.run(STRB_W0_X1, kAc97Base + Ac97::kPoSr) == FaultResult::Handled);
    CHECK(r.dev.ac97.peek(Ac97::kPoSr, 2) == 0x15);
    r.ctx.x[0] = 0xFFFF;                         // 16-bit write of all ones: W1C bits clear, DCH stays
    CHECK(r.run(STRH_W0_X1, kAc97Base + Ac97::kPoSr) == FaultResult::Handled);
    CHECK(r.dev.ac97.peek(Ac97::kPoSr, 2) == Ac97::kSrDmaHalted);
    r.dev.ac97.set_status(Ac97::kPiSr, 0x1C);
    r.st32(kAc97Base + 0x104, 0x00100000);       // 32-bit write over CIV/LVI/SR: bit 4 of SR
    CHECK(r.dev.ac97.peek(Ac97::kPiSr, 2) == 0x0C && r.dev.ac97.peek(0x104, 2) == 0);
    r.dev.ac97.set_status(Ac97::kGlobSta, 0x8001 | 0x100);
    r.st32(kAc97Base + Ac97::kGlobSta, 0x8000);
    CHECK((r.dev.ac97.peek(Ac97::kGlobSta, 4) & 0x8001) == 0x0001);
}

TEST(ac97_codec_ready_and_halted_channels) {
    Rig r;
    CHECK((r.ld32(kAc97Base + Ac97::kGlobSta) & Ac97::kGlobStaPrimaryReady) != 0);
    r.st32(kAc97Base + Ac97::kGlobSta, 0);  // a guest write cannot make the codec disappear
    CHECK((r.ld32(kAc97Base + Ac97::kGlobSta) & Ac97::kGlobStaPrimaryReady) != 0);
    CHECK((r.ld32(kAc97Base + 0x114) >> 16 & 0xFFFF) == Ac97::kSrDmaHalted);  // PCM out SR at 0x116
    r.st32(kAc97Base + Ac97::kGlobCnt, 0x2);
    CHECK(r.ld32(kAc97Base + Ac97::kGlobCnt) == 0x2);
    // RR on the PCM out channel resets it and self-clears; other channels keep their registers.
    r.st32(kAc97Base + 0x110, 0x01234560);  // BDBAR
    r.st32(kAc97Base + 0x100, 0x07654320);
    r.ctx.x[0] = Ac97::kCrResetRegs;
    CHECK(r.run(STRB_W0_X1, kAc97Base + 0x11B) == FaultResult::Handled);
    CHECK(r.run(LDRB_W0_X1, kAc97Base + 0x11B) == FaultResult::Handled && r.ctx.x[0] == 0);
    CHECK(r.ld32(kAc97Base + 0x110) == 0 && r.ld32(kAc97Base + 0x100) == 0x07654320);
    CHECK(r.dev.ac97.peek(Ac97::kPoSr, 2) == Ac97::kSrDmaHalted && r.dev.ac97.channel_resets() == 1);
    r.ctx.x[0] = 0x1;  // run bit alone: stored, no reset
    CHECK(r.run(STRB_W0_X1, kAc97Base + 0x17B) == FaultResult::Handled && r.dev.ac97.peek(0x17B, 1) == 1);
    CHECK(r.dev.ac97.channel_resets() == 1);
    r.dev.reset();
    CHECK(r.dev.ac97.peek(Ac97::kGlobCnt, 4) == 0 && r.dev.ac97.peek(Ac97::kMcSr, 2) == Ac97::kSrDmaHalted);
}

// APU GP mailbox acknowledgement (apu.hpp): only while the GP runs and its scratch table is set; the word at the
// mailbox offset, reached through the scatter-gather table, is consumed. Synthetic RAM and values.
TEST(apu_gp_mailbox_ack) {
    Rig r;
    static uint8_t ram[0x4000];
    r.dev.apu.set_ram(RamView{nullptr, [](void*, uint32_t phys, uint32_t len) -> uint8_t* {
        return phys < sizeof ram && len <= sizeof ram - phys ? ram + phys : nullptr;
    }});
    const uint32_t table = 0x1000, page = 0x3000;
    ram[table + 0] = 0x00; ram[table + 1] = 0x30;  // entry 0 -> physical page 0x3000
    ram[page + Apu::kGpMailbox] = 3;
    CHECK(r.dev.apu.frame() == 0);  // GP held in reset
    r.st32(kApuBase + Apu::kGpRst, Apu::kRstRunning);
    CHECK(r.dev.apu.frame() == 0);  // no scratch table yet
    r.st32(kApuBase + Apu::kGpSAddr, table);
    r.st32(kApuBase + Apu::kGpSMaxSge, 4);
    CHECK(r.dev.apu.frame() == 1 && ram[page + Apu::kGpMailbox] == 0 && r.dev.apu.gp_commands() == 1);
    CHECK(r.dev.apu.frame() == 0);  // nothing pending
    ram[page + Apu::kGpMailbox + 3] = 0x80;
    r.st32(kApuBase + Apu::kGpRst, 1);  // DSP core held: not acknowledged
    CHECK(r.dev.apu.frame() == 0 && ram[page + Apu::kGpMailbox + 3] == 0x80);
}

// APU voice processor (apu.hpp): the NV1BA0 PIO methods build voice structures in guest RAM, VOICE_ON links voices
// into a list, each 32-sample frame advances the play position (CBO) by 32 * 2^(pitch/4096), a buffer voice loops
// or ends (voice off, notifier, interrupt), an idle voice traps the front end when asked, and a stream voice walks
// its segment list. Synthetic RAM, voices and values.
namespace {
uint8_t g_vp_ram[0x10000];
uint32_t vp_rd(uint32_t pa) {
    return uint32_t(g_vp_ram[pa]) | uint32_t(g_vp_ram[pa + 1]) << 8 | uint32_t(g_vp_ram[pa + 2]) << 16 |
           uint32_t(g_vp_ram[pa + 3]) << 24;
}
constexpr uint32_t kVoices = 0x2000, kNotes = 0x8000, kSsl = 0xA000;
struct VpRig : Rig {
    VpRig() {
        std::fill(std::begin(g_vp_ram), std::end(g_vp_ram), 0);
        dev.apu.set_ram(RamView{nullptr, [](void*, uint32_t phys, uint32_t len) -> uint8_t* {
            return phys < sizeof g_vp_ram && len <= sizeof g_vp_ram - phys ? g_vp_ram + phys : nullptr;
        }});
        st32(kApuBase + Apu::kVpVAddr, kVoices);
        st32(kApuBase + Apu::kVpSslAddr, kSsl);
        st32(kApuBase + Apu::kFeNAddr, kNotes);
        for (uint32_t top : {Apu::kTvl2d, Apu::kTvl3d, Apu::kTvlMp}) st32(kApuBase + top, Apu::kNoVoice);
        st32(kApuBase + Apu::kSeCtl, 0x8);  // XCNTMODE on
    }
    void m(uint32_t method, uint32_t arg) { st32(kApuBase + Apu::kVpBase + method, arg); }
    uint32_t field(uint32_t v, uint32_t off) { return vp_rd(kVoices + v * Apu::kVoiceSize + off); }
    uint32_t cbo(uint32_t v) { return field(v, Apu::kVoOffset) & 0xFFFFFF; }
    bool active(uint32_t v) { return field(v, Apu::kVoState) & Apu::kStateActive; }
    uint8_t note_status(uint32_t v, unsigned n) { return g_vp_ram[kNotes + 16 * (2 + 4 * v + n) + 15]; }
    // A buffer voice: format, base, loop start, end, pitch; then VOICE_ON into the 2D list.
    void buffer_voice(uint32_t v, uint32_t fmt, uint32_t lbo, uint32_t ebo, int16_t pitch) {
        m(Apu::kMCurrentVoice, v);
        m(0x304, fmt);  // SET_VOICE_CFG_FMT
        m(Apu::kMBufBase, 0x4000);
        m(Apu::kMBufLbo, lbo);
        m(Apu::kMBufEbo, ebo);
        m(Apu::kMPitch, uint32_t(uint16_t(pitch)) << 16);
        m(Apu::kMAntecedent, 1u << 16);  // list: 2D top
        m(Apu::kMVoiceOn, v);
    }
};
}  // namespace

TEST(apu_vp_buffer_voice_position_loop_and_end) {
    VpRig r;
    r.buffer_voice(3, 0, 0, 1000, 0);  // 48 kHz: 32 samples per frame
    CHECK(r.ld32(kApuBase + Apu::kTvl2d) == 3 && (r.field(3, Apu::kVoPitchLink) & 0xFFFF) == Apu::kNoVoice);
    CHECK(r.active(3) && r.cbo(3) == 0 && r.dev.apu.vp_voices_on() == 1);
    CHECK(r.ld32(kApuBase + Apu::kFeDecMeth) == Apu::kMVoiceOn && r.ld32(kApuBase + Apu::kFeDecParam) == 3);
    CHECK(r.dev.apu.vp_run(10) == 10 && r.cbo(3) == 320);
    // Half rate (pitch -4096): 16 samples per frame. Voice 4 goes to the head of the list.
    r.buffer_voice(4, Apu::kFmtLoop, 100, 200, -4096);
    CHECK(r.ld32(kApuBase + Apu::kTvl2d) == 4 && (r.field(4, Apu::kVoPitchLink) & 0xFFFF) == 3);
    r.dev.apu.vp_run(6);
    CHECK(r.cbo(4) == 96 && r.cbo(3) == 512);
    r.dev.apu.vp_run(7);  // voice 4 reaches 208 > EBO 200: plays through 200, loops, carries 7 past LBO 100
    CHECK(r.cbo(4) == 107 && r.active(4));
    // Voice 3 ends at EBO: off, SSLA notifier done, FE voice/notify interrupt bits; line raised once enabled.
    r.dev.apu.vp_run(16);
    CHECK(!r.active(3) && r.cbo(3) == 1000 && r.dev.apu.vp_voices_ended() == 1);
    CHECK(r.note_status(3, 0) == 1 && r.dev.apu.vp_notifies() == 1);
    CHECK((r.ld32(kApuBase + Apu::kIsts) & (Apu::kIstsFeVoice | Apu::kIstsFeNotify)) != 0);
    CHECK(!r.irq.asserted(IrqSource::Apu));
    r.st32(kApuBase + Apu::kIen, Apu::kIstsFeVoice);
    CHECK(r.irq.asserted(IrqSource::Apu) && (r.ld32(kApuBase + Apu::kIsts) & Apu::kIstsGint));
    r.st32(kApuBase + Apu::kIsts, Apu::kIstsFeVoice | Apu::kIstsFeNotify);
    CHECK(!r.irq.asserted(IrqSource::Apu) && r.ld32(kApuBase + Apu::kIsts) == 0);
    // Pause stops the position; a locked voice is not advanced either.
    const uint32_t at = r.cbo(4);
    r.m(Apu::kMVoicePause, 4 | 1u << 18);
    r.dev.apu.vp_run(2);
    CHECK(r.cbo(4) == at);
    r.m(Apu::kMVoicePause, 4);
    r.m(Apu::kMCurrentVoice, 4);
    r.m(Apu::kMVoiceLock, 1);
    r.dev.apu.vp_run(2);
    CHECK(r.cbo(4) == at);
    r.m(Apu::kMVoiceLock, 0);
    r.dev.apu.vp_run(2);
    CHECK(r.cbo(4) == at + 32);
    // XCNTMODE off or the front end halted: no frames run.
    r.st32(kApuBase + Apu::kSeCtl, 0);
    CHECK(r.dev.apu.vp_run(5) == 0);
    r.st32(kApuBase + Apu::kSeCtl, 0x8);
    r.st32(kApuBase + Apu::kFeCtl, Apu::kFeCtlHalted);
    CHECK(r.dev.apu.vp_run(5) == 0);
}

TEST(apu_vp_idle_voice_traps_the_front_end) {
    VpRig r;
    r.buffer_voice(7, 0, 0, 0x100000, 0);
    r.m(Apu::kMVoiceOff, 7);  // off but still linked
    CHECK(!r.active(7) && r.note_status(7, 0) == 1);
    CHECK(r.dev.apu.vp_run(3) == 3 && r.dev.apu.vp_traps() == 0);  // idle-voice trap not requested
    r.st32(kApuBase + Apu::kFeTForce1, Apu::kForceIdleVoice);
    r.st32(kApuBase + Apu::kIen, Apu::kIstsFeTrap);
    CHECK(r.dev.apu.vp_run(3) == 1 && r.dev.apu.vp_traps() == 1);
    CHECK((r.ld32(kApuBase + Apu::kFeCtl) & Apu::kFeCtlModeMask) == Apu::kFeCtlTrapped);
    CHECK(r.ld32(kApuBase + Apu::kFeDecMeth) == Apu::kMethIdleVoice && r.ld32(kApuBase + Apu::kFeDecParam) == 7);
    CHECK(r.irq.asserted(IrqSource::Apu));
    CHECK(r.dev.apu.vp_run(3) == 0);  // waits for the driver
    // The driver unlinks the voice and frees the front end.
    r.st32(kApuBase + Apu::kTvl2d, Apu::kNoVoice);
    r.st32(kApuBase + Apu::kFeCtl, 0);
    r.st32(kApuBase + Apu::kIsts, Apu::kIstsFeTrap);
    CHECK(!r.irq.asserted(IrqSource::Apu));
    CHECK(r.dev.apu.vp_run(3) == 3 && r.dev.apu.vp_traps() == 1);
}

TEST(apu_vp_cyclic_voice_list_advances_each_voice_once_per_frame) {
    VpRig r;
    r.buffer_voice(5, 0, 0, 100000, 0);
    r.m(Apu::kMAntecedent, 1u << 16);
    r.m(Apu::kMVoiceOn, 5);  // VOICE_ON again while it is the head: links voice 5 to itself
    CHECK((r.field(5, Apu::kVoPitchLink) & 0xFFFF) == 5);
    CHECK(r.dev.apu.vp_run(2) == 2 && r.cbo(5) == 64);
    // A two-voice cycle across lists (6 -> 7 -> 6, 7 also the 3D head): each still advances once per frame.
    r.buffer_voice(6, 0, 0, 100000, 0);
    r.buffer_voice(7, 0, 0, 100000, 0);
    r.st32(kApuBase + Apu::kTvl2d, 6);
    r.st32(kApuBase + Apu::kTvl3d, 7);
    g_vp_ram[kVoices + 7 * Apu::kVoiceSize + Apu::kVoPitchLink] = 6;
    g_vp_ram[kVoices + 7 * Apu::kVoiceSize + Apu::kVoPitchLink + 1] = 0;
    CHECK(r.dev.apu.vp_run(1) == 1 && r.cbo(6) == 32 && r.cbo(7) == 32);
}

TEST(apu_vp_stream_voice_walks_its_segment_list) {
    VpRig r;
    // Two segments of 64 samples in SSL A (pages 0-1), one in SSL B (page 2): (offset, length) pairs.
    r.m(Apu::kMCurrentSsl, 0);
    r.m(Apu::kMSslSegFirst + 0, 0x5000);
    r.m(Apu::kMSslSegFirst + 4, 64);
    r.m(Apu::kMSslSegFirst + 8, 0x5100);
    r.m(Apu::kMSslSegFirst + 12, 64);
    r.m(Apu::kMSslSegFirst + 16, 0x5200);
    r.m(Apu::kMSslSegFirst + 20, 64);
    CHECK(vp_rd(kSsl + 8) == 0x5100 && vp_rd(kSsl + 20) == 64);
    r.m(Apu::kMCurrentVoice, 9);
    r.m(0x304, Apu::kFmtStream | Apu::kFmtPersist);
    r.m(Apu::kMSslA, 0u << 8 | 2);  // base page 0, 2 segments
    r.m(Apu::kMSslB, 2u << 8 | 1);  // base page 2, 1 segment
    r.m(Apu::kMAntecedent, 1u << 16);
    r.m(Apu::kMVoiceOn, 9);
    r.dev.apu.vp_run(1);
    CHECK(r.cbo(9) == 32);
    r.dev.apu.vp_run(1);  // 64 > 63 (last sample): next segment of A at 0
    CHECK(r.cbo(9) == 0 && r.note_status(9, 0) == 0);
    r.dev.apu.vp_run(2);  // end of A: SSLA done, on to B
    CHECK(r.note_status(9, 0) == 1 && r.note_status(9, 1) == 0);
    r.dev.apu.vp_run(2);  // end of B: SSLB done, back to A
    CHECK(r.note_status(9, 1) == 1 && r.active(9) && r.dev.apu.vp_notifies() == 2);
    // A list with no packets left: a persistent stream stays on and reports done; position held at 0.
    r.m(Apu::kMCurrentVoice, 9);
    r.m(Apu::kMSslA, 0);
    g_vp_ram[kNotes + 16 * (2 + 4 * 9) + 15] = 0;
    r.dev.apu.vp_run(1);
    CHECK(r.active(9) && r.cbo(9) == 0 && r.note_status(9, 0) == 1);
}
