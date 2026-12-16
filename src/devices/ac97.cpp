// SPDX-License-Identifier: GPL-3.0-or-later
#include "ac97.hpp"

namespace ngb::dev {

void Ac97::reset() {
    regs_.reset();
    for (uint32_t ch : kChannels) regs_.poke(ch + 6, 2, kSrDmaHalted);
    channel_resets_ = 0;
}

bool Ac97::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* a = static_cast<Ac97*>(user);
    // The codec is always present and ready: the bit is forced on every read of the global status (any width that
    // covers bit 8), as QEMU's ac97.c does.
    if (off <= kGlobSta + 1 && off + size > kGlobSta + 1)
        a->regs_.poke(kGlobSta, 4, a->regs_.peek(kGlobSta, 4) | kGlobStaPrimaryReady);
    return StubDevice::mmio_read(&a->regs_, off, size, value);
}

bool Ac97::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* a = static_cast<Ac97*>(user);
    if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
    // Bus-master control (CR, byte at channel + 0x0B): RR (bit 1) resets the channel's registers and clears itself.
    for (uint32_t ch : kChannels) {
        const uint32_t cr = ch + kCrOff;
        if (off > cr || off + size <= cr) continue;
        if (!(a->regs_.peek(cr, 1) & kCrResetRegs)) continue;
        a->regs_.poke(ch, 4, 0);                   // BDBAR
        a->regs_.poke(ch + 4, 2, 0);               // CIV, LVI
        a->regs_.poke(ch + 6, 2, kSrDmaHalted);    // SR
        a->regs_.poke(ch + 8, 2, 0);               // PICB
        a->regs_.poke(ch + 0xA, 1, 0);             // PIV
        a->regs_.poke(cr, 1, 0);                   // CR, RR self-cleared
        ++a->channel_resets_;
    }
    return true;
}

}  // namespace ngb::dev
