// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal NV2A register model on the MMIO device bus (ADR 0018): PMC, PFIFO, PGRAPH and PCRTC interrupt
// status/enable pairs, the PFIFO DMA pushbuffer put/get pointers (through PFIFO CACHE1 and the channel-0 USER
// area), and the line to the interrupt path. It draws nothing: in this port drawing comes from the D3D hooks
// (RENDERER.md section 4); the NV2A model only has to keep the guest's fences, vblank and pushbuffer bookkeeping
// moving. Design and sources: docs/architecture/RENDERER.md section 18.
//
// Register offsets are facts read from xemu (hw/xbox/nv2a/nv2a_regs.h, nv2a.c, pmc.c, pfifo.c, user.c at
// 9896f073e739; LGPL-2.1-or-later, no code copied, docs/ATTRIBUTION.md). Labels in comments: (1) single source.
//
// Threading: the MMIO callbacks run on the thread executing guest code (directly from the lift-time slow path, or
// from the fault handler). raise_*() are meant to be called on that same thread too (the vblank comes from a
// scheduler device timer, KSHIM_SCHED_GLUE.md sections 5 and 8), so the IRQ level reported to the sink is never
// reordered. State is atomic only so diagnostics may read it from elsewhere. No locks, no allocation.
#pragma once
#include <atomic>
#include <cstdint>

#include "access_log.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"

namespace ngb::dev {

namespace nv2a {
// Block offsets inside the 16 MiB register window (xemu nv2a.c block table, (1)).
constexpr uint32_t kPmc = 0x000000;     // size 0x1000
constexpr uint32_t kPfifo = 0x002000;   // size 0x2000
constexpr uint32_t kPgraph = 0x400000;  // size 0x2000
constexpr uint32_t kPcrtc = 0x600000;   // size 0x1000
constexpr uint32_t kUser = 0x800000;    // size 0x800000, one 64 KiB page per channel (user.c: channel = addr >> 16)

// Registers, as offsets inside the window (block offset + register offset from nv2a_regs.h, (1)).
constexpr uint32_t PMC_BOOT_0 = kPmc + 0x000;
constexpr uint32_t PMC_INTR_0 = kPmc + 0x100;
constexpr uint32_t PMC_INTR_EN_0 = kPmc + 0x140;
constexpr uint32_t PFIFO_INTR_0 = kPfifo + 0x100;
constexpr uint32_t PFIFO_INTR_EN_0 = kPfifo + 0x140;
constexpr uint32_t PFIFO_CACHE1_DMA_PUT = kPfifo + 0x1240;
constexpr uint32_t PFIFO_CACHE1_DMA_GET = kPfifo + 0x1244;
constexpr uint32_t PGRAPH_INTR = kPgraph + 0x100;
constexpr uint32_t PGRAPH_INTR_EN = kPgraph + 0x140;
constexpr uint32_t PCRTC_INTR_0 = kPcrtc + 0x100;
constexpr uint32_t PCRTC_INTR_EN_0 = kPcrtc + 0x140;
constexpr uint32_t USER_DMA_PUT = kUser + 0x40;  // channel 0
constexpr uint32_t USER_DMA_GET = kUser + 0x44;

// PMC_INTR_0 bits (nv2a_regs.h, (1)).
constexpr uint32_t PMC_INTR_PFIFO = 1u << 8;
constexpr uint32_t PMC_INTR_PGRAPH = 1u << 12;
constexpr uint32_t PMC_INTR_PCRTC = 1u << 24;
constexpr uint32_t PCRTC_INTR_VBLANK = 1u << 0;

// PMC_BOOT_0 reset value: "chipset and stepping: NV2A, A03, Rev 0" (xemu pmc.c, (1)).
constexpr uint32_t kBoot0 = 0x02A000A3;
}  // namespace nv2a

// Receives the pushbuffer range [get, put) each time the guest moves a pointer. Returns the new get. Called from
// MMIO callbacks, so it must not block or allocate: the planned gfx consumer only records the range and lets the
// render thread decode it (RENDERER.md section 18.3). No such consumer exists yet in src/gfx.
class PushbufferSink {
public:
    virtual ~PushbufferSink() = default;
    virtual uint32_t kick(uint32_t get, uint32_t put) = 0;
};

struct Nv2aStats {
    uint64_t kicks = 0;          // pointer writes that reached the pusher
    uint64_t bytes_drained = 0;  // bytes skipped because no sink is attached (get = put)
    uint64_t vblanks = 0;
    uint64_t unmodelled = 0;     // accesses to registers this model does not know (see unmodelled_log())
};

class Nv2a {
public:
    static constexpr uint32_t kWindowSize = 0x1000000;  // 16 MiB BAR0 (xemu nv2a.c; xboxdevwiki Memory)

    Nv2a() { reset(); }
    Nv2a(const Nv2a&) = delete;
    Nv2a& operator=(const Nv2a&) = delete;

    void reset();
    void set_irq_sink(IrqSink* s);
    void set_pushbuffer_sink(PushbufferSink* s) { pb_ = s; }

    mem::MmioOps ops() { return mem::MmioOps{this, &Nv2a::mmio_read, &Nv2a::mmio_write}; }

    // Interrupt sources (device side). Each sets pending bits and re-evaluates the line.
    void raise_vblank();
    void raise_pfifo(uint32_t bits);
    void raise_pgraph(uint32_t bits);

    // Register state for tests and diagnostics.
    uint32_t pmc_pending() const;  // the value PMC_INTR_0 reads as
    bool irq_line() const { return line_.load(std::memory_order_acquire); }
    uint32_t dma_put() const { return put_.load(std::memory_order_acquire); }
    uint32_t dma_get() const { return get_.load(std::memory_order_acquire); }
    Nv2aStats stats() const;
    const AccessLog& unmodelled_log() const { return unknown_; }

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    bool read32(uint32_t off, uint32_t& v);
    void write32(uint32_t off, uint32_t v);
    void kick();
    void update_irq();

    IrqSink* irq_ = nullptr;
    PushbufferSink* pb_ = nullptr;
    std::atomic<uint32_t> pmc_en_{0}, pfifo_intr_{0}, pfifo_en_{0}, pgraph_intr_{0}, pgraph_en_{0}, pcrtc_intr_{0},
        pcrtc_en_{0}, put_{0}, get_{0};
    std::atomic<bool> line_{false};
    std::atomic<uint64_t> kicks_{0}, drained_{0}, vblanks_{0};
    AccessLog unknown_;
};

}  // namespace ngb::dev
