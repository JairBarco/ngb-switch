// SPDX-License-Identifier: GPL-3.0-or-later
// Guest memory window and memory manager: NtAllocateVirtualMemory / NtFreeVirtualMemory / NtQueryVirtualMemory /
// NtProtectVirtualMemory, the Mm* exports, 64 KB / 4 KB semantics, the 0x80000000 alias, leak and overflow detection.
#include "kshim_test.hpp"

using namespace kt;

TEST(guest_memory_bounds_and_alias) {
    Env e;
    GuestMemory& m = e.k.mem;
    const uint32_t va = e.buf(16);
    m.wr32(va, 0xA1B2C3D4);
    CHECK(m.rd32(va) == 0xA1B2C3D4);
    CHECK(m.rd8(va) == 0xD4);  // little-endian regardless of host
    CHECK(va >= m.ram());                            // scratch lives above RAM: no alias for it
    CHECK(!m.valid(kKernelAlias + va, 4));
    const uint32_t low = 0x00100000;                 // below RAM: the alias sees the same bytes
    m.wr32(low, 0xA1B2C3D4);
    CHECK(m.rd32(kKernelAlias + low) == 0xA1B2C3D4);
    m.wr16(kKernelAlias + low + 4, 0xBEEF);
    CHECK(m.rd16(low + 4) == 0xBEEF);
    m.wr64(va + 8, 0x1122334455667788ull);
    CHECK(m.rd64(va + 8) == 0x1122334455667788ull);
    const uint32_t f0 = m.faults();
    CHECK(m.rd32(0) == 0);                  // NULL page: fault, zero
    CHECK(m.rd32(0xFD000000) == 0);         // MMIO is not memory
    CHECK(!m.valid(m.window() - 2, 4));     // straddles the end
    CHECK(m.faults() == f0 + 2);
    CHECK(e.saw("guest fault"));
    CHECK(m.read_cstr(e.cstr("hello")) == "hello");
    CHECK(m.read_wstr(e.wstr(u"wide")) == u"wide");
}

TEST(NtAllocateVirtualMemory_reserve_commit_granularity) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(pbase, 0);
    k.mem.wr32(psize, 0x1234);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    const uint32_t base = k.mem.rd32(pbase);
    CHECK(base % kAllocGranularity == 0);     // reservations are 64 KB aligned
    CHECK(k.mem.rd32(psize) == 0x2000);       // size rounded to 4 KB pages
    CHECK(k.mem.rd32(base) == 0);             // committed memory is zeroed
    k.mem.wr32(base + 0x1FFC, 7);
    CHECK(k.MmQueryAddressProtect(base) == prot::READWRITE);

    // Reserve only, then commit a page in the middle.
    k.mem.wr32(pbase, 0);
    k.mem.wr32(psize, 0x20000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::SUCCESS);
    const uint32_t r = k.mem.rd32(pbase);
    CHECK(!k.mm.is_valid(r));
    k.mem.wr32(pbase, r + 0x5123);
    k.mem.wr32(psize, 0x10);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READONLY) == st::SUCCESS);
    CHECK(k.mem.rd32(pbase) == r + 0x5000);
    CHECK(k.mem.rd32(psize) == 0x1000);
    CHECK(k.mm.is_valid(r + 0x5000));
    CHECK(!k.mm.is_valid(r + 0x6000));
    CHECK(k.MmQueryAddressProtect(r + 0x5000) == prot::READONLY);

    // Commit outside any reservation, bad protection, bad type, zero size.
    k.mem.wr32(pbase, 0x00F00000);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::CONFLICTING_ADDRESSES);
    k.mem.wr32(pbase, 0);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, 0x3) == st::INVALID_PAGE_PROTECTION);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::NOCACHE | prot::WRITECOMBINE | prot::READWRITE) ==
          st::INVALID_PAGE_PROTECTION);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, 0x40, prot::READWRITE) == st::INVALID_PARAMETER);
    k.mem.wr32(psize, 0);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::INVALID_PARAMETER);
    CHECK(k.NtAllocateVirtualMemory(0, 0, psize, mem::COMMIT, prot::READWRITE) == st::ACCESS_VIOLATION);
}

TEST(NtAllocateVirtualMemory_fixed_address_and_conflicts) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(pbase, 0x00A12345);
    k.mem.wr32(psize, 0x100);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(k.mem.rd32(pbase) == 0x00A10000);  // rounded down to 64 KB
    CHECK(k.mem.rd32(psize) == 0x3000);      // up to the page holding base+size
    k.mem.wr32(pbase, 0x00A10000);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::CONFLICTING_ADDRESSES);
    k.mem.wr32(pbase, 0x1000);  // inside the NULL guard
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::CONFLICTING_ADDRESSES);
}

TEST(NtAllocateVirtualMemory_top_down) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(psize, 0x10000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::TOP_DOWN, prot::READWRITE) == st::SUCCESS);
    const uint32_t hi = k.mem.rd32(pbase);
    k.mem.wr32(pbase, 0);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::SUCCESS);
    CHECK(k.mem.rd32(pbase) < hi);
}

TEST(NtFreeVirtualMemory_decommit_and_release) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(psize, 0x4000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    const uint32_t base = k.mem.rd32(pbase);
    const uint32_t committed = k.mm.committed_pages();
    k.mem.wr32(base + 0x1000, 0x55);
    k.mem.wr32(pbase, base + 0x1000);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::DECOMMIT) == st::SUCCESS);
    CHECK(!k.mm.is_valid(base + 0x1000));
    CHECK(k.mm.is_valid(base));
    CHECK(k.mm.committed_pages() == committed - 1);
    CHECK(k.mem.rd8(base + 0x1000) == MemoryManager::kFreedFill);  // stale reads see the pattern
    // Re-commit gives zeroes again.
    k.mem.wr32(pbase, base + 0x1000);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(k.mem.rd32(base + 0x1000) == 0);
    // Release needs the base and size 0.
    k.mem.wr32(pbase, base + 0x1000);
    k.mem.wr32(psize, 0);
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::RELEASE) == st::UNABLE_TO_FREE_VM);
    k.mem.wr32(pbase, base);
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::RELEASE) == st::SUCCESS);
    CHECK(k.mem.rd32(psize) == 0x4000);
    CHECK(k.mm.committed_pages() == committed - 4);
    // Double release is reported.
    k.mem.wr32(pbase, base);
    k.mem.wr32(psize, 0);
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::RELEASE) == st::MEMORY_NOT_ALLOCATED);
    CHECK(e.saw("double free"));
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::RELEASE | mem::DECOMMIT) == st::INVALID_PARAMETER);
}

TEST(NtQueryVirtualMemory_regions) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4), info = e.buf(0x1C);
    k.mem.wr32(psize, 0x20000);
    k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE);
    const uint32_t base = k.mem.rd32(pbase);
    k.mem.wr32(pbase, base);
    k.mem.wr32(psize, 0x3000);
    k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE);
    CHECK(k.NtQueryVirtualMemory(base + 0x10, info) == st::SUCCESS);
    CHECK(k.mem.rd32(info) == base);
    CHECK(k.mem.rd32(info + 4) == base);              // AllocationBase
    CHECK(k.mem.rd32(info + 8) == prot::READWRITE);   // AllocationProtect
    CHECK(k.mem.rd32(info + 12) == 0x3000);           // committed run
    CHECK(k.mem.rd32(info + 16) == mem::COMMIT);
    CHECK(k.mem.rd32(info + 20) == prot::READWRITE);
    CHECK(k.mem.rd32(info + 24) == mem::PRIVATE);
    CHECK(k.NtQueryVirtualMemory(base + 0x3000, info) == st::SUCCESS);
    CHECK(k.mem.rd32(info + 16) == mem::RESERVE);
    CHECK(k.mem.rd32(info + 12) == 0x1D000);
    CHECK(k.NtQueryVirtualMemory(0x100, info) == st::SUCCESS);  // NULL guard reads as free
    CHECK(k.mem.rd32(info + 16) == mem::FREE);
    CHECK(k.NtQueryVirtualMemory(0x7FFF0000, info) == st::INVALID_PARAMETER);
}

TEST(NtProtectVirtualMemory_and_MmSetAddressProtect) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4), pold = e.buf(4);
    k.mem.wr32(psize, 0x2000);
    k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT, prot::READWRITE);
    const uint32_t base = k.mem.rd32(pbase);
    k.mem.wr32(pbase, base + 0x10);
    k.mem.wr32(psize, 0x10);
    CHECK(k.NtProtectVirtualMemory(pbase, psize, prot::READONLY, pold) == st::SUCCESS);
    CHECK(k.mem.rd32(pold) == prot::READWRITE);
    CHECK(k.mem.rd32(pbase) == base);
    CHECK(k.mem.rd32(psize) == 0x1000);
    CHECK(k.MmQueryAddressProtect(base) == prot::READONLY);
    CHECK(k.MmQueryAddressProtect(base + 0x1000) == prot::READWRITE);
    CHECK(k.NtProtectVirtualMemory(pbase, psize, 0x1234, pold) == st::INVALID_PAGE_PROTECTION);
    k.MmSetAddressProtect(base, 0x2000, prot::READWRITE | prot::WRITECOMBINE);
    CHECK(k.MmQueryAddressProtect(base + 0x1000) == (prot::READWRITE | prot::WRITECOMBINE));
    k.MmSetAddressProtect(0x00F00000, 0x1000, prot::READWRITE);  // not committed
    CHECK(e.saw("MmSetAddressProtect"));
    CHECK(k.MmQueryAddressProtect(0x00F00000) == 0);
}

TEST(MmAllocateContiguousMemory_alias_and_top_down) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.MmAllocateContiguousMemory(0x1800);
    CHECK(a >= kKernelAlias);
    const uint32_t phys = k.MmGetPhysicalAddress(a);
    CHECK(phys == a - kKernelAlias);
    CHECK(phys + 0x2000 <= k.mem.ram());  // inside physical RAM
    CHECK(k.MmQueryAllocationSize(a) == 0x2000);
    k.mem.wr32(a, 0xCAFEBABE);
    CHECK(k.mem.rd32(phys) == 0xCAFEBABE);  // same bytes through the identity view
    const uint32_t b = k.MmAllocateContiguousMemory(0x1000);
    CHECK(b < a);  // top-down
    CHECK(k.MmIsAddressValid(a) == 1);
    k.MmFreeContiguousMemory(a);
    k.MmFreeContiguousMemory(b);
    CHECK(k.MmIsAddressValid(a) == 0);
    CHECK(k.MmAllocateContiguousMemory(0) == 0);
}

TEST(MmAllocateContiguousMemoryEx_range_and_alignment) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.MmAllocateContiguousMemoryEx(0x3000, 0x100000, 0x1FFFFF, 0x10000, prot::READWRITE | prot::WRITECOMBINE);
    CHECK(a != 0);
    const uint32_t p = a - kKernelAlias;
    CHECK(p >= 0x100000 && p + 0x3000 <= 0x200000);
    CHECK(p % 0x10000 == 0);
    CHECK(k.MmQueryAddressProtect(a) == (prot::READWRITE | prot::WRITECOMBINE));
    // Impossible range fails (loudly, but not fatally).
    CHECK(k.MmAllocateContiguousMemoryEx(0x200000, 0x100000, 0x1FFFFF, 0, prot::READWRITE) == 0);
    CHECK(e.saw("no free physical run"));
    CHECK(k.MmAllocateContiguousMemoryEx(0x1000, 0, 0xFFFFFFFF, 0, 0x99) == 0);
    k.MmFreeContiguousMemory(a);
}

TEST(MmFreeContiguousMemory_double_free_and_overflow) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.MmAllocateContiguousMemory(100);
    k.mem.wr8(a + 100, 0x42);  // one byte past the end: lands in the slack canary
    CHECK(k.check() >= 1);
    CHECK(e.saw("memory overflow detected"));
    k.MmFreeContiguousMemory(a);
    CHECK(e.saw("written past its end at +100"));
    k.MmFreeContiguousMemory(a);
    CHECK(e.saw("double free or wrong pointer"));
}

TEST(MmPersistContiguousMemory_excluded_from_leaks) {
    Env e;
    Kernel& k = e.k;
    const size_t before = k.mm.live().size();
    const uint32_t a = k.MmAllocateContiguousMemory(0x1000);
    CHECK(k.mm.live().size() == before + 1);
    k.MmPersistContiguousMemory(a, 0x1000, 1);
    CHECK(k.mm.live().size() == before);
    k.MmPersistContiguousMemory(a, 0x1000, 0);
    CHECK(k.mm.live().size() == before + 1);
    k.MmPersistContiguousMemory(0x00F00000, 0x1000, 1);
    CHECK(e.saw("MmPersistContiguousMemory"));
}

TEST(MmAllocateSystemMemory_and_MmFreeSystemMemory) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.MmAllocateSystemMemory(0x2100, prot::READWRITE);
    CHECK(a != 0 && a < kKernelAlias);
    CHECK(k.MmQueryAllocationSize(a) == 0x3000);
    CHECK(k.MmFreeSystemMemory(a, 0x2100) == 3);
    CHECK(k.MmFreeSystemMemory(a, 0x2100) == 0);
    CHECK(e.saw("double free"));
    CHECK(k.MmAllocateSystemMemory(0x1000, 0x7) == 0);
}

TEST(MmCreateKernelStack_guard_page) {
    Env e;
    Kernel& k = e.k;
    const uint32_t top = k.MmCreateKernelStack(0x4000, 0);
    CHECK(top != 0 && top % kPageSize == 0);
    CHECK(k.MmQueryAddressProtect(top - 4) == prot::READWRITE);
    CHECK(k.MmQueryAddressProtect(top - 0x4000 - 4) == prot::NOACCESS);  // guard below the stack
    k.MmDeleteKernelStack(top, top - 0x4000);
    CHECK(!k.mm.is_valid(top - 4));
    k.MmDeleteKernelStack(top, top - 0x4000);
    CHECK(e.saw("MmDeleteKernelStack"));
}

TEST(MmClaimGpuInstanceMemory_top_of_ram) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pad = e.buf(4);
    const uint32_t end = k.MmClaimGpuInstanceMemory(0xFFFFFFFF, pad);  // query
    CHECK(end == kKernelAlias + k.mem.ram() - MemoryManager::kGpuPadding);
    CHECK(k.mem.rd32(pad) == MemoryManager::kGpuPadding);
    CHECK(k.MmClaimGpuInstanceMemory(0x5000, pad) == end);
    CHECK(k.mm.is_valid(end - 0x5000));
    CHECK(k.MmClaimGpuInstanceMemory(0x2000, pad) == end);  // shrink frees the excess
    CHECK(!k.mm.is_valid(end - 0x5000));
    CHECK(k.mm.is_valid(end - 0x2000));
    CHECK(k.MmClaimGpuInstanceMemory(0x8000, pad) == 0);    // growing is refused loudly
    CHECK(k.mm.check() == 0);
}

TEST(MmMapIoSpace_only_registered_devices) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.MmMapIoSpace(0xFD000000, 0x1000, prot::READWRITE | prot::NOCACHE) == 0);
    CHECK(e.saw("no device backs physical 0xFD000000"));
    k.mm.register_device(0xFD000000, 0x1000000, "NV2A");
    CHECK(k.MmMapIoSpace(0xFD600000, 0x1000, prot::READWRITE | prot::NOCACHE) == 0xFD600000);
    CHECK(k.mm.io_mappings() == 1);
    k.MmUnmapIoSpace(0xFD600000, 0x1000);
    CHECK(k.mm.io_mappings() == 0);
    k.MmUnmapIoSpace(0xFD600000, 0x1000);
    CHECK(e.saw("was not mapped"));
}

TEST(MmQueryStatistics_layout) {
    Env e;
    Kernel& k = e.k;
    const uint32_t s = e.buf(0x24);
    CHECK(k.MmQueryStatistics(s) == st::INVALID_PARAMETER);  // Length not set
    k.mem.wr32(s, 0x24);
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(psize, 0x30000);
    k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE);
    k.mem.wr32(psize, 0x2000);
    k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE);
    CHECK(k.MmQueryStatistics(s) == st::SUCCESS);
    CHECK(k.mem.rd32(s + 4) == k.mem.ram() / kPageSize);
    CHECK(k.mem.rd32(s + 8) == k.mm.budget_pages() - k.mm.committed_pages());
    CHECK(k.mem.rd32(s + 12) == 0x2000);   // virtual committed
    CHECK(k.mem.rd32(s + 16) == 0x30000);  // virtual reserved
    CHECK(k.mem.rd32(s + 24) > 0);         // pool pages (kernel objects live in pool)
}

TEST(MmLockUnlock_are_noops) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.MmAllocateContiguousMemory(0x1000);
    k.MmLockUnlockBufferPages(a, 0x1000, 0);
    k.MmLockUnlockPhysicalPage(a - kKernelAlias, 1);
    CHECK(k.mm.is_valid(a));
    CHECK(k.diag.count(Sev::Error) == 0);
}

TEST(MmGetPhysicalAddress_alias_is_direct_physical_view) {
    // Synthetic: a driver-owned page in the low physical range, never allocated through Mm (as a USB stack's private
    // descriptor heap). Its alias address translates to the offset; the identity window keeps the commit check.
    Env e;
    Kernel& k = e.k;
    CHECK(k.MmGetPhysicalAddress(kKernelAlias + 0x3C4) == 0x3C4);
    CHECK(k.MmGetPhysicalAddress(kKernelAlias + k.mem.ram() - 4) == k.mem.ram() - 4);
    CHECK(k.MmGetPhysicalAddress(0x00F00010) == 0);                     // identity view: not committed
    CHECK(k.MmGetPhysicalAddress(kKernelAlias + k.mem.ram()) == 0);     // past the end of RAM
    k.mem.wr32(kKernelAlias + 0x3C4, 0x12345678);
    CHECK(k.mem.rd32(kKernelAlias + 0x3C4) == 0x12345678);
    CHECK(k.diag.count(Sev::Error) == 0);
}

TEST(physical_budget_exhaustion) {
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(psize, k.mem.ram() + kPageSize);  // more than RAM
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT, prot::READWRITE) == st::NO_MEMORY);
    k.mem.wr32(pbase, 0);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::SUCCESS);  // VA is fine
    CHECK(k.MmGetPhysicalAddress(0x00F00000) == 0);
}

TEST(leak_report_lists_live_allocations) {
    Env e;
    Kernel& k = e.k;
    const size_t base = k.mm.live().size();
    k.MmAllocateContiguousMemory(0x1000);
    k.MmAllocateSystemMemory(0x1000, prot::READWRITE);
    CHECK(k.mm.live().size() == base + 2);
    CHECK(k.mm.report_leaks() == base + 2);
    CHECK(e.saw("leak: contiguous"));
    CHECK(e.saw("from MmAllocateSystemMemory"));
    CHECK(k.mm.check() == 0);
}

TEST(device_physical_view_matches_MmGetPhysicalAddress) {
    // A top-down allocation lands above RAM in the identity window. Its physical address (what a title hands the APU
    // or NV2A) must reach the same bytes through the device view; the low 64 KiB go through the alias.
    Env e;
    Kernel& k = e.k;
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(pbase, 0);
    k.mem.wr32(psize, 0x3000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE | mem::COMMIT | mem::TOP_DOWN, prot::READWRITE) ==
          st::SUCCESS);
    const uint32_t va = k.mem.rd32(pbase);
    CHECK(va >= k.mem.ram());
    const uint32_t pa = k.MmGetPhysicalAddress(va + 0x1004);
    CHECK(pa == va + 0x1004);
    k.mem.wr32(va + 0x1004, 0x5EED1234);
    const uint8_t* p = k.mem.phys_ptr(pa, 4);
    CHECK(p && p[0] == 0x34 && p[3] == 0x5E);
    k.mem.wr32(kKernelAlias + 0x3C4, 0x0BADF00D);  // low physical page: alias only
    const uint8_t* q = k.mem.phys_ptr(0x3C4, 4);
    CHECK(q && q[0] == 0x0D && q[3] == 0x0B);
    const uint32_t f0 = k.mem.faults();
    CHECK(k.mem.phys_ptr(k.mem.window(), 4) == nullptr);       // past the window
    CHECK(k.mem.phys_ptr(k.mem.window() - 2, 4) == nullptr);   // straddles the end
    CHECK(k.mem.phys_ptr(0xFFFE, 4) == nullptr);               // straddles the alias / window boundary
    CHECK(k.mem.phys_ptr(0xFFFFFFF0u, 0x20) == nullptr);       // no wrap
    CHECK(k.mem.faults() == f0);                               // device misses are not guest faults
}

// Lazy commit (ADR 0030 item n): the window counts the 64 KiB granules the memory manager commits, calls the hook
// once per new granule, and never counts a reservation or a recommit.
TEST(guest_window_lazy_commit_granules) {
    Env e;
    Kernel& k = e.k;
    struct Seen { uint32_t calls = 0; uint64_t bytes = 0; uint32_t last_off = 0; } seen;
    k.mem.set_commit_hook([](void* u, uint32_t off, uint32_t len) {
        auto* s = static_cast<Seen*>(u);
        ++s->calls;
        s->bytes += len;
        s->last_off = off;
    }, &seen);
    const uint64_t before = k.mem.committed_bytes();
    CHECK(before > 0);                              // the scratch buffer is committed
    CHECK(before < k.mem.window());                 // ... but not the whole window
    CHECK(before % GuestMemory::kCommitGranule == 0);
    // Reserve only: nothing committed.
    const uint32_t pbase = e.buf(4), psize = e.buf(4);
    k.mem.wr32(pbase, 0);
    k.mem.wr32(psize, 0x200000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::RESERVE, prot::READWRITE) == st::SUCCESS);
    CHECK(k.mem.committed_bytes() == before && seen.calls == 0);
    // Commit one page: one granule.
    const uint32_t base = k.mem.rd32(pbase);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(k.mem.committed_bytes() == before + GuestMemory::kCommitGranule);
    CHECK(seen.calls == 1 && seen.last_off == (base & ~(GuestMemory::kCommitGranule - 1)));
    // A second page in the same granule: no new commit.
    k.mem.wr32(pbase, base + 0x1000);
    k.mem.wr32(psize, 0x1000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(seen.calls == 1);
    // Decommit and recommit: the backing stays, counted once.
    k.mem.wr32(pbase, base);
    k.mem.wr32(psize, 0x2000);
    CHECK(k.NtFreeVirtualMemory(pbase, psize, mem::DECOMMIT) == st::SUCCESS);
    k.mem.wr32(pbase, base);
    k.mem.wr32(psize, 0x2000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(seen.calls == 1 && k.mem.committed_bytes() == before + GuestMemory::kCommitGranule);
    // The full 2 MiB: the rest of its 32 granules.
    k.mem.wr32(pbase, base);
    k.mem.wr32(psize, 0x200000);
    CHECK(k.NtAllocateVirtualMemory(pbase, 0, psize, mem::COMMIT, prot::READWRITE) == st::SUCCESS);
    CHECK(seen.calls == 32 && seen.bytes == 0x200000);
    CHECK(k.mem.committed_bytes() == before + 0x200000);
    // Direct reports: out-of-window and empty ranges are ignored.
    k.mem.note_commit(k.mem.window(), 0x10000);
    k.mem.note_commit(base, 0);
    CHECK(seen.calls == 32);
    k.mem.set_commit_hook(nullptr, nullptr);
}
