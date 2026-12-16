// SPDX-License-Identifier: GPL-3.0-or-later
#include "mm.hpp"

#include <algorithm>

namespace ngb::kshim {

const char* to_string(MemKind k) {
    switch (k) {
        case MemKind::Free: return "free";
        case MemKind::Image: return "image";
        case MemKind::KernelData: return "kernel-data";
        case MemKind::Virtual: return "virtual";
        case MemKind::Contiguous: return "contiguous";
        case MemKind::System: return "system";
        case MemKind::Pool: return "pool";
        case MemKind::Stack: return "stack";
        case MemKind::Gpu: return "gpu-instance";
    }
    return "?";
}

namespace {
constexpr uint32_t kNone = 0xFFFFFFFF;
uint32_t pages_for(uint64_t bytes) { return static_cast<uint32_t>((bytes + kPageSize - 1) / kPageSize); }
}  // namespace

MemoryManager::MemoryManager(GuestMemory& mem, Diag& diag) : mem_(mem), diag_(diag) {
    pages_.resize(mem.window() / kPageSize);
    budget_ = mem.ram() / kPageSize;
}

bool MemoryManager::valid_protect(uint32_t p) {
    const uint32_t base = p & prot::BASE_MASK, mods = p & ~prot::BASE_MASK;
    if (mods & ~prot::MODIFIER_MASK) return false;
    if (base == 0 || (base & (base - 1))) return false;  // exactly one base protection
    if ((mods & prot::NOCACHE) && (mods & prot::WRITECOMBINE)) return false;
    if (base == prot::NOACCESS && mods) return false;
    return true;
}

bool MemoryManager::range_free(uint32_t first, uint32_t count) const {
    if (uint64_t(first) + count > npages()) return false;
    for (uint32_t i = first; i < first + count; ++i)
        if (pages_[i].kind != MemKind::Free) return false;
    return true;
}

uint32_t MemoryManager::find_free(uint32_t lo, uint32_t hi, uint32_t count, uint32_t align, bool top_down) const {
    // Candidate first pages p with p % align == 0 and [p, p+count) inside [lo, hi).
    if (count == 0 || hi <= lo || hi - lo < count) return kNone;
    const uint32_t first_ok = (lo + align - 1) / align * align;
    const uint32_t last_ok = (hi - count) / align * align;
    if (first_ok > last_ok) return kNone;
    if (!top_down) {
        for (uint32_t p = first_ok; p <= last_ok; p += align)
            if (range_free(p, count)) return p;
    } else {
        for (uint32_t p = last_ok;; p -= align) {
            if (range_free(p, count)) return p;
            if (p < first_ok + align) break;
        }
    }
    return kNone;
}

void MemoryManager::take(uint32_t first, uint32_t count, MemKind kind, bool commit, uint32_t protect, uint32_t base) {
    for (uint32_t i = first; i < first + count; ++i) {
        Page& pg = pages_[i];
        pg.kind = kind;
        pg.alloc = base;
        if (commit && !pg.committed) {
            pg.committed = true;
            ++committed_;
            mem_.note_commit(i * kPageSize, kPageSize);   // lazy backing and the memory budget (ADR 0030 n)
            mem_.fill(i * kPageSize, 0, kPageSize);
        }
        pg.protect = commit ? protect : 0;
    }
}

void MemoryManager::release(uint32_t first, uint32_t count) {
    for (uint32_t i = first; i < first + count; ++i) {
        Page& pg = pages_[i];
        if (pg.committed) {
            --committed_;
            mem_.fill(i * kPageSize, kFreedFill, kPageSize);  // stale pointers read a recognisable pattern
        }
        pg = Page{};
    }
}

const Allocation* MemoryManager::owner(uint32_t canon) const {
    const uint32_t pi = canon / kPageSize;
    if (pi >= npages() || pages_[pi].alloc == kNone) return nullptr;
    auto it = allocs_.find(pages_[pi].alloc);
    return it == allocs_.end() ? nullptr : &it->second;
}

void MemoryManager::set_canary(const Allocation& a) {
    if (a.requested < a.size) mem_.fill(a.base + a.requested, kSlackCanary, a.size - a.requested);
}

bool MemoryManager::check_canary(const Allocation& a, const char* when) const {
    if (a.requested >= a.size) return true;
    const uint8_t* p = mem_.ptr(a.base + a.requested, a.size - a.requested);
    if (!p) return false;
    for (uint32_t i = 0; i < a.size - a.requested; ++i) {
        if (p[i] != kSlackCanary) {
            diag_.error(std::string("memory overflow detected ") + when + ": " + to_string(a.kind) + " allocation " +
                        hex32(va_of(a)) + " (" + std::to_string(a.requested) + " bytes, from " + a.what +
                        ") was written past its end at +" + std::to_string(a.requested + i));
            return false;
        }
    }
    return true;
}

bool MemoryManager::claim_fixed(uint32_t va, uint32_t size, MemKind kind, uint32_t protect, const char* what) {
    uint32_t canon;
    if (size == 0 || !mem_.resolve(va, size, canon)) return false;
    const uint32_t first = canon / kPageSize, count = pages_for(uint64_t(canon % kPageSize) + size);
    if (!range_free(first, count) || committed_ + count > budget_) return false;
    Allocation a{first * kPageSize, count * kPageSize, count * kPageSize, kind, protect, false, what};
    allocs_[a.base] = a;
    take(first, count, kind, true, protect, a.base);
    return true;
}

// ---- NtAllocateVirtualMemory and friends ----

NTSTATUS MemoryManager::allocate_virtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect) {
    const uint32_t allowed = mem::COMMIT | mem::RESERVE | mem::TOP_DOWN | mem::NOZERO | mem::RESET;
    if (type & ~allowed) return st::INVALID_PARAMETER;
    if (type == mem::RESET) return st::SUCCESS;  // advisory on NT; nothing to discard here
    if (!(type & (mem::COMMIT | mem::RESERVE)) || (type & mem::RESET)) return st::INVALID_PARAMETER;
    if (!valid_protect(protect)) return st::INVALID_PAGE_PROTECTION;
    if (size == 0) return st::INVALID_PARAMETER;

    const uint32_t user_lo = kNullGuard / kPageSize;
    if (base == 0 || (type & mem::RESERVE)) {
        uint32_t first;
        uint64_t end_bytes;
        if (base == 0) {
            const uint32_t count = pages_for(size);
            first = find_free(user_lo, npages(), count, kAllocGranularity / kPageSize, (type & mem::TOP_DOWN) != 0);
            if (first == kNone) return st::NO_MEMORY;
            end_bytes = uint64_t(first + count) * kPageSize;
        } else {
            const uint32_t start = base & ~(kAllocGranularity - 1);
            end_bytes = (uint64_t(base) + size + kPageSize - 1) & ~uint64_t(kPageSize - 1);
            if (start < kNullGuard || end_bytes > mem_.window()) return st::CONFLICTING_ADDRESSES;
            first = start / kPageSize;
            if (!range_free(first, static_cast<uint32_t>(end_bytes / kPageSize) - first)) return st::CONFLICTING_ADDRESSES;
        }
        const uint32_t count = static_cast<uint32_t>(end_bytes / kPageSize) - first;
        const bool commit = (type & mem::COMMIT) != 0;
        if (commit && committed_ + count > budget_) return st::NO_MEMORY;
        Allocation a{first * kPageSize, count * kPageSize, count * kPageSize, MemKind::Virtual, protect, false,
                     "NtAllocateVirtualMemory"};
        allocs_[a.base] = a;
        take(first, count, MemKind::Virtual, commit, protect, a.base);
        base = a.base;
        size = a.size;
        return st::SUCCESS;
    }

    // Commit inside an existing reservation.
    uint32_t canon;
    if (!mem_.resolve(base, 1, canon)) return st::CONFLICTING_ADDRESSES;
    const uint32_t start = canon & ~(kPageSize - 1);
    const uint64_t end = (uint64_t(canon) + size + kPageSize - 1) & ~uint64_t(kPageSize - 1);
    const Allocation* a = owner(start);
    if (!a || a->kind != MemKind::Virtual || end > uint64_t(a->base) + a->size) return st::CONFLICTING_ADDRESSES;
    const uint32_t first = start / kPageSize, count = static_cast<uint32_t>(end / kPageSize) - first;
    uint32_t fresh = 0;
    for (uint32_t i = first; i < first + count; ++i) fresh += pages_[i].committed ? 0 : 1;
    if (committed_ + fresh > budget_) return st::NO_MEMORY;
    take(first, count, MemKind::Virtual, true, protect, a->base);
    for (uint32_t i = first; i < first + count; ++i) pages_[i].protect = protect;  // re-protect committed pages too
    base = start;
    size = count * kPageSize;
    return st::SUCCESS;
}

NTSTATUS MemoryManager::free_virtual(uint32_t& base, uint32_t& size, uint32_t free_type) {
    if (free_type != mem::DECOMMIT && free_type != mem::RELEASE) return st::INVALID_PARAMETER;
    uint32_t canon;
    if (!mem_.resolve(base, 1, canon)) return st::MEMORY_NOT_ALLOCATED;
    const Allocation* a = owner(canon);
    if (!a || a->kind != MemKind::Virtual) {
        diag_.warn("NtFreeVirtualMemory: " + hex32(base) + " is not inside a virtual allocation (double free?)");
        return st::MEMORY_NOT_ALLOCATED;
    }
    const Allocation r = *a;
    if (free_type == mem::RELEASE) {
        if (canon != r.base || (size != 0 && size != r.size)) return st::UNABLE_TO_FREE_VM;
        release(r.base / kPageSize, r.size / kPageSize);
        allocs_.erase(r.base);
        base = r.base;
        size = r.size;
        return st::SUCCESS;
    }
    const uint32_t start = canon & ~(kPageSize - 1);
    const uint64_t end = size == 0 ? uint64_t(r.base) + r.size
                                   : (uint64_t(canon) + size + kPageSize - 1) & ~uint64_t(kPageSize - 1);
    if (end > uint64_t(r.base) + r.size) return st::UNABLE_TO_FREE_VM;
    for (uint32_t i = start / kPageSize; i < end / kPageSize; ++i) {
        Page& pg = pages_[i];
        if (pg.committed) {
            pg.committed = false;
            --committed_;
            mem_.fill(i * kPageSize, kFreedFill, kPageSize);
        }
        pg.protect = 0;
    }
    base = start;
    size = static_cast<uint32_t>(end - start);
    return st::SUCCESS;
}

NTSTATUS MemoryManager::query_virtual(uint32_t va, MemBasicInfo& out) const {
    uint32_t canon;
    if (!mem_.resolve(va, 1, canon)) {
        if (va < kNullGuard) {  // the NULL guard is free, unusable address space
            out = MemBasicInfo{};
            out.base = 0;
            out.region_size = kNullGuard;
            out.state = mem::FREE;
            out.protect = prot::NOACCESS;
            return st::SUCCESS;
        }
        return st::INVALID_PARAMETER;
    }
    const uint32_t pi = canon / kPageSize;
    const Page& p0 = pages_[pi];
    out = MemBasicInfo{};
    out.base = (va & ~(kPageSize - 1));
    const Allocation* a = owner(canon);
    if (a) {
        out.alloc_base = va_of(*a);
        out.alloc_protect = a->protect;
        out.type = a->kind == MemKind::Image ? mem::IMAGE : mem::PRIVATE;
    }
    out.state = p0.kind == MemKind::Free ? mem::FREE : (p0.committed ? mem::COMMIT : mem::RESERVE);
    out.protect = p0.committed ? p0.protect : (p0.kind == MemKind::Free ? prot::NOACCESS : 0);
    uint32_t n = 0;
    for (uint32_t i = pi; i < npages(); ++i) {
        const Page& p = pages_[i];
        if (p.kind == MemKind::Free) {
            if (p0.kind != MemKind::Free) break;
        } else if (p0.kind == MemKind::Free || p.alloc != p0.alloc || p.committed != p0.committed || p.protect != p0.protect) {
            break;
        }
        ++n;
    }
    out.region_size = n * kPageSize;
    return st::SUCCESS;
}

NTSTATUS MemoryManager::protect_virtual(uint32_t& base, uint32_t& size, uint32_t new_protect, uint32_t& old_protect) {
    if (!valid_protect(new_protect)) return st::INVALID_PAGE_PROTECTION;
    uint32_t canon;
    if (size == 0 || !mem_.resolve(base, size, canon)) return st::INVALID_PARAMETER;
    const uint32_t first = canon / kPageSize;
    const uint32_t last = static_cast<uint32_t>((uint64_t(canon) + size - 1) / kPageSize);
    for (uint32_t i = first; i <= last; ++i)
        if (!pages_[i].committed) return 0xC000002D;  // STATUS_NOT_COMMITTED
    old_protect = pages_[first].protect;
    for (uint32_t i = first; i <= last; ++i) pages_[i].protect = new_protect;
    base = base & ~(kPageSize - 1);
    size = (last - first + 1) * kPageSize;
    return st::SUCCESS;
}

// ---- contiguous, system, stacks ----

uint32_t MemoryManager::alloc_contiguous(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t alignment,
                                         uint32_t protect) {
    if (size == 0) return 0;
    if (protect == 0) protect = prot::READWRITE;
    if (!valid_protect(protect)) {
        diag_.error("MmAllocateContiguousMemoryEx: invalid protection " + hex32(protect));
        return 0;
    }
    uint32_t align = alignment < kPageSize ? kPageSize : alignment;
    align = (align + kPageSize - 1) / kPageSize;  // pages
    const uint32_t count = pages_for(size);
    const uint64_t ram_last = uint64_t(mem_.ram()) - 1;
    const uint64_t hi_b = std::min<uint64_t>(highest, ram_last) + 1;
    const uint32_t lo = std::max<uint32_t>((lowest + kPageSize - 1) / kPageSize, kNullGuard / kPageSize);
    const uint32_t hi = static_cast<uint32_t>(hi_b / kPageSize);
    if (committed_ + count > budget_) {
        diag_.warn("MmAllocateContiguousMemory: out of guest RAM for " + std::to_string(size) + " bytes");
        return 0;
    }
    const uint32_t first = find_free(lo, hi, count, align, true);
    if (first == kNone) {
        diag_.warn("MmAllocateContiguousMemory: no free physical run of " + std::to_string(size) + " bytes in [" +
                   hex32(lowest) + ", " + hex32(highest) + "] aligned " + hex32(align * kPageSize));
        return 0;
    }
    Allocation a{first * kPageSize, count * kPageSize, size, MemKind::Contiguous, protect, false, "MmAllocateContiguousMemory"};
    allocs_[a.base] = a;
    take(first, count, MemKind::Contiguous, true, protect, a.base);
    set_canary(a);
    return kKernelAlias + a.base;
}

bool MemoryManager::free_contiguous(uint32_t va) {
    uint32_t canon;
    auto it = mem_.resolve(va, 1, canon) ? allocs_.find(canon) : allocs_.end();
    if (it == allocs_.end() || it->second.kind != MemKind::Contiguous) {
        diag_.error("MmFreeContiguousMemory: " + hex32(va) +
                    " is not the base of a contiguous allocation (double free or wrong pointer)");
        return false;
    }
    check_canary(it->second, "at MmFreeContiguousMemory");
    release(it->second.base / kPageSize, it->second.size / kPageSize);
    allocs_.erase(it);
    return true;
}

bool MemoryManager::persist_contiguous(uint32_t va, uint32_t size, bool persist) {
    uint32_t canon;
    const Allocation* a = mem_.resolve(va, 1, canon) ? owner(canon) : nullptr;
    if (!a || a->kind != MemKind::Contiguous || uint64_t(canon) + size > uint64_t(a->base) + a->size) {
        diag_.warn("MmPersistContiguousMemory: " + hex32(va) + " is not contiguous memory");
        return false;
    }
    allocs_[a->base].persist = persist;
    return true;
}

uint32_t MemoryManager::alloc_pages(uint32_t size, MemKind kind, uint32_t protect, const char* what) {
    if (size == 0) return 0;
    if (protect == 0) protect = prot::READWRITE;
    const uint32_t count = pages_for(size);
    if (committed_ + count > budget_) return 0;
    const uint32_t first = find_free(kNullGuard / kPageSize, npages(), count, 1, true);
    if (first == kNone) return 0;
    Allocation a{first * kPageSize, count * kPageSize, size, kind, protect, false, what};
    allocs_[a.base] = a;
    take(first, count, kind, true, protect, a.base);
    set_canary(a);
    return a.base;
}

bool MemoryManager::free_pages(uint32_t va, MemKind kind, const char* what) {
    uint32_t canon;
    auto it = mem_.resolve(va, 1, canon) ? allocs_.find(canon) : allocs_.end();
    if (it == allocs_.end() || it->second.kind != kind) {
        diag_.error(std::string(what) + ": " + hex32(va) + " is not the base of a " + to_string(kind) +
                    " allocation (double free or wrong pointer)");
        return false;
    }
    check_canary(it->second, (std::string("at ") + what).c_str());
    release(it->second.base / kPageSize, it->second.size / kPageSize);
    allocs_.erase(it);
    return true;
}

uint32_t MemoryManager::create_stack(uint32_t size) {
    if (size == 0) size = kPageSize;
    const uint32_t count = pages_for(size) + 1;  // + guard page at the bottom
    if (committed_ + count > budget_) return 0;
    const uint32_t first = find_free(kNullGuard / kPageSize, npages(), count, 1, true);
    if (first == kNone) return 0;
    Allocation a{first * kPageSize, count * kPageSize, count * kPageSize, MemKind::Stack, prot::READWRITE, false,
                 "MmCreateKernelStack"};
    allocs_[a.base] = a;
    take(first, count, MemKind::Stack, true, prot::READWRITE, a.base);
    pages_[first].protect = prot::NOACCESS;  // guard
    return a.base + a.size;
}

bool MemoryManager::delete_stack(uint32_t top, uint32_t limit) {
    for (auto it = allocs_.begin(); it != allocs_.end(); ++it) {
        const Allocation& a = it->second;
        if (a.kind == MemKind::Stack && a.base + a.size == top && limit >= a.base && limit <= top) {
            release(a.base / kPageSize, a.size / kPageSize);
            allocs_.erase(it);
            return true;
        }
    }
    diag_.error("MmDeleteKernelStack: no kernel stack with top " + hex32(top));
    return false;
}

uint32_t MemoryManager::claim_gpu_instance(uint32_t size, uint32_t& padding) {
    padding = kGpuPadding;
    const uint32_t end = mem_.ram() - kGpuPadding;
    if (size == 0xFFFFFFFF) return kKernelAlias + end;
    const uint32_t count = pages_for(size);
    if (gpu_claimed_) {
        if (count * kPageSize <= gpu_size_) {  // shrinking: give the excess pages back
            const uint32_t keep_first = (end - count * kPageSize) / kPageSize;
            const uint32_t old_first = (end - gpu_size_) / kPageSize;
            release(old_first, keep_first - old_first);
            allocs_.erase(old_first * kPageSize);
            Allocation a{keep_first * kPageSize, count * kPageSize, count * kPageSize, MemKind::Gpu, prot::READWRITE,
                         true, "MmClaimGpuInstanceMemory"};
            allocs_[a.base] = a;
            for (uint32_t i = keep_first; i < keep_first + count; ++i) pages_[i].alloc = a.base;
            gpu_size_ = count * kPageSize;
            return kKernelAlias + end;
        }
        diag_.error("MmClaimGpuInstanceMemory: cannot grow the instance area after the first claim");
        return 0;
    }
    if (count * kPageSize > end) return 0;
    const uint32_t first = (end - count * kPageSize) / kPageSize;
    if (!range_free(first, count) || committed_ + count > budget_) {
        diag_.error("MmClaimGpuInstanceMemory: the top of RAM is already in use");
        return 0;
    }
    Allocation a{first * kPageSize, count * kPageSize, count * kPageSize, MemKind::Gpu, prot::READWRITE, true,
                 "MmClaimGpuInstanceMemory"};
    allocs_[a.base] = a;
    take(first, count, MemKind::Gpu, true, prot::READWRITE, a.base);
    gpu_claimed_ = true;
    gpu_size_ = count * kPageSize;
    return kKernelAlias + end;
}

// ---- queries ----

uint32_t MemoryManager::query_allocation_size(uint32_t va) const {
    uint32_t canon;
    if (!mem_.resolve(va, 1, canon)) return 0;
    auto it = allocs_.find(canon);
    return it == allocs_.end() ? 0 : it->second.size;
}

uint32_t MemoryManager::query_protect(uint32_t va) const {
    uint32_t canon;
    if (!mem_.resolve(va, 1, canon)) return 0;
    const Page& p = pages_[canon / kPageSize];
    return p.committed ? p.protect : 0;
}

bool MemoryManager::set_protect(uint32_t va, uint32_t size, uint32_t protect) {
    uint32_t canon;
    if (size == 0 || !valid_protect(protect) || !mem_.resolve(va, size, canon)) return false;
    const uint32_t first = canon / kPageSize, last = (canon + size - 1) / kPageSize;
    for (uint32_t i = first; i <= last; ++i)
        if (!pages_[i].committed) return false;
    for (uint32_t i = first; i <= last; ++i) pages_[i].protect = protect;
    return true;
}

bool MemoryManager::is_valid(uint32_t va) const {
    uint32_t canon;
    if (!mem_.resolve(va, 1, canon)) return false;
    return pages_[canon / kPageSize].committed;
}

uint32_t MemoryManager::physical(uint32_t va) const {
    // The 0x80000000 alias is the direct physical view of RAM: its physical address is the offset, whether or not our
    // allocator handed the page out. Guest drivers keep private data in physical pages they own by convention (a USB
    // stack carving its descriptors and extensions out of 0x80000000-0x80000FFF was seen on the host harness) and
    // hand those addresses to MmGetPhysicalAddress for DMA.
    if (va >= kKernelAlias && uint64_t(va) - kKernelAlias < mem_.ram()) return va - kKernelAlias;
    uint32_t canon;
    if (!mem_.resolve(va, 1, canon) || !pages_[canon / kPageSize].committed) return 0;
    return canon;
}

MemStats MemoryManager::stats() const {
    MemStats s;
    s.total_pages = mem_.ram() / kPageSize;
    s.available_pages = budget_ - committed_;
    for (const auto& kv : allocs_) {
        const Allocation& a = kv.second;
        uint32_t committed = 0;
        for (uint32_t i = a.base / kPageSize; i < (a.base + a.size) / kPageSize; ++i) committed += pages_[i].committed;
        switch (a.kind) {
            case MemKind::Virtual:
                s.virtual_reserved_bytes += a.size;
                s.virtual_committed_bytes += committed * kPageSize;
                break;
            case MemKind::Pool: s.pool_pages += committed; break;
            case MemKind::Stack: s.stack_pages += committed; break;
            case MemKind::Image: s.image_pages += committed; break;
            default: break;
        }
    }
    return s;
}

// ---- MMIO ----

void MemoryManager::register_device(uint32_t phys, uint32_t size, const std::string& name) {
    devices_.push_back({phys, size, name});
}

uint32_t MemoryManager::map_io(uint32_t phys, uint32_t size, uint32_t protect) {
    (void)protect;
    for (const auto& d : devices_) {
        if (phys >= d.phys && uint64_t(phys) + size <= uint64_t(d.phys) + d.size) {
            io_maps_[phys] = size;
            return phys;
        }
    }
    diag_.error("MmMapIoSpace: no device backs physical " + hex32(phys) + " (+" + std::to_string(size) +
                "); register it with MemoryManager::register_device");
    return 0;
}

bool MemoryManager::unmap_io(uint32_t va, uint32_t size) {
    auto it = io_maps_.find(va);
    if (it == io_maps_.end() || it->second != size) {
        diag_.error("MmUnmapIoSpace: " + hex32(va) + " (+" + std::to_string(size) + ") was not mapped");
        return false;
    }
    io_maps_.erase(it);
    return true;
}

// ---- diagnostics ----

std::vector<Allocation> MemoryManager::live() const {
    std::vector<Allocation> v;
    for (const auto& kv : allocs_) {
        const Allocation& a = kv.second;
        if (a.kind == MemKind::Image || a.kind == MemKind::KernelData || a.kind == MemKind::Gpu) continue;
        if (a.kind == MemKind::Contiguous && a.persist) continue;
        v.push_back(a);
    }
    return v;
}

size_t MemoryManager::report_leaks(Sev sev) const {
    const auto v = live();
    for (const auto& a : v)
        diag_.report(sev, std::string("leak: ") + to_string(a.kind) + " " + hex32(va_of(a)) + " size " +
                              std::to_string(a.requested) + " from " + a.what);
    return v.size();
}

size_t MemoryManager::check() const {
    size_t problems = 0;
    uint32_t committed = 0;
    for (uint32_t i = 0; i < npages(); ++i) {
        const Page& p = pages_[i];
        committed += p.committed;
        if (p.kind != MemKind::Free && !allocs_.count(p.alloc)) {
            ++problems;
            diag_.error("mm check: page " + hex32(i * kPageSize) + " has no owning allocation");
        }
    }
    if (committed != committed_) {
        ++problems;
        diag_.error("mm check: committed page count drifted");
    }
    for (const auto& kv : allocs_)
        if (!check_canary(kv.second, "by MemoryManager::check")) ++problems;
    return problems;
}

}  // namespace ngb::kshim
