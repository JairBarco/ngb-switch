// SPDX-License-Identifier: GPL-3.0-or-later
// Guest address space window. Recompiled code addresses Xbox memory with 32-bit guest virtual addresses (VAs); the
// shim reads and writes guest structures only through this class, so every access is bounds-checked and
// endian-explicit, and the same code runs on the host (tests, ASan) and on the Switch.
//
// Model (docs/architecture/KERNEL_SHIM.md section 4):
//   [0, window)                  flat guest VA window; guest physical address == VA for the RAM part [0, ram)
//   [0x80000000, 0x80000000+ram) kernel alias of physical RAM (what MmAllocateContiguousMemory returns); same bytes
// Anything else (NULL page included, MMIO such as NV2A at 0xFD000000) is not memory here: an access is a guest fault,
// reported loudly through Diag and answered with zeros. MMIO goes through MmMapIoSpace device hooks instead.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "diag.hpp"

namespace ngb::kshim {

constexpr uint32_t kPageSize = 0x1000;
constexpr uint32_t kAllocGranularity = 0x10000;  // NtAllocateVirtualMemory reservations
constexpr uint32_t kKernelAlias = 0x80000000u;   // contiguous / physical view
constexpr uint32_t kNullGuard = 0x10000;
// The kernel's own PE image on a real Xbox sits at 0x80010000 (physical 0x10000, where our identity model puts the
// title's XBE). Titles read its headers (XAPI looks for the kernel's INIT section), so with an external 4 GiB backing
// this range is separate memory (platform/mem/guest_space.hpp) holding a minimal header (rt_boot), not the alias.
constexpr uint32_t kKernelImage = 0x80010000u, kKernelImageSize = 0x50000u;         // [0, 64 KB) is never mapped (XBE base is 0x10000)

class GuestMemory {
public:
    // window: guest VA span backed by host memory (multiple of 64 KB). ram: physical RAM size (64 MB retail);
    // must be <= window. Both are rounded up to 64 KB. external: caller-owned, zero-filled host memory of at least
    // `window` bytes to use instead of an owned buffer (the reserved 4 GiB guest space, platform/mem/guest_space.hpp,
    // so lifted code reaching host_base() + va for any 32-bit va lands in reserved address space).
    GuestMemory(uint32_t window, uint32_t ram, Diag& diag, uint8_t* external = nullptr);
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    uint32_t window() const { return window_; }
    uint32_t ram() const { return ram_; }

    // Canonical window offset for a guest VA range (the alias folds onto [0, ram)), or false if any byte is outside.
    bool resolve(uint32_t va, uint32_t len, uint32_t& off) const;
    bool valid(uint32_t va, uint32_t len) const { uint32_t o; return resolve(va, len, o); }
    // Host pointer to a guest range or nullptr (and a reported fault). len 0 is valid for any mapped va.
    uint8_t* ptr(uint32_t va, uint32_t len);
    const uint8_t* ptr(uint32_t va, uint32_t len) const;

    // Host pointer for a device (DMA) access at physical address pa, or nullptr; no fault is reported (the device
    // decides). Physical addresses are what MemoryManager::physical hands out: the first 64 KiB through the alias,
    // everything else the canonical window offset. That includes pages above `ram` (a MEM_TOP_DOWN allocation lands
    // near the top of the window), which have no alias but are real backing.
    uint8_t* phys_ptr(uint32_t pa, uint32_t len);

    uint8_t rd8(uint32_t va);
    uint16_t rd16(uint32_t va);
    uint32_t rd32(uint32_t va);
    uint64_t rd64(uint32_t va);
    void wr8(uint32_t va, uint8_t v);
    void wr16(uint32_t va, uint16_t v);
    void wr32(uint32_t va, uint32_t v);
    void wr64(uint32_t va, uint64_t v);
    bool read(uint32_t va, void* dst, uint32_t len);
    bool write(uint32_t va, const void* src, uint32_t len);
    bool fill(uint32_t va, uint8_t byte, uint32_t len);
    bool move(uint32_t dst, uint32_t src, uint32_t len);  // memmove semantics
    // NUL-terminated byte string at va, at most max bytes (fault -> what was read so far, fault reported).
    std::string read_cstr(uint32_t va, uint32_t max = 4096);
    std::u16string read_wstr(uint32_t va, uint32_t max_chars = 4096);

    uint32_t faults() const { return faults_; }
    uint32_t last_fault_va() const { return last_fault_; }

    // Host-side base for the backend/recompiler (host = base + offset). Not used by shim logic.
    uint8_t* host_base() { return base_; }

    // Lazy commit (ADR 0030 item n, docs/perf/MEMORY_BUDGET.md). The memory manager reports every page it commits
    // (MemoryManager::take); the window counts the kCommitGranule granules touched that way and calls the hook once
    // per newly committed granule, so a backend can back the window on demand. An owned backing is already lazy on
    // POSIX hosts (anonymous mapping, pages appear on first touch); on the Switch it is one 2 MiB-aligned heap block
    // (block-mapping friendly; whether Horizon maps it with 2 MiB blocks is unverified, CONSOLE_TEST_CHECKLIST).
    static constexpr uint32_t kCommitGranule = 0x10000;
    using CommitHook = void (*)(void* user, uint32_t off, uint32_t len);
    void set_commit_hook(CommitHook hook, void* user) { hook_ = hook; hook_user_ = user; }
    void note_commit(uint32_t off, uint32_t len);   // canonical window offsets
    uint64_t committed_bytes() const { return uint64_t(committed_granules_) * kCommitGranule; }

private:
    void fault(uint32_t va, uint32_t len, const char* what) const;
    // Host address of a resolved access. With an external 4 GiB backing the alias has its own mapping of the same
    // pages and the window's first 64 KiB are unmapped, so alias accesses go through base_ + va (ADR 0023).
    uint8_t* host(uint32_t va, uint32_t off) const { return base_ + (kernel_image_ && va >= kKernelAlias ? va : off); }
    uint32_t window_, ram_;
    uint8_t* owned_ = nullptr;    // owned backing (null when external)
    std::vector<uint8_t> granules_;  // 1 = committed granule (kCommitGranule)
    uint32_t committed_granules_ = 0;
    CommitHook hook_ = nullptr;
    void* hook_user_ = nullptr;
    uint8_t* base_ = nullptr;
    bool kernel_image_ = false;  // external 4 GiB backing: [kKernelImage, +size) is its own memory
    Diag& diag_;
    mutable uint32_t faults_ = 0, last_fault_ = 0;
};

}  // namespace ngb::kshim
