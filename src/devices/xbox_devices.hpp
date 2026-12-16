// SPDX-License-Identifier: GPL-3.0-or-later
// The Xbox MMIO devices of this port and their physical windows, wired onto the ADR 0018 device bus and into the
// kernel shim's device table (MmMapIoSpace). Design: docs/architecture/RENDERER.md section 18.
//
// Windows (guest physical addresses):
//   NV2A  0xFD000000, 16 MiB  ADR 0018 and GUEST_MEMORY_MMIO.md section 1 (base); size: xboxdevwiki "Memory"
//                             (0xFD000000-0xFDFFFFFF) and xemu nv2a.c (BAR0 0x1000000); the kshim test already
//                             registers the same range (tests/kshim/test_mm.cpp).
//   APU   0xFE800000, 512 KiB xboxdevwiki "Memory" (0xFE800000-0xFE87FFFF), (1). Minimal register model: apu.hpp.
//   AC97  0xFEC00000, 4 KiB   xboxdevwiki "Memory", "ACI (AC97) Registers" (0xFEC00000-0xFEC00FFF), (1).
// https://xboxdevwiki.net/Memory, read 2026-12-15. Retail map; debug kits have more RAM but the same device map.
//
// Setup order (MmioBus contract): construct, attach() and register_with() before any guest code runs or the
// fault handler is installed.
#pragma once
#include <cstdint>

#include "irq.hpp"
#include "mmio_bus.hpp"
#include "nv2a.hpp"
#include "ac97.hpp"
#include "apu.hpp"
#include "stub_device.hpp"

namespace ngb::dev {

struct DeviceWindow {
    const char* name;
    uint32_t base, size;
    IrqSource irq;
};

constexpr uint32_t kNv2aBase = 0xFD000000u;
constexpr uint32_t kApuBase = 0xFE800000u, kApuSize = 0x80000;
constexpr uint32_t kAc97Base = 0xFEC00000u, kAc97Size = 0x1000;

constexpr DeviceWindow kWindows[] = {
    {"NV2A", kNv2aBase, Nv2a::kWindowSize, IrqSource::Nv2a},
    {"APU", kApuBase, kApuSize, IrqSource::Apu},
    {"AC97", kAc97Base, kAc97Size, IrqSource::Ac97},
};

class XboxDevices {
public:
    Nv2a nv2a;
    Apu apu;  // minimal register model (apu.hpp)
    Ac97 ac97;  // minimal register model (ac97.hpp)

    // Adds the three windows to the bus. False (and nothing further added) if any add fails: overlap with a device
    // already on the bus, or a full table.
    bool attach(mem::MmioBus& bus);

    // Registers the same windows with the kernel shim so MmMapIoSpace accepts them. Mm is
    // ngb::kshim::MemoryManager (a template so the device library does not link the shim).
    template <class Mm>
    void register_with(Mm& mm) const {
        for (const DeviceWindow& w : kWindows) mm.register_device(w.base, w.size, w.name);
    }

    // Interrupt routing: every device line goes to one sink (SchedAdapter::irq_sink() in the runtime, IrqLatch in
    // the device tests).
    void set_irq_sink(IrqSink* sink) {
        nv2a.set_irq_sink(sink);
        apu.set_irq_sink(sink);
    }

    void reset();
};

}  // namespace ngb::dev
