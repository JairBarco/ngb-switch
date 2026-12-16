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

namespace {
// Bits of a status register that the access [off, off+size) wrote as 1, as a value aligned to the register at reg
// (width bytes); 0 when the access does not touch it. Works for 8-, 16- and 32-bit accesses at any offset.
uint32_t written_ones(uint32_t reg, unsigned width, uint32_t off, unsigned size, uint64_t value) {
    uint32_t r = 0;
    for (unsigned i = 0; i < size; ++i) {
        const uint32_t b = off + i;
        if (b < reg || b >= reg + width) continue;
        r |= static_cast<uint32_t>((value >> (8 * i)) & 0xFF) << (8 * (b - reg));
    }
    return r;
}
bool overlaps(uint32_t reg, unsigned width, uint32_t off, unsigned size) { return off < reg + width && reg < off + size; }
}  // namespace

bool Ac97::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* a = static_cast<Ac97*>(user);
    // Status registers: write 1 to clear the W1C bits, the other bits are read-only (any access width).
    uint32_t sr_old[4] = {}, glob_old = 0;
    for (unsigned i = 0; i < 4; ++i) sr_old[i] = static_cast<uint32_t>(a->regs_.peek(kChannels[i] + 6, 2));
    glob_old = static_cast<uint32_t>(a->regs_.peek(kGlobSta, 4));
    if (!StubDevice::mmio_write(&a->regs_, off, size, value)) return false;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t sr = kChannels[i] + 6;
        if (!overlaps(sr, 2, off, size)) continue;
        a->regs_.poke(sr, 2, sr_old[i] & ~(written_ones(sr, 2, off, size, value) & kSrW1c));
    }
    if (overlaps(kGlobSta, 4, off, size))
        a->regs_.poke(kGlobSta, 4, glob_old & ~(written_ones(kGlobSta, 4, off, size, value) & kGlobStaW1c));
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
