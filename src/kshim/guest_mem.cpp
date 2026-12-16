// SPDX-License-Identifier: GPL-3.0-or-later
#include "guest_mem.hpp"

#include <cstdlib>
#include <algorithm>
#include <cstring>
#if !defined(__SWITCH__) && (defined(__APPLE__) || defined(__linux__))
#define NGB_GUEST_MEM_MMAP 1
#include <sys/mman.h>
#endif

namespace ngb::kshim {

namespace {
uint32_t round64k(uint32_t v) { return static_cast<uint32_t>((uint64_t(v) + 0xFFFF) & ~uint64_t(0xFFFF)); }

// Zero-filled owned backing. POSIX: an anonymous mapping, committed page by page on first touch (no up-front memset
// of the whole window). Switch: one heap block aligned to 2 MiB so Horizon can use block mappings for it.
uint8_t* alloc_window(uint32_t bytes) {
#if NGB_GUEST_MEM_MMAP
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#else
    constexpr size_t kBig = 2u << 20;
    void* p = std::aligned_alloc(kBig, (size_t(bytes) + kBig - 1) & ~(kBig - 1));
    if (p) std::memset(p, 0, bytes);
    return static_cast<uint8_t*>(p);
#endif
}
void free_window(uint8_t* p, uint32_t bytes) {
    if (!p) return;
#if NGB_GUEST_MEM_MMAP
    munmap(p, bytes);
#else
    (void)bytes;
    std::free(p);
#endif
}
}  // namespace

GuestMemory::GuestMemory(uint32_t window, uint32_t ram, Diag& diag, uint8_t* external)
    : window_(round64k(window)), ram_(round64k(ram)), diag_(diag) {
    if (ram_ > window_) ram_ = window_;
    if (window_ > kKernelAlias) window_ = kKernelAlias;  // the alias must not overlap the window
    if (external) {
        base_ = external;
        kernel_image_ = true;  // caller-owned, zero-filled, at least window_ bytes (platform/mem/guest_space.hpp)
    } else {
        owned_ = alloc_window(window_);
        if (!owned_) {
            diag_.error("guest memory: could not allocate the " + std::to_string(window_ >> 20) + " MiB window");
            std::abort();
        }
        base_ = owned_;
    }
    granules_.assign(window_ / kCommitGranule, 0);
}

GuestMemory::~GuestMemory() { free_window(owned_, window_); }

void GuestMemory::note_commit(uint32_t off, uint32_t len) {
    if (len == 0 || off >= window_) return;
    const uint64_t end = std::min<uint64_t>(uint64_t(off) + len, window_);
    for (uint32_t g = off / kCommitGranule; uint64_t(g) * kCommitGranule < end; ++g) {
        if (granules_[g]) continue;
        granules_[g] = 1;
        ++committed_granules_;
        if (hook_) hook_(hook_user_, g * kCommitGranule, kCommitGranule);
    }
}

bool GuestMemory::resolve(uint32_t va, uint32_t len, uint32_t& off) const {
    const uint64_t end = uint64_t(va) + len;
    if (va >= kNullGuard && end <= window_) { off = va; return true; }
    if (kernel_image_ && va >= kKernelImage && end <= uint64_t(kKernelImage) + kKernelImageSize) { off = va; return true; }
    if (va >= kKernelAlias && end <= uint64_t(kKernelAlias) + ram_) { off = va - kKernelAlias; return true; }
    return false;
}

void GuestMemory::fault(uint32_t va, uint32_t len, const char* what) const {
    ++faults_;
    last_fault_ = va;
    diag_.error(std::string("guest fault: ") + what + " of " + std::to_string(len) + " byte(s) at " + hex32(va) +
                " is outside guest memory");
}

#if defined(NGB_PERF) && NGB_PERF >= 2
// Gate G1 counter (src/recomp_rt/ngb_perf.h): checked-accessor calls, the shim's slow path. Local perf builds only.
extern "C" uint64_t ngb_perf_shim_mem;
uint64_t ngb_perf_shim_mem = 0;
#define NGB_PERF_SHIM_MEM() (++ngb_perf_shim_mem)
#else
#define NGB_PERF_SHIM_MEM() ((void)0)
#endif

uint8_t* GuestMemory::ptr(uint32_t va, uint32_t len) {
    NGB_PERF_SHIM_MEM();
    uint32_t off;
    if (!resolve(va, len, off)) { fault(va, len, "access"); return nullptr; }
    return host(va, off);
}
const uint8_t* GuestMemory::ptr(uint32_t va, uint32_t len) const {
    NGB_PERF_SHIM_MEM();
    uint32_t off;
    if (!resolve(va, len, off)) { fault(va, len, "access"); return nullptr; }
    return host(va, off);
}

uint8_t* GuestMemory::phys_ptr(uint32_t pa, uint32_t len) {
    if (pa < kNullGuard) {
        if (uint64_t(pa) + len > kNullGuard || uint64_t(pa) + len > ram_) return nullptr;
        return host(kKernelAlias + pa, pa);
    }
    if (uint64_t(pa) + len > window_) return nullptr;
    return base_ + pa;
}

// Explicit little-endian composition: correct on any host byte order.
uint8_t GuestMemory::rd8(uint32_t va) { const uint8_t* p = ptr(va, 1); return p ? p[0] : 0; }
uint16_t GuestMemory::rd16(uint32_t va) {
    const uint8_t* p = ptr(va, 2);
    return p ? static_cast<uint16_t>(p[0] | (p[1] << 8)) : 0;
}
uint32_t GuestMemory::rd32(uint32_t va) {
    const uint8_t* p = ptr(va, 4);
    return p ? uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24) : 0;
}
uint64_t GuestMemory::rd64(uint32_t va) {
    if (!valid(va, 8)) { fault(va, 8, "read"); return 0; }
    return uint64_t(rd32(va)) | (uint64_t(rd32(va + 4)) << 32);
}
void GuestMemory::wr8(uint32_t va, uint8_t v) { if (uint8_t* p = ptr(va, 1)) p[0] = v; }
void GuestMemory::wr16(uint32_t va, uint16_t v) {
    if (uint8_t* p = ptr(va, 2)) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
}
void GuestMemory::wr32(uint32_t va, uint32_t v) {
    if (uint8_t* p = ptr(va, 4)) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
}
void GuestMemory::wr64(uint32_t va, uint64_t v) {
    if (!valid(va, 8)) { fault(va, 8, "write"); return; }
    wr32(va, uint32_t(v));
    wr32(va + 4, uint32_t(v >> 32));
}

bool GuestMemory::read(uint32_t va, void* dst, uint32_t len) {
    if (len == 0) return true;
    const uint8_t* p = ptr(va, len);
    if (!p) { std::memset(dst, 0, len); return false; }
    std::memcpy(dst, p, len);
    return true;
}
bool GuestMemory::write(uint32_t va, const void* src, uint32_t len) {
    if (len == 0) return true;
    uint8_t* p = ptr(va, len);
    if (!p) return false;
    std::memcpy(p, src, len);
    return true;
}
bool GuestMemory::fill(uint32_t va, uint8_t byte, uint32_t len) {
    if (len == 0) return true;
    uint8_t* p = ptr(va, len);
    if (!p) return false;
    std::memset(p, byte, len);
    return true;
}
bool GuestMemory::move(uint32_t dst, uint32_t src, uint32_t len) {
    if (len == 0) return true;
    uint8_t* d = ptr(dst, len);
    const uint8_t* s = ptr(src, len);
    if (!d || !s) return false;
    std::memmove(d, s, len);
    return true;
}

std::string GuestMemory::read_cstr(uint32_t va, uint32_t max) {
    std::string s;
    for (uint32_t i = 0; i < max; ++i) {
        uint32_t off;
        if (!resolve(va + i, 1, off)) { fault(va + i, 1, "string read"); break; }
        const char c = static_cast<char>(*host(va + i, off));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

std::u16string GuestMemory::read_wstr(uint32_t va, uint32_t max_chars) {
    std::u16string s;
    for (uint32_t i = 0; i < max_chars; ++i) {
        if (!valid(va + 2 * i, 2)) { fault(va + 2 * i, 2, "string read"); break; }
        const char16_t c = static_cast<char16_t>(rd16(va + 2 * i));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

}  // namespace ngb::kshim
