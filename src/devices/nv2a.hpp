// SPDX-License-Identifier: GPL-3.0-or-later
// NV2A register model on the MMIO device bus (ADR 0018): PMC, PFIFO, PGRAPH and PCRTC interrupt status/enable
// pairs, a PFIFO DMA pusher and puller that consume the guest's pushbuffer from guest RAM, a stub PGRAPH that
// handles the synchronisation methods (object binding and context switch, software-method NOP, flip
// counters, semaphores, reference counter), instance memory (RAMIN), and the line to the interrupt path. It draws
// nothing: every method reaches a MethodSink, and in this port drawing comes from the D3D hooks (RENDERER.md
// section 4). Design and sources: docs/architecture/RENDERER.md section 18.3.
//
// Facts come from xemu (hw/xbox/nv2a/nv2a_regs.h, nv2a.c, pmc.c, pfifo.c, user.c, pgraph/pgraph.c at
// 9896f073e739; LGPL-2.1-or-later, read for facts only, no code copied) and envytools (docs/hw/fifo/dma-pusher.rst,
// puller.rst; MIT). docs/ATTRIBUTION.md. Labels in comments: (1) single source, (U) unverified.
//
// Threading: the MMIO callbacks run on the thread executing guest code (lift-time slow path or fault handler) and
// the pusher runs synchronously inside them. raise_*() run on that same thread too (the vblank comes from a
// scheduler device timer, KSHIM_SCHED_GLUE.md sections 5 and 8), so the IRQ level reported to the sink is never
// reordered. Counters are atomic so diagnostics may read them from elsewhere. No locks; the only allocation is the
// 1 MiB RAMIN store, in the constructor.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>

#include "access_log.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"

namespace ngb::dev {

namespace nv2a {
// Block offsets inside the 16 MiB register window (xemu nv2a.c block table, (1)).
constexpr uint32_t kPmc = 0x000000;     // size 0x1000
constexpr uint32_t kPfifo = 0x002000;   // size 0x2000
constexpr uint32_t kPfb = 0x100000;     // size 0x1000
constexpr uint32_t kPgraph = 0x400000;  // size 0x2000
constexpr uint32_t kPcrtc = 0x600000;   // size 0x1000
constexpr uint32_t kPramin = 0x700000;  // size 0x100000 (instance memory window)
constexpr uint32_t kUser = 0x800000;    // size 0x800000, one 64 KiB page per channel (user.c: channel = addr >> 16)
constexpr uint32_t kPfbSize = 0x1000, kPfifoSize = 0x2000, kPgraphSize = 0x2000, kRaminSize = 0x100000;

// Registers, as offsets inside the window (block offset + register offset from nv2a_regs.h, (1)).
constexpr uint32_t PMC_BOOT_0 = kPmc + 0x000;
constexpr uint32_t PMC_INTR_0 = kPmc + 0x100;
constexpr uint32_t PMC_INTR_EN_0 = kPmc + 0x140;
constexpr uint32_t PFIFO_INTR_0 = kPfifo + 0x100;
constexpr uint32_t PFIFO_INTR_EN_0 = kPfifo + 0x140;
constexpr uint32_t PFIFO_RAMHT = kPfifo + 0x210;
constexpr uint32_t PFIFO_RUNOUT_STATUS = kPfifo + 0x400;
constexpr uint32_t PFIFO_MODE = kPfifo + 0x504;
constexpr uint32_t PFIFO_CACHE1_PUSH0 = kPfifo + 0x1200;
constexpr uint32_t PFIFO_CACHE1_PUSH1 = kPfifo + 0x1204;
constexpr uint32_t PFIFO_CACHE1_STATUS = kPfifo + 0x1214;
constexpr uint32_t PFIFO_CACHE1_DMA_PUSH = kPfifo + 0x1220;
constexpr uint32_t PFIFO_CACHE1_DMA_STATE = kPfifo + 0x1228;
constexpr uint32_t PFIFO_CACHE1_DMA_INSTANCE = kPfifo + 0x122C;
constexpr uint32_t PFIFO_CACHE1_DMA_CTL = kPfifo + 0x1230;
constexpr uint32_t PFIFO_CACHE1_DMA_PUT = kPfifo + 0x1240;
constexpr uint32_t PFIFO_CACHE1_DMA_GET = kPfifo + 0x1244;
constexpr uint32_t PFIFO_CACHE1_REF = kPfifo + 0x1248;
constexpr uint32_t PFIFO_CACHE1_DMA_SUBROUTINE = kPfifo + 0x124C;
constexpr uint32_t PFIFO_CACHE1_PULL0 = kPfifo + 0x1250;
constexpr uint32_t PFIFO_CACHE1_PULL1 = kPfifo + 0x1254;
constexpr uint32_t PFIFO_CACHE1_ENGINE = kPfifo + 0x1280;
constexpr uint32_t PFIFO_CACHE1_DMA_DCOUNT = kPfifo + 0x12A0;
constexpr uint32_t PFIFO_CACHE1_DMA_GET_JMP_SHADOW = kPfifo + 0x12A4;
constexpr uint32_t PFIFO_CACHE1_DMA_RSVD_SHADOW = kPfifo + 0x12A8;
constexpr uint32_t PFIFO_CACHE1_DMA_DATA_SHADOW = kPfifo + 0x12AC;
constexpr uint32_t PGRAPH_INTR = kPgraph + 0x100;
constexpr uint32_t PGRAPH_NSOURCE = kPgraph + 0x108;
constexpr uint32_t PGRAPH_INTR_EN = kPgraph + 0x140;
constexpr uint32_t PGRAPH_CTX_CONTROL = kPgraph + 0x144;
constexpr uint32_t PGRAPH_CTX_USER = kPgraph + 0x148;
constexpr uint32_t PGRAPH_CTX_SWITCH1 = kPgraph + 0x14C;  // SWITCH1..5 at +0x14C..+0x15C
constexpr uint32_t PGRAPH_CTX_CACHE1 = kPgraph + 0x160;   // CACHE1..5 at +0x160/+0x180/+0x1A0/+0x1C0/+0x1E0, x8
constexpr uint32_t PGRAPH_STATUS = kPgraph + 0x700;       // envytools nv10 PGRAPH STATUS; 0 = idle (U)
constexpr uint32_t PGRAPH_TRAPPED_ADDR = kPgraph + 0x704;
constexpr uint32_t PGRAPH_TRAPPED_DATA_LOW = kPgraph + 0x708;
// Clear values: kept in PGRAPH registers, where the guest's software-method handler reads them back (the XDK uses
// them to pass a callback and its context with a software-method NOP). xemu nv2a_regs.h / pgraph.c, (1).
constexpr uint32_t PGRAPH_COLORCLEARVALUE = kPgraph + 0x186C;
constexpr uint32_t PGRAPH_ZSTENCILCLEARVALUE = kPgraph + 0x1A88;
constexpr uint32_t PGRAPH_SURFACE = kPgraph + 0x710;
constexpr uint32_t PGRAPH_INCREMENT = kPgraph + 0x71C;
constexpr uint32_t PGRAPH_FIFO = kPgraph + 0x720;
constexpr uint32_t PGRAPH_SEMAPHOREOFFSET = kPgraph + 0x19A0;
constexpr uint32_t PCRTC_INTR_0 = kPcrtc + 0x100;
constexpr uint32_t PCRTC_INTR_EN_0 = kPcrtc + 0x140;
constexpr uint32_t PCRTC_START = kPcrtc + 0x800;   // scan-out start address (stored)
constexpr uint32_t PCRTC_RASTER = kPcrtc + 0x808;  // current scan line; xemu returns a counter that advances per read
constexpr uint32_t PFB_CSTATUS = kPfb + 0x20C;     // memory size in bytes
constexpr uint32_t PFB_WBC = kPfb + 0x410;         // write-back cache; 0 = no flush pending
constexpr uint32_t USER_DMA_PUT = kUser + 0x40;  // channel 0
constexpr uint32_t USER_DMA_GET = kUser + 0x44;
constexpr uint32_t USER_REF = kUser + 0x48;

// PMC_INTR_0 bits (nv2a_regs.h, (1)).
constexpr uint32_t PMC_INTR_PFIFO = 1u << 8;
constexpr uint32_t PMC_INTR_PGRAPH = 1u << 12;
constexpr uint32_t PMC_INTR_PCRTC = 1u << 24;
constexpr uint32_t PCRTC_INTR_VBLANK = 1u << 0;

// PFIFO bits (nv2a_regs.h).
constexpr uint32_t PFIFO_INTR_CACHE_ERROR = 1u << 0;
constexpr uint32_t PFIFO_INTR_DMA_PUSHER = 1u << 12;
constexpr uint32_t PFIFO_INTR_SEMAPHORE = 1u << 20;
constexpr uint32_t RUNOUT_LOW_MARK = 1u << 4;
constexpr uint32_t CACHE1_STATUS_LOW_MARK = 1u << 4;  // cache empty
constexpr uint32_t PUSH0_ACCESS = 1u << 0;
constexpr uint32_t DMA_PUSH_ACCESS = 1u << 0;
constexpr uint32_t DMA_PUSH_STATE_BUSY = 1u << 4;
constexpr uint32_t DMA_PUSH_STATUS_SUSPENDED = 1u << 12;
constexpr uint32_t DMA_PUSH_ACQUIRE = 1u << 16;
constexpr uint32_t DMA_CTL_VALID = 1u << 31;
constexpr uint32_t PULL0_ACCESS = 1u << 0;
// CACHE1_DMA_STATE fields and error codes.
constexpr uint32_t DMA_STATE_NON_INC = 1u << 0;
constexpr uint32_t DMA_STATE_ERROR_SHIFT = 29;
enum PusherError : uint32_t { kErrNone = 0, kErrCall = 1, kErrReturn = 3, kErrReservedCmd = 4, kErrProtection = 6 };

// PGRAPH bits (nv2a_regs.h).
constexpr uint32_t PGRAPH_INTR_NOTIFY = 1u << 0;
constexpr uint32_t PGRAPH_INTR_CONTEXT_SWITCH = 1u << 12;
constexpr uint32_t PGRAPH_INTR_ERROR = 1u << 20;
constexpr uint32_t PGRAPH_NSOURCE_NOTIFICATION = 1u << 0;
constexpr uint32_t PGRAPH_CTX_CONTROL_CHID_VALID = 1u << 16;
constexpr uint32_t PGRAPH_FIFO_ACCESS = 1u << 0;

// Puller built-in methods (envytools puller.rst: NV10+ REF_CNT, NV1A+ old-style semaphores).
constexpr uint32_t M_SET_OBJECT = 0x0000;
constexpr uint32_t M_REF_CNT = 0x0050;
constexpr uint32_t M_DMA_SEMAPHORE = 0x0060;
constexpr uint32_t M_SEMAPHORE_OFFSET = 0x0064;
constexpr uint32_t M_SEMAPHORE_ACQUIRE = 0x0068;
constexpr uint32_t M_SEMAPHORE_RELEASE = 0x006C;

// Kelvin (class 0x97) methods the stub PGRAPH acts on (nv2a_regs.h).
constexpr uint32_t kKelvin = 0x97;
constexpr uint32_t K_NO_OPERATION = 0x0100;
constexpr uint32_t K_WAIT_FOR_IDLE = 0x0110;
constexpr uint32_t K_SET_FLIP_READ = 0x0120;
constexpr uint32_t K_SET_FLIP_WRITE = 0x0124;
constexpr uint32_t K_SET_FLIP_MODULO = 0x0128;
constexpr uint32_t K_FLIP_INCREMENT_WRITE = 0x012C;
constexpr uint32_t K_FLIP_STALL = 0x0130;
constexpr uint32_t K_SET_CONTEXT_DMA_SEMAPHORE = 0x01A4;
constexpr uint32_t K_SET_SEMAPHORE_OFFSET = 0x1D6C;
constexpr uint32_t K_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70;
constexpr uint32_t K_SET_ZSTENCIL_CLEAR_VALUE = 0x1D8C;
constexpr uint32_t K_SET_COLOR_CLEAR_VALUE = 0x1D90;

// PMC_BOOT_0 reset value: "chipset and stepping: NV2A, A03, Rev 0" (xemu pmc.c, (1)).
constexpr uint32_t kBoot0 = 0x02A000A3;
}  // namespace nv2a

// Guest physical RAM as the device sees it (DMA). map() returns a host pointer to [phys, phys + len) or nullptr.
// Called from MMIO callbacks: no blocking, no allocation.
struct RamView {
    void* user = nullptr;
    uint8_t* (*map)(void* user, uint32_t phys, uint32_t len) = nullptr;
    explicit operator bool() const { return map != nullptr; }
};

// Legacy pushbuffer seam, used only while no RamView is attached: receives [get, put) on each put write and
// returns the new get. With no sink either, the model drains (get = put).
class PushbufferSink {
public:
    virtual ~PushbufferSink() = default;
    virtual uint32_t kick(uint32_t get, uint32_t put) = 0;
};

// One method as the puller hands it to an engine (after the RAMHT lookup for object parameters).
struct Nv2aMethod {
    uint32_t subchannel;  // 0..7
    uint32_t grclass;     // graphics class bound to the subchannel (0 if none)
    uint32_t method;      // byte offset, 0x0000..0x1FFC
    uint32_t param;
    bool non_inc;
};

// Receives every method the puller executes (puller built-ins included). Called from the MMIO callback: no
// blocking, no allocation. The planned gfx consumer records and hands work to the render thread.
class MethodSink {
public:
    virtual ~MethodSink() = default;
    virtual void method(const Nv2aMethod& m) = 0;
};

// Fixed-size recorder: counts and a ring of recent methods (tests and the host harness's counts).
class MethodRecorder final : public MethodSink {
public:
    static constexpr unsigned kRing = 256;
    void method(const Nv2aMethod& m) override {
        ring_[total_ % kRing] = m;
        ++total_;
        ++per_subch_[m.subchannel & 7];
        if (m.grclass == nv2a::kKelvin) ++kelvin_;
        const uint32_t i = (m.method >> 2) & 0x7FF;
        if (!(seen_[i >> 5] & (1u << (i & 31)))) {
            seen_[i >> 5] |= 1u << (i & 31);
            ++distinct_;
        }
    }
    uint64_t total() const { return total_; }
    uint64_t kelvin() const { return kelvin_; }
    uint64_t subchannel(unsigned s) const { return per_subch_[s & 7]; }
    unsigned distinct_methods() const { return distinct_; }
    // k-th most recent (0 = newest); valid for k < min(total, kRing).
    const Nv2aMethod& recent(unsigned k) const { return ring_[(total_ - 1 - k) % kRing]; }

private:
    Nv2aMethod ring_[kRing] = {};
    uint64_t total_ = 0, kelvin_ = 0, per_subch_[8] = {};
    uint32_t seen_[64] = {};
    unsigned distinct_ = 0;
};

class Nv2a;

// Process-wide observer (host harness only, tools/host-boot --frames): every Nv2a with guest RAM attached also hands
// each executed method to the tap, after its own sink. attach() runs inside set_ram(), so the tap can read guest
// memory through the model's DMA objects (Nv2a::dma_map). Set before the model is used; null removes it. Same
// thread and allocation rules as MethodSink.
class MethodTap : public MethodSink {
public:
    virtual void attach(Nv2a& n) { (void)n; }
};
void set_method_tap(MethodTap* t);
MethodTap* method_tap();

struct Nv2aStats {
    uint64_t kicks = 0;          // put writes
    uint64_t bytes_drained = 0;  // legacy path: bytes skipped because neither RAM nor sink is attached
    uint64_t vblanks = 0;
    uint64_t unmodelled = 0;     // accesses to registers this model does not know (see unmodelled_log())
    // Pusher/puller (RamView attached).
    uint64_t words = 0;          // pushbuffer words fetched and consumed
    uint64_t methods = 0;        // methods executed by the puller
    uint64_t jumps = 0, calls = 0, returns = 0;
    uint64_t pusher_errors = 0;  // DMA_STATE errors (pusher suspended)
    uint64_t stalls = 0;         // runs that stopped with get != put (puller stalled or acquire pending)
    uint64_t sw_methods = 0;     // NOP with a parameter: PGRAPH ERROR interrupt (software method)
    uint64_t ctx_switches = 0;   // PGRAPH CONTEXT_SWITCH interrupts
    uint64_t ref_writes = 0, semaphore_releases = 0, flips = 0;
};

class Nv2a {
public:
    static constexpr uint32_t kWindowSize = 0x1000000;  // 16 MiB BAR0 (xemu nv2a.c; xboxdevwiki Memory)

    Nv2a();
    Nv2a(const Nv2a&) = delete;
    Nv2a& operator=(const Nv2a&) = delete;

    void reset();
    void set_irq_sink(IrqSink* s);
    void set_pushbuffer_sink(PushbufferSink* s) { pb_ = s; }
    // Attaching guest RAM switches the pushbuffer path from drain/sink to the DMA pusher.
    void set_ram(RamView r, uint32_t ram_size = 64u << 20);
    void set_method_sink(MethodSink* s) { ms_ = s; }

    mem::MmioOps ops() { return mem::MmioOps{this, &Nv2a::mmio_read, &Nv2a::mmio_write}; }

    // Interrupt sources (device side). Each sets pending bits and re-evaluates the line.
    void raise_vblank();
    void raise_pfifo(uint32_t bits);
    void raise_pgraph(uint32_t bits);

    // Runs the pusher until get == put or it stalls (also run after every register write that can unblock it).
    void run_pusher();
    // True when the pusher has nothing left (get == put) and the cache is empty.
    bool idle() const;

    // Register state for tests and diagnostics.
    uint32_t pmc_pending() const;  // the value PMC_INTR_0 reads as
    bool irq_line() const { return line_.load(std::memory_order_acquire); }
    uint32_t dma_put() const { return fifo(nv2a::PFIFO_CACHE1_DMA_PUT); }
    uint32_t dma_get() const { return fifo(nv2a::PFIFO_CACHE1_DMA_GET); }
    uint32_t reg(uint32_t off) const;  // raw PFIFO/PGRAPH register file or RAMIN word
    // Guest RAM behind the DMA object at RAMIN offset `inst`: host pointer to [offset, offset + len) or nullptr when
    // the object, the range (past its limit) or the RAM view is missing. For engine consumers (PGRAPH sinks).
    uint8_t* dma_map(uint32_t inst, uint32_t offset, uint32_t len) const;
    Nv2aStats stats() const;
    const AccessLog& unmodelled_log() const { return unknown_; }

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    uint32_t& fifo(uint32_t off) { return pfifo_[(off - nv2a::kPfifo) >> 2]; }
    uint32_t fifo(uint32_t off) const { return pfifo_[(off - nv2a::kPfifo) >> 2]; }
    uint32_t& gr(uint32_t off) { return pgraph_[(off - nv2a::kPgraph) >> 2]; }
    uint32_t gr(uint32_t off) const { return pgraph_[(off - nv2a::kPgraph) >> 2]; }
    uint32_t ramin32(uint32_t off) const;
    bool read32(uint32_t off, uint32_t& v);
    void write32(uint32_t off, uint32_t v);
    void legacy_kick();
    void update_irq();

    // Pusher/puller internals (nv2a.cpp).
    struct Dma { uint32_t base = 0, limit = 0; bool ok = false; };
    Dma dma_object(uint32_t inst) const;
    uint32_t* dma_word(const Dma& d, uint32_t offset);
    bool ramht_lookup(uint32_t handle, uint32_t& instance, uint32_t& engine, uint32_t* chid = nullptr) const;
    bool puller_stalled() const;
    bool pull(uint32_t subch, uint32_t method, uint32_t param, bool non_inc);  // false: stall, retry the word
    bool pgraph_method(uint32_t subch, uint32_t method, uint32_t param, bool non_inc);
    void pusher_error(uint32_t code);

    IrqSink* irq_ = nullptr;
    PushbufferSink* pb_ = nullptr;
    MethodSink* ms_ = nullptr;
    RamView ram_;
    uint32_t ram_size_ = 64u << 20;  // PFB_CSTATUS (64 MiB retail)
    uint32_t pmc_en_ = 0, pcrtc_intr_ = 0, pcrtc_en_ = 0, pcrtc_start_ = 0, raster_ = 0;
    uint32_t pfb_[nv2a::kPfbSize / 4] = {};
    uint32_t pfifo_[nv2a::kPfifoSize / 4] = {};
    uint32_t pgraph_[nv2a::kPgraphSize / 4] = {};
    std::unique_ptr<uint8_t[]> ramin_;
    // Puller and PGRAPH state that has no register of its own.
    uint32_t sem_dma_ = 0, sem_offset_ = 0;  // PFIFO old-style semaphore (instance offset in RAMIN, offset)
    uint32_t kelvin_sem_dma_ = 0;            // NV097_SET_CONTEXT_DMA_SEMAPHORE (instance offset)
    bool waiting_nop_ = false, waiting_ctx_ = false, waiting_flip_ = false, running_ = false;
    uint64_t methods_run_ = 0;  // methods pulled in the current pusher run (added to methods_ at its end)
    std::atomic<bool> line_{false};
    std::atomic<uint64_t> kicks_{0}, drained_{0}, vblanks_{0}, words_{0}, methods_{0}, jumps_{0}, calls_{0},
        returns_{0}, errors_{0}, stalls_{0}, sw_{0}, ctxsw_{0}, refs_{0}, sems_{0}, flips_{0};
    AccessLog unknown_;
};

}  // namespace ngb::dev
