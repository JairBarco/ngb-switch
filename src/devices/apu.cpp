// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu.hpp"

namespace ngb::dev {

void Apu::reset() {
    regs_.reset();
    notifier_writes_ = pio_free_reads_ = gp_commands_ = 0;
    update_irq();
}

void Apu::store(uint32_t off, uint32_t v) { regs_.poke(off, 4, v); }

void Apu::update_irq() {
    if (irq_) irq_->set_level(IrqSource::Apu, (reg(kIsts) & reg(kIen)) != 0);
}

unsigned Apu::frame() {
    if ((reg(kGpRst) & kRstRunning) != kRstRunning || !ram_) return 0;
    const uint32_t table = reg(kGpSAddr), max = reg(kGpSMaxSge);
    const uint32_t page = kGpMailbox / 4096;
    if (!table || page > max) return 0;
    const uint8_t* e = ram_.map(ram_.user, table + 8 * page, 4);
    if (!e) return 0;
    const uint32_t pa = uint32_t(e[0]) | uint32_t(e[1]) << 8 | uint32_t(e[2]) << 16 | uint32_t(e[3]) << 24;
    uint8_t* w = ram_.map(ram_.user, (pa & ~0xFFFu) + kGpMailbox % 4096, 4);
    if (!w || !(w[0] | w[1] | w[2] | w[3])) return 0;
    w[0] = w[1] = w[2] = w[3] = 0;
    ++gp_commands_;
    return 1;
}

void Apu::raise(uint32_t bits) {
    store(kIsts, reg(kIsts) | bits);
    update_irq();
}

bool Apu::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* a = static_cast<Apu*>(user);
    if (size == 4 && off == kVpPioFree) {
        ++a->pio_free_reads_;
        a->store(off, kPioFreeValue);
    } else if (size == 4 && off == kXgsCnt && a->clock_.now_ns) {
        const int64_t ns = a->clock_.now_ns(a->clock_.user);
        const uint64_t samples = ns > 0 ? static_cast<uint64_t>(ns) / 1000u * kSampleRate / 1000000u : 0;
        a->store(off, static_cast<uint32_t>(samples / kSamplesPerFrame * kSamplesPerFrame));
    }
    return StubDevice::mmio_read(&a->regs_, off, size, value);
}

bool Apu::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* a = static_cast<Apu*>(user);
    if (size == 4 && off == kIsts) {
        // Write 1 to clear; the access is still logged and counted through the storage below.
        const uint32_t left = a->reg(kIsts) & ~static_cast<uint32_t>(value);
        if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
        a->store(kIsts, left);
        a->update_irq();
        return true;
    }
    if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
    if (size == 4 && off == kIen) a->update_irq();
    if (size == 4 && off == kFeMemData && a->ram_) {
        if (uint8_t* p = a->ram_.map(a->ram_.user, a->reg(kFeMemAddr), 4)) {
            const uint32_t v = static_cast<uint32_t>(value);
            p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
            ++a->notifier_writes_;
        }
    }
    return true;
}

}  // namespace ngb::dev
