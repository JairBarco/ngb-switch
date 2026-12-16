// SPDX-License-Identifier: GPL-3.0-or-later
// MMIO device bus: the single place guest physical MMIO ranges (NV2A at 0xFD000000, APU, ...) are served.
//
// Two callers share it (ADR 0018):
//   1. the explicit slow path the recompiler emits for accesses it classified as MMIO at lift time (ADR 0009 B1);
//   2. the fault path (mmio_fault.hpp), the fallback for MMIO accesses the lifter did not classify.
// Both end in read()/write() here, so device behaviour cannot differ between the two paths.
//
// Not async-signal-safe to *modify*: register every device before guest code runs. read()/write() take no locks
// and allocate nothing (device lookup is a linear scan of a fixed array), so the fault handler may call them; the
// device callbacks themselves must follow the same rule.
#pragma once
#include <atomic>
#include <cstdint>

namespace ngb::mem {

// Device callbacks. off is the byte offset inside the device; size is 1, 2, 4 or 8. A read returns the value
// zero-extended; a write passes the low size bytes in value. Return false to reject the access (it is then reported
// as a bad access, never silently dropped).
struct MmioOps {
    void* user = nullptr;
    bool (*read)(void* user, uint32_t off, unsigned size, uint64_t& value) = nullptr;
    bool (*write)(void* user, uint32_t off, unsigned size, uint64_t value) = nullptr;
};

struct MmioStats {
    uint64_t reads = 0, writes = 0, rejected = 0;
};

class MmioBus {
public:
    static constexpr unsigned kMaxDevices = 16;

    // Ordering: every add() must complete before posix_fault_host::install() (or any concurrent find()/read()/
    // write()). add() is not synchronised with them; calling it while the fault handler can run is a data race.
    // Adds [base, base+size). Fails on size 0, wrap past 4 GB, overlap with a registered device, a full table, or
    // missing callbacks. name must outlive the bus (a string literal).
    bool add(const char* name, uint32_t base, uint32_t size, const MmioOps& ops);

    // Index of the device holding [addr, addr+len), or -1 (also when the range straddles two devices).
    int find(uint32_t addr, uint32_t len) const;
    bool contains(uint32_t addr) const { return find(addr, 1) >= 0; }

    // Access by guest physical address. size 1/2/4/8 (the fault handler splits a 16-byte Q access into two 8-byte
    // accesses, low half first). Unaligned accesses are passed to the device as they are (the device decides).
    bool read(uint32_t addr, unsigned size, uint64_t& value);
    bool write(uint32_t addr, unsigned size, uint64_t value);

    unsigned devices() const { return count_; }
    const char* name(unsigned i) const { return i < count_ ? dev_[i].name : ""; }
    uint32_t base(unsigned i) const { return i < count_ ? dev_[i].base : 0; }
    uint32_t size(unsigned i) const { return i < count_ ? dev_[i].size : 0; }
    MmioStats stats(unsigned i) const;
    uint64_t unmapped() const { return unmapped_.load(std::memory_order_relaxed); }

private:
    struct Dev {
        const char* name;
        uint32_t base, size;
        MmioOps ops;
        std::atomic<uint64_t> reads{0}, writes{0}, rejected{0};
    };
    Dev dev_[kMaxDevices];
    unsigned count_ = 0;
    std::atomic<uint64_t> unmapped_{0};
};

}  // namespace ngb::mem
