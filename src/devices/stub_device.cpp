// SPDX-License-Identifier: GPL-3.0-or-later
#include "stub_device.hpp"

#include <cstring>

namespace ngb::dev {

StubDevice::StubDevice(IrqSource src, uint32_t size) : src_(src), size_(size), mem_(new uint8_t[size]()) {}

void StubDevice::reset() { std::memset(mem_.get(), 0, size_); }

uint64_t StubDevice::peek(uint32_t off, unsigned size) const {
    uint64_t v = 0;
    if (size <= 8 && uint64_t(off) + size <= size_) std::memcpy(&v, mem_.get() + off, size);
    return v;
}

void StubDevice::poke(uint32_t off, unsigned size, uint64_t v) {
    if (size <= 8 && uint64_t(off) + size <= size_) std::memcpy(mem_.get() + off, &v, size);
}

bool StubDevice::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* d = static_cast<StubDevice*>(user);
    if (uint64_t(off) + size > d->size_) return false;  // the bus already checks; keep the device self-contained
    uint64_t v = 0;
    std::memcpy(&v, d->mem_.get() + off, size);  // little-endian host, as the guest
    d->log_.record(off, size, false, v);
    d->reads_.fetch_add(1, std::memory_order_relaxed);
    value = v;
    return true;
}

bool StubDevice::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* d = static_cast<StubDevice*>(user);
    if (uint64_t(off) + size > d->size_) return false;
    std::memcpy(d->mem_.get() + off, &value, size);
    d->log_.record(off, size, true, value);
    d->writes_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace ngb::dev
