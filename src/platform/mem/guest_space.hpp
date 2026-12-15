// SPDX-License-Identifier: GPL-3.0-or-later
// The reserved 4 GiB guest address space (ADR 0009 B2, ADR 0018, ADR 0023). Lifted code addresses guest memory as
// host = base + (uint32_t)va for any 32-bit va, so the whole 4 GiB behind base must be reserved: otherwise a stray
// or MMIO access lands in unrelated host memory. Layout:
//   [0, 64 KiB)                      unmapped NULL guard (kshim kNullGuard)
//   [64 KiB, window)                 RAM window, read-write (kshim::GuestMemory uses it as its backing)
//   [0x80000000, 0x80000000 + ram)   kernel alias of the same physical pages (a second mapping, not a copy)
//   [0x80010000, +64 KiB)            separate read-write pages: the kernel's own PE image range (kshim kKernelImage)
//   everything else                  reserved, no access: an access faults, and the ADR 0018 handler serves it from
//                                    the MMIO bus (NV2A at 0xFD000000, APU, ...) or lets the crash path run.
// POSIX (macOS, Linux): one anonymous shared-memory object mapped twice inside a PROT_NONE reservation.
// Horizon: not implemented yet (supported() is false); the boot path falls back to kshim's owned window.
#pragma once
#include <cstdint>

namespace ngb::mem {

class GuestSpace {
public:
    static constexpr uint64_t kSpan = 0x100000000ull;
    static constexpr uint32_t kAlias = 0x80000000u;
    static constexpr uint32_t kNullGuard = 0x10000u;
    static constexpr uint32_t kKernelImage = 0x80010000u, kKernelImageSize = 0x10000u;

    static bool supported();

    GuestSpace() = default;
    ~GuestSpace();
    GuestSpace(const GuestSpace&) = delete;
    GuestSpace& operator=(const GuestSpace&) = delete;

    // Reserves the span and maps the RAM window and its alias. window and ram are rounded up to the host page;
    // ram <= window. Returns false (and leaves nothing mapped) on failure; error() says why.
    bool reserve(uint32_t window, uint32_t ram);
    void release();

    uint8_t* base() const { return base_; }
    uint32_t window() const { return window_; }
    uint32_t ram() const { return ram_; }
    const char* error() const { return err_; }

private:
    uint8_t* base_ = nullptr;
    uint32_t window_ = 0, ram_ = 0;
    int fd_ = -1;
    const char* err_ = "";
};

}  // namespace ngb::mem
