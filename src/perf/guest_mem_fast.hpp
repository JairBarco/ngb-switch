// SPDX-License-Identifier: GPL-3.0-or-later
// Fast guest-RAM accessor for hot runtime paths (ADR 0009 B1/B2, ADR 0021 gate G0).
//
// Same address model as ngb::kshim::GuestMemory (src/kshim/guest_mem.hpp, KERNEL_SHIM.md section 4):
//   [kNullGuard, window)          flat guest VA window, guest physical == VA for [0, ram)
//   [0x80000000, 0x80000000+ram)  kernel alias of RAM (folds onto [0, ram))
//   anything else                 a guest fault: reads return 0, writes are dropped, the fault handler is called
// GuestMemory composes bytes one at a time behind two range checks and an out-of-line call per access; that is right
// for the shim's cold paths but costs ~10x on paths that walk guest memory (push-buffer parsing, HLE draw state,
// list walks in the shim). This class is header-only and inlinable:
//   - checked access: one unsigned compare for the flat window (the common case), the alias and faults on a cold,
//     non-inlined path; loads/stores are single unaligned memcpy moves (one ldr/str on AArch64);
//   - window access (`*_window`): no check at all, for code that runs inside a reserved 4 GB guest window
//     (ADR 0009 B2; whether Horizon can reserve one is BENCH-1, unverified). Only valid when the caller proved the
//     address is in the window.
// Bit-identical results to GuestMemory for every address (tests/perf/test_guest_mem_fast.cpp).
// Host byte order must be little-endian (x86 and AArch64 both are; the Switch is).
// Not for MMIO: device ranges go through MmMapIoSpace hooks, never through this class.
#pragma once
#include <cstdint>
#include <cstring>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "guest_mem_fast.hpp assumes a little-endian host"
#endif

#if defined(__GNUC__)
#define NGB_PERF_LIKELY(x) __builtin_expect(!!(x), 1)
#define NGB_PERF_COLD __attribute__((noinline, cold))
#define NGB_PERF_INLINE inline __attribute__((always_inline))
#else
#define NGB_PERF_LIKELY(x) (x)
#define NGB_PERF_COLD
#define NGB_PERF_INLINE inline
#endif

namespace ngb::perf {

class GuestMemFast {
public:
    static constexpr uint32_t kNullGuard = 0x10000;     // == kshim::kNullGuard
    static constexpr uint32_t kKernelAlias = 0x80000000u;  // == kshim::kKernelAlias
    using FaultFn = void (*)(void* user, uint32_t va, uint32_t len, bool write);

    // base: host address of guest VA 0 (kshim::GuestMemory::host_base()); window and ram as GuestMemory reports
    // them (already rounded and clamped there).
    GuestMemFast(uint8_t* base, uint32_t window, uint32_t ram, FaultFn on_fault = nullptr, void* user = nullptr)
        : base_(base), window_(window), ram_(ram), on_fault_(on_fault), user_(user) {
        span_ = window_ > kNullGuard ? window_ - kNullGuard : 0;
    }

    uint8_t* base() const { return base_; }
    uint32_t faults() const { return faults_; }

    // ---- checked access ----
    NGB_PERF_INLINE uint8_t rd8(uint32_t va) { return load<uint8_t>(va); }
    NGB_PERF_INLINE uint16_t rd16(uint32_t va) { return load<uint16_t>(va); }
    NGB_PERF_INLINE uint32_t rd32(uint32_t va) { return load<uint32_t>(va); }
    NGB_PERF_INLINE uint64_t rd64(uint32_t va) { return load<uint64_t>(va); }
    NGB_PERF_INLINE void wr8(uint32_t va, uint8_t v) { store<uint8_t>(va, v); }
    NGB_PERF_INLINE void wr16(uint32_t va, uint16_t v) { store<uint16_t>(va, v); }
    NGB_PERF_INLINE void wr32(uint32_t va, uint32_t v) { store<uint32_t>(va, v); }
    NGB_PERF_INLINE void wr64(uint32_t va, uint64_t v) { store<uint64_t>(va, v); }

    // Host pointer for [va, va+len) or nullptr (fault reported), same contract as GuestMemory::ptr.
    NGB_PERF_INLINE uint8_t* ptr(uint32_t va, uint32_t len) {
        if (NGB_PERF_LIKELY(flat(va, len))) return base_ + va;
        return slow_ptr(va, len, false);
    }

    // ---- unchecked access inside a reserved 4 GB window (ADR 0009 B2) ----
    NGB_PERF_INLINE uint32_t rd32_window(uint32_t va) const {
        uint32_t v;
        std::memcpy(&v, base_ + va, 4);
        return v;
    }
    NGB_PERF_INLINE void wr32_window(uint32_t va, uint32_t v) const { std::memcpy(base_ + va, &v, 4); }

private:
    // One compare: va in [kNullGuard, window - len]. len is a small constant at every call site.
    NGB_PERF_INLINE bool flat(uint32_t va, uint32_t len) const {
        return len <= span_ && uint32_t(va - kNullGuard) <= span_ - len;
    }
    template <class T>
    NGB_PERF_INLINE T load(uint32_t va) {
        T v;
        if (NGB_PERF_LIKELY(flat(va, sizeof(T)))) {
            std::memcpy(&v, base_ + va, sizeof(T));
            return v;
        }
        const uint8_t* p = slow_ptr(va, sizeof(T), false);
        if (!p) return 0;
        std::memcpy(&v, p, sizeof(T));
        return v;
    }
    template <class T>
    NGB_PERF_INLINE void store(uint32_t va, T v) {
        if (NGB_PERF_LIKELY(flat(va, sizeof(T)))) {
            std::memcpy(base_ + va, &v, sizeof(T));
            return;
        }
        if (uint8_t* p = slow_ptr(va, sizeof(T), true)) std::memcpy(p, &v, sizeof(T));
    }
    // Cold path: kernel alias, or a fault. Mirrors GuestMemory::resolve exactly.
    NGB_PERF_COLD uint8_t* slow_ptr(uint32_t va, uint32_t len, bool write) {
        const uint64_t end = uint64_t(va) + len;
        if (va >= kNullGuard && end <= window_) return base_ + va;  // len > span_ edge cases
        if (va >= kKernelAlias && end <= uint64_t(kKernelAlias) + ram_) return base_ + (va - kKernelAlias);
        ++faults_;
        if (on_fault_) on_fault_(user_, va, len, write);
        return nullptr;
    }

    uint8_t* base_;
    uint32_t window_, ram_, span_ = 0;
    FaultFn on_fault_;
    void* user_;
    uint32_t faults_ = 0;
};

}  // namespace ngb::perf
