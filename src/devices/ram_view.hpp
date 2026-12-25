// SPDX-License-Identifier: GPL-3.0-or-later
// Guest physical RAM as a device sees it (DMA). Shared by every device that reads or writes guest memory (NV2A, APU, USB), so
// none of them needs another device's header for it (ADR 0048 step 2, audit R08). Header only.
#pragma once
#include <cstdint>

namespace ngb::dev {

// Guest physical RAM as the device sees it (DMA). map() returns a host pointer to [phys, phys + len) or nullptr.
// Called from MMIO callbacks: no blocking, no allocation.
struct RamView {
    void* user = nullptr;
    uint8_t* (*map)(void* user, uint32_t phys, uint32_t len) = nullptr;
    explicit operator bool() const { return map != nullptr; }
};

}  // namespace ngb::dev
