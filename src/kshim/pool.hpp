// SPDX-License-Identifier: GPL-3.0-or-later
// Executive pool (ExAllocatePool / ExAllocatePoolWithTag / ExFreePool / ExQueryPoolBlockSize) on top of the page
// allocator. Blocks live in guest memory with a 16-byte header and an 8-byte trailing canary, so buffer overruns
// and double frees are caught at ExFreePool or Pool::check() and reported with the block's tag.
#pragma once
#include <cstdint>
#include <map>
#include <vector>

#include "diag.hpp"
#include "guest_mem.hpp"
#include "mm.hpp"

namespace ngb::kshim {

class Pool {
public:
    Pool(GuestMemory& mem, MemoryManager& mm, Diag& diag) : mem_(mem), mm_(mm), diag_(diag) {}

    static constexpr uint32_t kHeader = 16, kCanary = 8, kAlign = 16;
    static constexpr uint32_t kArena = 0x10000;          // arenas are taken from the page allocator 64 KB at a time
    static constexpr uint32_t kLarge = 0x8000;           // larger blocks get their own pages
    static constexpr uint32_t kMagic = 0x5048534B;       // "KSHP"
    static constexpr uint32_t kDefaultTag = 0x656E6F4E;  // "None", the tag ExAllocatePool uses (NT convention)

    uint32_t alloc(uint32_t size, uint32_t tag);  // 0 on failure (size 0 gets a minimal block)
    bool free(uint32_t va);                       // false + loud error on a bad pointer, double free or overrun
    uint32_t size_of(uint32_t va) const;          // ExQueryPoolBlockSize: requested size, 0 if not a live block

    struct Block { uint32_t va, size, tag, seq; };
    std::vector<Block> live() const;
    size_t report_leaks(Sev sev = Sev::Warn) const;
    size_t check() const;
    uint32_t bytes_in_use() const { return in_use_; }

    static std::string tag_string(uint32_t tag);

private:
    struct Meta { uint32_t size, tag, seq, total; bool large; };
    bool verify(uint32_t va, const Meta& m, const char* when) const;
    void add_free(uint32_t start, uint32_t len);

    GuestMemory& mem_;
    MemoryManager& mm_;
    Diag& diag_;
    std::map<uint32_t, Meta> blocks_;     // by user VA
    std::map<uint32_t, uint32_t> free_;   // start -> length (block starts, header included)
    uint32_t seq_ = 0, in_use_ = 0;
};

}  // namespace ngb::kshim
