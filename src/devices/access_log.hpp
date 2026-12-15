// SPDX-License-Identifier: GPL-3.0-or-later
// Fixed ring of device register accesses, written from MMIO callbacks (fault handler context: no allocation, no
// locks). The APU and AC97 stubs log every access; the NV2A model logs accesses to registers it does not model.
// The log is how we learn which registers a title really touches before modelling them.
#pragma once
#include <atomic>
#include <cstdint>

namespace ngb::dev {

struct AccessRecord {
    uint32_t off;    // byte offset inside the device window
    uint8_t size;    // 1, 2, 4 or 8
    uint8_t write;   // 1 for stores
    uint64_t value;  // value read or written
};

class AccessLog {
public:
    static constexpr unsigned kEntries = 64;

    void record(uint32_t off, unsigned size, bool write, uint64_t value) {
        const uint64_t n = total_.fetch_add(1, std::memory_order_acq_rel);
        ring_[n % kEntries] = AccessRecord{off, uint8_t(size), uint8_t(write ? 1 : 0), value};
    }
    uint64_t total() const { return total_.load(std::memory_order_acquire); }
    // Copies up to n most recent records, newest first. For diagnostics after the fact (entries written
    // concurrently may be torn), as FaultLog::snapshot.
    unsigned snapshot(AccessRecord* out, unsigned n) const {
        const uint64_t t = total();
        const uint64_t have = t < kEntries ? t : kEntries;
        unsigned k = 0;
        for (; k < n && k < have; ++k) out[k] = ring_[(t - 1 - k) % kEntries];
        return k;
    }

private:
    AccessRecord ring_[kEntries] = {};
    std::atomic<uint64_t> total_{0};
};

}  // namespace ngb::dev
