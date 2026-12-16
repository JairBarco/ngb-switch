// SPDX-License-Identifier: GPL-3.0-or-later
// MCPX APU register model, minimal: enough register behaviour for the XDK audio library's start-up and its PIO
// method path to complete, with no sound produced (the audio output of this port is the HLE mixer,
// PLATFORM_CODE.md section 3). Everything not listed below is plain storage, as StubDevice.
//
// Modelled (offsets inside the 512 KiB window at 0xFE800000):
//   0x01000 ISTS       interrupt status, write 1 to clear; the line follows ISTS & IEN (level-triggered).
//   0x01004 IEN        interrupt enable (storage; re-evaluates the line).
//   0x01334 FEMEMDATA  a write stores the value at the guest physical address held in FEMEMADDR (0x01324): the
//                      front end's notifier write, completed at once.
//   0x0200C XGSCNT     global sample counter: samples at 48 kHz since the clock origin, in steps of one 32-sample
//                      frame.
//   0x20010 VP PIO_FREE (NV1BA0 class) free space of the voice processor's PIO method FIFO: always 0x80 (the FIFO is
//                      drained at once, so a caller that waits for space never spins).
//   GP command mailbox: the global processor (a DSP56300 running a program the audio library loads) is not emulated.
//                      Instead, once per APU service tick (frame()), while the GP is out of reset (GPRST 0x3FFFC
//                      bits 0 and 1 set) and its scratch scatter-gather table is set (GPSADDR 0x02040, entries of 8
//                      bytes whose first word is a physical page, xemu gp_ep.c scatter_gather_rw), a nonzero word at
//                      a mailbox offset of the GP scratch space is consumed (set to 0): the command is acknowledged
//                      as the DSP program would after running it. Default mailbox: scratch offset 0x810, observed on
//                      the host boot harness (the audio library writes a command there and spins until it reads 0;
//                      counts only, no title data). The same acknowledgement is done by ngbrecomp's xboxrecomp
//                      src/apu/apu_dsp.c "DSP doorbell ack" at fixed addresses (read for facts only).
// Behaviour taken from xemu hw/xbox/mcpx/apu/apu.c (mcpx_apu_read/mcpx_apu_write), apu_regs.h and vp/vp.c (vp_read),
// https://github.com/xemu-project/xemu, read 2026-12-15 for facts only (LGPL-2.1+); no code copied.
// Register names follow xemu's apu_regs.h. One source: unverified against hardware.
//
// The access callbacks run inside the MMIO fault handler: no allocation, no locks, no logging (async-signal-safe).
#pragma once
#include <cstdint>

#include "irq.hpp"
#include "mmio_bus.hpp"
#include "nv2a.hpp"  // RamView
#include "stub_device.hpp"

namespace ngb::dev {

class Apu {
public:
    static constexpr uint32_t kSize = 0x80000;
    static constexpr uint32_t kIsts = 0x1000, kIen = 0x1004, kFeMemAddr = 0x1324, kFeMemData = 0x1334,
                              kXgsCnt = 0x200C, kVpPioFree = 0x20010;
    static constexpr uint32_t kPioFreeValue = 0x80;
    static constexpr uint32_t kSampleRate = 48000, kSamplesPerFrame = 32;
    static constexpr uint32_t kGpSAddr = 0x2040, kGpSMaxSge = 0x20D4, kGpRst = 0x3FFFC, kRstRunning = 0x3;
    static constexpr uint32_t kGpMailbox = 0x810;  // GP scratch offset (see above)

    // Guest time source for XGSCNT, in nanoseconds (the scheduler's clock in the runtime). Must be signal-safe.
    struct Clock {
        void* user = nullptr;
        int64_t (*now_ns)(void* user) = nullptr;
    };

    Apu() : regs_(IrqSource::Apu, kSize) {}
    Apu(const Apu&) = delete;
    Apu& operator=(const Apu&) = delete;

    void reset();
    void set_ram(RamView ram) { ram_ = ram; }
    void set_clock(Clock c) { clock_ = c; }
    void set_irq_sink(IrqSink* s) { irq_ = s; }

    mem::MmioOps ops() { return mem::MmioOps{this, &Apu::mmio_read, &Apu::mmio_write}; }
    const StubDevice& regs() const { return regs_; }
    uint64_t reads() const { return regs_.reads(); }
    uint64_t writes() const { return regs_.writes(); }
    uint64_t notifier_writes() const { return notifier_writes_; }
    uint64_t pio_free_reads() const { return pio_free_reads_; }

    // APU service tick (the runtime calls it once per vblank, outside the fault handler): acknowledges GP mailbox
    // commands. Returns the number acknowledged.
    unsigned frame();
    uint64_t gp_commands() const { return gp_commands_; }

    // Raises interrupt status bits (a source inside the APU model; none yet besides tests).
    void raise(uint32_t ists_bits);

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    uint32_t reg(uint32_t off) const { return static_cast<uint32_t>(regs_.peek(off, 4)); }
    void store(uint32_t off, uint32_t v);
    void update_irq();

    StubDevice regs_;
    RamView ram_;
    Clock clock_;
    IrqSink* irq_ = nullptr;
    uint64_t notifier_writes_ = 0, pio_free_reads_ = 0, gp_commands_ = 0;
};

}  // namespace ngb::dev
