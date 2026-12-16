// SPDX-License-Identifier: GPL-3.0-or-later
// Logging register stub for devices that are not modelled yet (MCPX APU, AC97 ACI). Every access is recorded in an
// AccessLog ring and counted; the window behaves as plain storage (a read returns the last value written there,
// 0 after reset), so a guest that writes a register and reads it back sees its own value. No interrupt sources:
// the line is wired (IrqSource) but never asserted until a real model exists (RENDERER.md section 18.2).
//
// The audio path of this port is the HLE mixer (src/platform/audio_mixer.*, PLATFORM_CODE.md section 3), not a
// register-level APU; these stubs exist so a missed MMIO site in the APU or AC97 range is served, logged with its
// offset, and visible in diagnostics instead of crashing or touching unrelated memory.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>

#include "access_log.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"

namespace ngb::dev {

class StubDevice {
public:
    // size is the window size in bytes (a multiple of 8). Storage is allocated here, never on the access path.
    StubDevice(IrqSource src, uint32_t size);
    StubDevice(const StubDevice&) = delete;
    StubDevice& operator=(const StubDevice&) = delete;

    void reset();
    mem::MmioOps ops() { return mem::MmioOps{this, &StubDevice::mmio_read, &StubDevice::mmio_write}; }

    IrqSource source() const { return src_; }
    uint32_t size() const { return size_; }
    const AccessLog& log() const { return log_; }
    uint64_t reads() const { return reads_.load(std::memory_order_relaxed); }
    uint64_t writes() const { return writes_.load(std::memory_order_relaxed); }
    uint64_t peek(uint32_t off, unsigned size) const;  // current storage contents (no log, no count)
    void poke(uint32_t off, unsigned size, uint64_t v);  // device-side store (no log, no count)

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    IrqSource src_;
    uint32_t size_;
    std::unique_ptr<uint8_t[]> mem_;
    AccessLog log_;
    std::atomic<uint64_t> reads_{0}, writes_{0};
};

}  // namespace ngb::dev
