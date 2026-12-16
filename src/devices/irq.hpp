// SPDX-License-Identifier: GPL-3.0-or-later
// Device interrupt lines: the seam between the device models (src/devices) and the guest interrupt path.
//
// The guest interrupt path is real (KSHIM_SCHED_GLUE.md section 5a): the production sink is
// ngb::glue::SchedAdapter::irq_sink(), which maps each IrqSource to its Xbox bus interrupt level, records the level,
// and calls the guest ISR connected with KeConnectInterrupt at the next scheduler service point; that ISR acknowledges
// the device through MMIO and may queue its KDPC. IrqLatch (below) stays as the sink the device tests inspect.
//
// Lines are level-triggered: a device reports its line every time its state changes, asserted or not, and an
// interrupt stays pending as long as the device holds the line. set_level() is called from the MMIO fault handler
// (a store that changes an enable bit) and from device sources such as the scheduler's vblank timer, all on the
// thread running guest code, so implementations must be lock-free and allocation-free.
#pragma once
#include <atomic>
#include <cstdint>

namespace ngb::dev {

// Logical sources, not x86 vectors: the bus level / vector mapping (HalGetInterruptVector) lives in the kernel shim
// and src/glue, and is not needed by the device models.
enum class IrqSource : uint8_t { Nv2a = 0, Apu = 1, Ac97 = 2, Usb0 = 3, Usb1 = 4, Count = 5 };

class IrqSink {
public:
    virtual ~IrqSink() = default;
    virtual void set_level(IrqSource src, bool asserted) = 0;
};

// Lock-free latch of the line levels plus counters: the sink the device tests inspect.
class IrqLatch final : public IrqSink {
public:
    void set_level(IrqSource src, bool asserted) override {
        const uint32_t bit = 1u << unsigned(src);
        const uint32_t old = asserted ? lines_.fetch_or(bit, std::memory_order_acq_rel)
                                      : lines_.fetch_and(~bit, std::memory_order_acq_rel);
        if (asserted && !(old & bit)) rising_[unsigned(src)].fetch_add(1, std::memory_order_relaxed);
    }
    bool asserted(IrqSource src) const { return lines_.load(std::memory_order_acquire) & (1u << unsigned(src)); }
    uint32_t lines() const { return lines_.load(std::memory_order_acquire); }
    // Number of low-to-high transitions seen on a line.
    uint64_t rising_edges(IrqSource src) const { return rising_[unsigned(src)].load(std::memory_order_relaxed); }

private:
    std::atomic<uint32_t> lines_{0};
    std::atomic<uint64_t> rising_[unsigned(IrqSource::Count)] = {};
};

}  // namespace ngb::dev
