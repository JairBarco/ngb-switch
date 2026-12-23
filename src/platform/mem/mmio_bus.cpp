// SPDX-License-Identifier: GPL-3.0-or-later
#include "mmio_bus.hpp"

#include "../prof_hooks.hpp"   // profiler zone + event-trace span "mmio" (RC12: MMIO spins show as their own zone)

namespace ngb::mem {

bool MmioBus::add(const char* name, uint32_t base, uint32_t size, const MmioOps& ops) {
    if (count_ >= kMaxDevices || size == 0 || !ops.read || !ops.write || !name) return false;
    if (uint64_t(base) + size > 0x100000000ull) return false;
    for (unsigned i = 0; i < count_; ++i) {
        const uint64_t b = dev_[i].base, e = b + dev_[i].size;
        if (base < e && uint64_t(base) + size > b) return false;
    }
    Dev& d = dev_[count_];
    d.name = name;
    d.base = base;
    d.size = size;
    d.ops = ops;
    ++count_;
    return true;
}

int MmioBus::find(uint32_t addr, uint32_t len) const {
    if (len == 0) return -1;
    for (unsigned i = 0; i < count_; ++i) {
        const Dev& d = dev_[i];
        if (addr >= d.base && uint64_t(addr) - d.base + len <= d.size) return int(i);
    }
    return -1;
}

bool MmioBus::read(uint32_t addr, unsigned size, uint64_t& value) {
    if (size != 1 && size != 2 && size != 4 && size != 8) return false;
    const int i = find(addr, size);
    if (i < 0) { unmapped_.fetch_add(1, std::memory_order_relaxed); return false; }
    Dev& d = dev_[i];
    uint64_t v = 0;
    ngb::prof::GuestScope zone(ngb::prof::kMmio);
    if (!d.ops.read(d.ops.user, addr - d.base, size, v)) { d.rejected.fetch_add(1, std::memory_order_relaxed); return false; }
    if (size < 8) v &= (uint64_t(1) << (size * 8)) - 1;
    value = v;
    d.reads.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MmioBus::write(uint32_t addr, unsigned size, uint64_t value) {
    if (size != 1 && size != 2 && size != 4 && size != 8) return false;
    const int i = find(addr, size);
    if (i < 0) { unmapped_.fetch_add(1, std::memory_order_relaxed); return false; }
    Dev& d = dev_[i];
    if (size < 8) value &= (uint64_t(1) << (size * 8)) - 1;
    ngb::prof::GuestScope zone(ngb::prof::kMmio);
    if (!d.ops.write(d.ops.user, addr - d.base, size, value)) { d.rejected.fetch_add(1, std::memory_order_relaxed); return false; }
    d.writes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

MmioStats MmioBus::stats(unsigned i) const {
    MmioStats s;
    if (i >= count_) return s;
    s.reads = dev_[i].reads.load(std::memory_order_relaxed);
    s.writes = dev_[i].writes.load(std::memory_order_relaxed);
    s.rejected = dev_[i].rejected.load(std::memory_order_relaxed);
    return s;
}

}  // namespace ngb::mem
