// SPDX-License-Identifier: GPL-3.0-or-later
// MCPX ACI (AC'97 controller) register model, minimal: the global status reports the primary codec ready and the
// bus-master channels start halted, so the audio library's codec handshake completes. No samples move. Everything
// else is plain storage, as StubDevice. Window: 0xFEC00000, 4 KiB (xbox_devices.hpp).
//
// Status registers (each channel's SR and GLOB_STA) clear their W1C bits on a write of 1, for 8-, 16- and 32-bit
// accesses; their other bits ignore writes.
// A write of RR (reset registers) to a channel's control byte resets that channel and reads back clear, as the ICH
// specifies; the audio library polls for it.
//
// Layout (offsets in the window): 0x000-0x0FF mixer (codec) registers, 0x100 bus-master registers: PCM in at 0x100,
// PCM out at 0x110, mic at 0x120, each with its status register (SR, 16 bits) at +6; global control at 0x12C, global
// status at 0x130 (bit 8 = primary codec ready). The bus-master layout is the Intel 82801AA (ICH) AC'97 controller's
// (Intel "82801AA AC'97 Audio Controller" programmer's reference, NABM registers); xboxdevwiki "AC97" and xemu's
// ACI (hw/xbox/mcpx/aci.c, built on QEMU hw/audio/ac97.c, which reports GLOB_STA | primary-codec-ready) agree, read
// 2026-12-15 for facts only. The 0x100 offset of the bus-master block inside the Xbox window is from xboxdevwiki
// (one source, unverified).
//
// The access callbacks run inside the MMIO fault handler: no allocation, no locks, no logging.
#pragma once
#include <cstdint>

#include "irq.hpp"
#include "mmio_bus.hpp"
#include "stub_device.hpp"

namespace ngb::dev {

class Ac97 {
public:
    static constexpr uint32_t kSize = 0x1000;
    static constexpr uint32_t kPiSr = 0x106, kPoSr = 0x116, kMcSr = 0x126, kGlobCnt = 0x12C, kGlobSta = 0x130;
    static constexpr uint32_t kSrDmaHalted = 0x1, kGlobStaPrimaryReady = 0x100;
    // Write-1-to-clear status bits (ICH NABM): SR bits 2-4 (last valid buffer, buffer completion, FIFO error);
    // GLOB_STA bit 15 (resume status) and bit 0 (GPI status change). Every other status bit is read-only.
    static constexpr uint32_t kSrW1c = 0x1C, kGlobStaW1c = 0x8001;
    // Bus-master channels: PCM in, PCM out, mic (ICH layout) and the S/PDIF out channel at 0x170 that the Xbox ACI
    // adds (xboxdevwiki "AC97"; one source, unverified). Each: BDBAR +0, CIV +4, LVI +5, SR +6, PICB +8, PIV +A, CR +B.
    static constexpr uint32_t kChannels[4] = {0x100, 0x110, 0x120, 0x170};
    static constexpr uint32_t kCrOff = 0xB, kCrResetRegs = 0x2;

    Ac97() : regs_(IrqSource::Ac97, kSize) { reset(); }
    Ac97(const Ac97&) = delete;
    Ac97& operator=(const Ac97&) = delete;

    void reset();
    mem::MmioOps ops() { return mem::MmioOps{this, &Ac97::mmio_read, &Ac97::mmio_write}; }
    const StubDevice& regs() const { return regs_; }
    uint64_t reads() const { return regs_.reads(); }
    uint64_t writes() const { return regs_.writes(); }
    uint64_t peek(uint32_t off, unsigned size) const { return regs_.peek(off, size); }
    const AccessLog& log() const { return regs_.log(); }
    uint64_t channel_resets() const { return channel_resets_; }
    // Device side: set a status register (an SR or GLOB_STA) as the hardware would raise its bits (tests; a DMA model).
    void set_status(uint32_t off, uint32_t v) { regs_.poke(off, off == kGlobSta ? 4 : 2, v); }

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    StubDevice regs_;
    uint64_t channel_resets_ = 0;
};

}  // namespace ngb::dev
