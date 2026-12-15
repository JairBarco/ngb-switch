// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv2a.hpp"

#include <initializer_list>

namespace ngb::dev {

using namespace nv2a;

void Nv2a::reset() {
    // Every modelled register resets to 0 except PMC_BOOT_0 (constant). xemu starts from zeroed state too; the
    // real power-on values are unverified.
    for (auto* r : {&pmc_en_, &pfifo_intr_, &pfifo_en_, &pgraph_intr_, &pgraph_en_, &pcrtc_intr_, &pcrtc_en_, &put_, &get_})
        r->store(0, std::memory_order_relaxed);
    update_irq();
}

uint32_t Nv2a::pmc_pending() const {
    // A block's PMC bit is set while it has an interrupt that is both pending and enabled (xemu nv2a_update_irq, (1)).
    uint32_t p = 0;
    if (pfifo_intr_.load() & pfifo_en_.load()) p |= PMC_INTR_PFIFO;
    if (pgraph_intr_.load() & pgraph_en_.load()) p |= PMC_INTR_PGRAPH;
    if (pcrtc_intr_.load() & pcrtc_en_.load()) p |= PMC_INTR_PCRTC;
    return p;
}

void Nv2a::update_irq() {
    // Line asserted while some block is pending and PMC_INTR_EN_0 is non-zero (xemu: logical AND of the two words,
    // (1); envytools describes bit 0 as the hardware enable and bit 1 as software, which this model does not split).
    const bool level = pmc_pending() != 0 && pmc_en_.load() != 0;
    const bool old = line_.exchange(level, std::memory_order_acq_rel);
    if (irq_ && old != level) irq_->set_level(IrqSource::Nv2a, level);
}

void Nv2a::set_irq_sink(IrqSink* s) {
    irq_ = s;
    update_irq();
    if (irq_) irq_->set_level(IrqSource::Nv2a, line_.load());  // a new sink learns the current level
}

void Nv2a::raise_vblank() {
    vblanks_.fetch_add(1, std::memory_order_relaxed);
    pcrtc_intr_.fetch_or(PCRTC_INTR_VBLANK);
    update_irq();
}

void Nv2a::raise_pfifo(uint32_t bits) {
    pfifo_intr_.fetch_or(bits);
    update_irq();
}

void Nv2a::raise_pgraph(uint32_t bits) {
    pgraph_intr_.fetch_or(bits);
    update_irq();
}

void Nv2a::kick() {
    kicks_.fetch_add(1, std::memory_order_relaxed);
    const uint32_t g = get_.load(), p = put_.load();
    if (pb_) {
        get_.store(pb_->kick(g, p));
        return;
    }
    // No consumer attached: drain, so a guest that waits for get == put keeps running (RENDERER.md section 18.3).
    if (p >= g) drained_.fetch_add(p - g, std::memory_order_relaxed);
    get_.store(p);
}

bool Nv2a::read32(uint32_t off, uint32_t& v) {
    switch (off) {
    case PMC_BOOT_0: v = kBoot0; return true;
    case PMC_INTR_0: v = pmc_pending(); return true;
    case PMC_INTR_EN_0: v = pmc_en_.load(); return true;
    case PFIFO_INTR_0: v = pfifo_intr_.load(); return true;
    case PFIFO_INTR_EN_0: v = pfifo_en_.load(); return true;
    case PFIFO_CACHE1_DMA_PUT: case USER_DMA_PUT: v = put_.load(); return true;
    case PFIFO_CACHE1_DMA_GET: case USER_DMA_GET: v = get_.load(); return true;
    case PGRAPH_INTR: v = pgraph_intr_.load(); return true;
    case PGRAPH_INTR_EN: v = pgraph_en_.load(); return true;
    case PCRTC_INTR_0: v = pcrtc_intr_.load(); return true;
    case PCRTC_INTR_EN_0: v = pcrtc_en_.load(); return true;
    default: v = 0; return false;  // unmodelled: reads as 0, logged by the caller
    }
}

void Nv2a::write32(uint32_t off, uint32_t v) {
    switch (off) {
    case PMC_INTR_0: break;  // block bits are derived from the blocks; clear them there (W1C in each block)
    case PMC_INTR_EN_0: pmc_en_.store(v); break;
    // Interrupt status registers are write-1-to-clear (xemu pfifo.c/pgraph/pcrtc: pending &= ~val, (1)).
    case PFIFO_INTR_0: pfifo_intr_.fetch_and(~v); break;
    case PFIFO_INTR_EN_0: pfifo_en_.store(v); break;
    case PGRAPH_INTR: pgraph_intr_.fetch_and(~v); break;
    case PGRAPH_INTR_EN: pgraph_en_.store(v); break;
    case PCRTC_INTR_0: pcrtc_intr_.fetch_and(~v); break;
    case PCRTC_INTR_EN_0: pcrtc_en_.store(v); break;
    // Pushbuffer pointers, through the channel-0 USER area or CACHE1 (same storage, xemu user.c, (1)). Only a put
    // write kicks the pusher here: a get write sets up the ring position (xemu kicks on both; with get == put its
    // pusher has nothing to do, and with get != put we wait for the next put rather than guess a wrap).
    case PFIFO_CACHE1_DMA_PUT: case USER_DMA_PUT: put_.store(v); kick(); return;
    case PFIFO_CACHE1_DMA_GET: case USER_DMA_GET: get_.store(v); return;
    default:
        unknown_.record(off, 4, true, v);
        return;
    }
    update_irq();
}

bool Nv2a::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* d = static_cast<Nv2a*>(user);
    // Registers are 32 bits wide. 4- and 8-byte aligned accesses are served (8 = two registers, low first, as a
    // pair or 64-bit access would split). 1- and 2-byte naturally aligned accesses address part of one register
    // (the title's driver does byte accesses in the PRAMDAC/VGA ranges, seen on the host boot harness, ADR 0023):
    // reads extract the bytes, writes read-modify-write. Unaligned accesses are rejected so they fault loudly.
    if (off & (size - 1)) return false;
    if (size == 1 || size == 2) {
        uint32_t v = 0;
        if (!d->read32(off & ~3u, v)) d->unknown_.record(off & ~3u, 4, false, 0);
        value = (v >> (8 * (off & 3))) & (size == 1 ? 0xFFu : 0xFFFFu);
        return true;
    }
    if (size != 4 && size != 8) return false;
    uint64_t out = 0;
    for (unsigned i = 0; i < size / 4; ++i) {
        uint32_t v = 0;
        if (!d->read32(off + 4 * i, v)) d->unknown_.record(off + 4 * i, 4, false, 0);
        out |= uint64_t(v) << (32 * i);
    }
    value = out;
    return true;
}

bool Nv2a::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* d = static_cast<Nv2a*>(user);
    if (off & (size - 1)) return false;
    if (size == 1 || size == 2) {  // part of one register: read-modify-write (see mmio_read)
        const uint32_t reg = off & ~3u;
        uint32_t v = 0;
        // Write-1-to-clear status registers: the bytes outside the access are not written on the bus (PCI byte
        // enables), so they merge as 0; merging the read value would write its pending 1s back and clear them.
        const bool w1c = reg == PMC_INTR_0 || reg == PFIFO_INTR_0 || reg == PGRAPH_INTR || reg == PCRTC_INTR_0;
        if (!w1c) d->read32(reg, v);
        const unsigned sh = 8 * (off & 3);
        const uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
        d->write32(reg, (v & ~mask) | ((uint32_t(value) << sh) & mask));
        return true;
    }
    if (size != 4 && size != 8) return false;
    for (unsigned i = 0; i < size / 4; ++i) d->write32(off + 4 * i, uint32_t(value >> (32 * i)));
    return true;
}

Nv2aStats Nv2a::stats() const {
    Nv2aStats s;
    s.kicks = kicks_.load(std::memory_order_relaxed);
    s.bytes_drained = drained_.load(std::memory_order_relaxed);
    s.vblanks = vblanks_.load(std::memory_order_relaxed);
    s.unmodelled = unknown_.total();
    return s;
}

}  // namespace ngb::dev
