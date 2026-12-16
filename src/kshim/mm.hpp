// SPDX-License-Identifier: GPL-3.0-or-later
// Guest memory manager: a 4 KB page allocator over the GuestMemory window with Xbox/NT semantics
// (64 KB reservation granularity, commit/decommit, contiguous physical allocations seen through the 0x80000000
// alias, per-page protection, MMIO mappings), plus tracking for leak and overflow detection.
// Design and limits: docs/architecture/KERNEL_SHIM.md section 4.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "diag.hpp"
#include "guest_mem.hpp"
#include "status.hpp"

namespace ngb::kshim {

enum class MemKind : uint8_t { Free, Image, KernelData, Virtual, Contiguous, System, Pool, Stack, Gpu };
const char* to_string(MemKind);

struct MemBasicInfo {  // MEMORY_BASIC_INFORMATION (7 ULONGs, 0x1C bytes in guest memory)
    uint32_t base = 0, alloc_base = 0, alloc_protect = 0, region_size = 0, state = 0, protect = 0, type = 0;
};

struct MemStats {  // MM_STATISTICS minus Length
    uint32_t total_pages = 0, available_pages = 0, virtual_committed_bytes = 0, virtual_reserved_bytes = 0,
             cache_pages = 0, pool_pages = 0, stack_pages = 0, image_pages = 0;
};

struct Allocation {
    uint32_t base = 0;       // canonical window offset of the first page
    uint32_t size = 0;       // page-rounded span
    uint32_t requested = 0;  // bytes asked for (slack canary covers [requested, size))
    MemKind kind = MemKind::Free;
    uint32_t protect = 0;    // protection at allocation
    bool persist = false;    // MmPersistContiguousMemory
    std::string what;        // export name that made it (leak reports)
};

class MemoryManager {
public:
    MemoryManager(GuestMemory& mem, Diag& diag);

    // Loader / kernel setup: claim [va, va+size) for the XBE image or kernel data. False if not free.
    bool claim_fixed(uint32_t va, uint32_t size, MemKind kind, uint32_t protect, const char* what);

    // NtAllocateVirtualMemory / NtFreeVirtualMemory / NtQueryVirtualMemory / NtProtectVirtualMemory semantics.
    NTSTATUS allocate_virtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect);
    NTSTATUS free_virtual(uint32_t& base, uint32_t& size, uint32_t free_type);
    NTSTATUS query_virtual(uint32_t va, MemBasicInfo& out) const;
    NTSTATUS protect_virtual(uint32_t& base, uint32_t& size, uint32_t new_protect, uint32_t& old_protect);

    // MmAllocateContiguousMemoryEx: physical range [lowest, highest], alignment (0 = page). Returns the alias VA
    // (0x80000000 | physical) or 0. Searches top-down (Cxbx-Reloaded behaviour; real kernel unverified).
    uint32_t alloc_contiguous(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t alignment, uint32_t protect);
    bool free_contiguous(uint32_t va);
    bool persist_contiguous(uint32_t va, uint32_t size, bool persist);

    // Page-granular allocations for system memory, pool arenas and stacks. Returns a window VA or 0.
    uint32_t alloc_pages(uint32_t size, MemKind kind, uint32_t protect, const char* what);
    bool free_pages(uint32_t va, MemKind kind, const char* what);

    // Kernel stacks: guard page (NOACCESS) below the stack; returns the stack top (highest address + 1).
    uint32_t create_stack(uint32_t size);
    bool delete_stack(uint32_t top, uint32_t limit);

    // NV2A instance memory at the top of RAM (Cxbx-Reloaded semantics, 1 source, unverified). size 0xFFFFFFFF
    // only queries. Returns the alias VA of the END of the instance area; padding = gap to the top of RAM.
    uint32_t claim_gpu_instance(uint32_t size, uint32_t& padding);
    static constexpr uint32_t kGpuPadding = 0x10000;

    uint32_t query_allocation_size(uint32_t va) const;  // 0 if va is not an allocation base
    uint32_t query_protect(uint32_t va) const;          // 0 if not committed
    bool set_protect(uint32_t va, uint32_t size, uint32_t protect);
    bool is_valid(uint32_t va) const;                   // committed (or image/kernel data)
    uint32_t physical(uint32_t va) const;               // window offset (0 when not mapped); alias: va - 0x80000000
    MemStats stats() const;

    // MMIO: devices are registered by the backends (gfx, audio); MmMapIoSpace maps only registered ranges and
    // returns the physical address unchanged (identity, Cxbx-Reloaded behaviour; real kernel unverified).
    void register_device(uint32_t phys, uint32_t size, const std::string& name);
    uint32_t map_io(uint32_t phys, uint32_t size, uint32_t protect);
    bool unmap_io(uint32_t va, uint32_t size);
    size_t io_mappings() const { return io_maps_.size(); }

    static bool valid_protect(uint32_t protect);

    // Diagnostics. live(): allocations other than image/kernel data/GPU and persisted contiguous memory.
    std::vector<Allocation> live() const;
    size_t report_leaks(Sev sev = Sev::Warn) const;  // logs each live allocation, returns the count
    size_t check() const;                            // verifies slack canaries and page bookkeeping; logs each problem
    uint32_t committed_pages() const { return committed_; }
    uint32_t budget_pages() const { return budget_; }

    static constexpr uint8_t kSlackCanary = 0xFD;
    static constexpr uint8_t kFreedFill = 0xDD;

private:
    struct Page {
        MemKind kind = MemKind::Free;
        bool committed = false;
        uint32_t protect = 0;
        uint32_t alloc = 0xFFFFFFFF;  // canonical base of the owning allocation
    };
    uint32_t npages() const { return static_cast<uint32_t>(pages_.size()); }
    bool range_free(uint32_t first, uint32_t count) const;
    uint32_t find_free(uint32_t lo_page, uint32_t hi_page, uint32_t count, uint32_t align_pages, bool top_down) const;
    void take(uint32_t first, uint32_t count, MemKind kind, bool commit, uint32_t protect, uint32_t base);
    void release(uint32_t first, uint32_t count);
    void set_canary(const Allocation& a);
    bool check_canary(const Allocation& a, const char* when) const;
    const Allocation* owner(uint32_t canon) const;
    static uint32_t va_of(const Allocation& a) { return a.kind == MemKind::Contiguous ? kKernelAlias + a.base : a.base; }

    GuestMemory& mem_;
    Diag& diag_;
    std::vector<Page> pages_;
    std::map<uint32_t, Allocation> allocs_;  // by canonical base
    uint32_t committed_ = 0, budget_ = 0;
    struct Device { uint32_t phys, size; std::string name; };
    std::vector<Device> devices_;
    std::map<uint32_t, uint32_t> io_maps_;  // va -> size
    bool gpu_claimed_ = false;
    uint32_t gpu_size_ = 0;
};

}  // namespace ngb::kshim
