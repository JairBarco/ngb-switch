// SPDX-License-Identifier: GPL-3.0-or-later
// MMIO fault path (ADR 0018): emulate one faulting AArch64 load/store against the device bus and resume.
//
// Platform-neutral core. A platform entry point (POSIX signal handler on the host, the libnx exception handler on
// Horizon) copies the CPU state into a FaultContext, calls handle_mmio_fault(), and on Handled copies the context
// back and resumes; on any other result it lets the crash path run. The core allocates nothing, takes no locks
// and calls only MmioBus, so it is safe in a signal or exception context.
//
// Guest addressing: recompiled code addresses guest memory as host = window.host_base + guest (ADR 0009 B2, a
// reserved 4 GB window). The MMIO pages of that window are left unmapped, so any access to them faults; the guest
// address is the effective address minus host_base.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "a64_ldst.hpp"
#include "mmio_bus.hpp"

namespace ngb::mem {

// AArch64 user register state, as the platform entry point sees it.
struct FaultContext {
    uint64_t x[31] = {};  // x0..x30
    uint64_t sp = 0;
    uint64_t pc = 0;
    struct V { uint64_t lo, hi; } v[32] = {};  // SIMD&FP registers, little-endian halves
};

struct GuestWindow {
    uint64_t host_base = 0;
    uint64_t size = 0x100000000ull;  // bytes of guest address space behind host_base
};

enum class FaultResult : uint8_t {
    Handled,        // access performed, registers and pc updated
    Undecodable,    // not a supported load/store (exclusive, atomic, unallocated, ...)
    OutsideWindow,  // effective address is not inside the guest window: a host bug, not guest MMIO
    AddressMismatch,// the platform's fault address is not inside the decoded access (decoder or context bug)
    NotMmio,        // inside the window but no device covers the access (a guest fault)
    DeviceRejected, // the device refused the access (width or offset it does not support)
};
const char* to_string(FaultResult r);

// Fixed ring of the last faults, written from the handler without allocation; read by diagnostics and by the
// lifter feedback loop (each entry is a site the lifter failed to classify as MMIO; ADR 0018).
struct FaultRecord {
    uint64_t pc;
    uint32_t guest_addr;
    uint32_t insn;
    uint8_t size;   // total bytes
    uint8_t write;  // 1 for stores
    FaultResult result;
};

// One faulting instruction and how often it faulted (FaultLog::sites). The lifter feedback loop maps pc to the lifted
// function that holds it and classifies that function's accesses after the lift (ADR 0021 PERF-11).
struct FaultSite {
    uint64_t pc;
    uint64_t count;
    uint32_t guest_addr;  // the most recent guest address at this pc
    uint8_t write;
};

class FaultLog {
public:
    static constexpr unsigned kEntries = 64;
    static constexpr unsigned kSites = 1024;  // distinct pcs kept; further ones are counted in sites_dropped()
    void record(const FaultRecord& r);
    uint64_t total() const { return total_.load(std::memory_order_acquire); }
    // Copies up to n most recent records, newest first. Returns the number copied. Not for use while faults are
    // being recorded concurrently (entries may be torn); diagnostics call it after the fact.
    unsigned snapshot(FaultRecord* out, unsigned n) const;
    // Copies up to n distinct faulting pcs with their counts (table order). Same concurrency rule as snapshot().
    unsigned sites(FaultSite* out, unsigned n) const;
    uint64_t sites_dropped() const { return sites_dropped_.load(std::memory_order_relaxed); }

private:
    FaultRecord ring_[kEntries] = {};
    std::atomic<uint64_t> total_{0};
    // Open-addressed pc table, lock-free (a slot is claimed by compare-exchange of its pc from 0), so the handler
    // can update it without allocating.
    std::atomic<uint64_t> site_pc_[kSites] = {};
    std::atomic<uint64_t> site_n_[kSites] = {};
    uint32_t site_addr_[kSites] = {};
    uint8_t site_w_[kSites] = {};
    std::atomic<uint64_t> sites_dropped_{0};
};

// fault_addr: the address the platform reported (FAR / si_addr), or 0 when unknown. log may be null.
FaultResult handle_mmio_fault(MmioBus& bus, const GuestWindow& window, FaultContext& ctx, uint32_t insn,
                              uint64_t fault_addr, FaultLog* log = nullptr);

// True on a thread that is inside handle_mmio_fault() (device code then runs in signal-handler context: no locks that
// are not async-signal-safe, no condition-variable notify). Per thread. Header-only, so a build that links a device
// model without this file's object still links.
namespace detail {
inline thread_local bool t_in_fault = false;
inline thread_local bool t_not_guest = false;
}
inline bool in_mmio_fault() { return detail::t_in_fault; }

// A host thread that never runs guest code (the NV2A pusher, ADR 0033 section 8) marks itself, and the platform fault
// handlers then do not decode a fault taken on it: it is a host bug, not MMIO, so the handler chains to the previous
// handler and the process dies with the original signal. Per thread, header-only.
inline void mark_thread_not_guest() { detail::t_not_guest = true; }
inline bool thread_not_guest() { return detail::t_not_guest; }

// Effective address of a decoded access before any writeback (post-index uses the unmodified base).
uint64_t effective_address(const LdSt& d, const FaultContext& ctx);

// Pool of exception slots: one per concurrently handled fault. Each slot holds the FaultContext the handler works
// on and an aligned stack for platforms whose exception entry has a single shared stack (libnx: one exception
// stack per process, PLATFORM_LAYER.md section 6). acquire()/release() are lock-free and allocation-free, so the
// handler may call them; all memory is allocated by the constructor.
class ExceptionSlotPool {
public:
    static constexpr unsigned kMaxSlots = 64;
    struct Slot {
        FaultContext ctx;
        uint8_t* stack;        // stack_bytes, 16-byte aligned; stack top is stack + stack_bytes
        unsigned index;
    };

    ExceptionSlotPool(unsigned slots, size_t stack_bytes);
    ~ExceptionSlotPool();
    ExceptionSlotPool(const ExceptionSlotPool&) = delete;
    ExceptionSlotPool& operator=(const ExceptionSlotPool&) = delete;

    Slot* acquire();          // nullptr when every slot is in use (counted in exhausted())
    void release(Slot* s);    // s from acquire() of this pool

    unsigned slots() const { return n_; }
    size_t stack_bytes() const { return stack_bytes_; }
    unsigned in_use() const;
    unsigned peak() const { return peak_.load(std::memory_order_relaxed); }
    uint64_t exhausted() const { return exhausted_.load(std::memory_order_relaxed); }
    uint64_t bad_releases() const { return bad_release_.load(std::memory_order_relaxed); }

private:
    unsigned n_;
    size_t stack_bytes_;
    Slot* slot_;
    uint8_t* stacks_;
    std::atomic<uint64_t> free_;  // bit i set = slot i free
    std::atomic<unsigned> peak_{0};
    std::atomic<uint64_t> exhausted_{0}, bad_release_{0};
};

}  // namespace ngb::mem
