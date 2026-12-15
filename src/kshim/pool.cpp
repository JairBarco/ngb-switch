// SPDX-License-Identifier: GPL-3.0-or-later
#include "pool.hpp"

namespace ngb::kshim {

namespace {
uint32_t round_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
}  // namespace

std::string Pool::tag_string(uint32_t tag) {
    std::string s;
    for (int i = 0; i < 4; ++i) {
        const char c = static_cast<char>((tag >> (8 * i)) & 0xFF);
        s.push_back(c >= 0x20 && c < 0x7F ? c : '.');
    }
    return s;
}

void Pool::add_free(uint32_t start, uint32_t len) {
    auto it = free_.emplace(start, len).first;
    auto next = std::next(it);
    if (next != free_.end() && it->first + it->second == next->first) {
        it->second += next->second;
        free_.erase(next);
    }
    if (it != free_.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second == it->first) {
            prev->second += it->second;
            free_.erase(it);
        }
    }
}

uint32_t Pool::alloc(uint32_t size, uint32_t tag) {
    if (size > 0x7FFF0000u) return 0;
    const uint32_t total = round_up(kHeader + size + kCanary, kAlign);
    uint32_t start = 0;
    bool large = false;
    if (total > kLarge) {
        start = mm_.alloc_pages(total, MemKind::Pool, prot::READWRITE, "ExAllocatePool");
        if (!start) return 0;
        large = true;
    } else {
        auto it = free_.begin();
        for (; it != free_.end(); ++it)
            if (it->second >= total) break;
        if (it == free_.end()) {
            const uint32_t arena = mm_.alloc_pages(kArena, MemKind::Pool, prot::READWRITE, "pool arena");
            if (!arena) return 0;
            add_free(arena, kArena);
            for (it = free_.begin(); it != free_.end(); ++it)
                if (it->second >= total) break;
            if (it == free_.end()) return 0;
        }
        start = it->first;
        const uint32_t rest = it->second - total;
        free_.erase(it);
        if (rest) add_free(start + total, rest);
    }
    const uint32_t va = start + kHeader;
    const Meta m{size, tag, ++seq_, total, large};
    blocks_[va] = m;
    mem_.wr32(start, kMagic);
    mem_.wr32(start + 4, size);
    mem_.wr32(start + 8, tag);
    mem_.wr32(start + 12, m.seq);
    mem_.fill(va, 0, size);  // determinism; the real pool does not promise zeroed memory
    mem_.fill(va + size, 0xFC, total - kHeader - size);
    in_use_ += size;
    return va;
}

bool Pool::verify(uint32_t va, const Meta& m, const char* when) const {
    GuestMemory& mem = const_cast<GuestMemory&>(mem_);
    const uint32_t start = va - kHeader;
    bool ok = mem.rd32(start) == kMagic && mem.rd32(start + 4) == m.size && mem.rd32(start + 8) == m.tag;
    if (!ok) {
        diag_.error(std::string("pool corruption detected ") + when + ": header of block " + hex32(va) + " (tag '" +
                    tag_string(m.tag) + "') was overwritten (underrun or overrun of the previous block)");
        return false;
    }
    const uint8_t* p = mem.ptr(va + m.size, m.total - kHeader - m.size);
    for (uint32_t i = 0; p && i < m.total - kHeader - m.size; ++i) {
        if (p[i] != 0xFC) {
            diag_.error(std::string("pool overflow detected ") + when + ": block " + hex32(va) + " (" +
                        std::to_string(m.size) + " bytes, tag '" + tag_string(m.tag) + "') was written at +" +
                        std::to_string(m.size + i));
            return false;
        }
    }
    return true;
}

bool Pool::free(uint32_t va) {
    auto it = blocks_.find(va);
    if (it == blocks_.end()) {
        diag_.error("ExFreePool: " + hex32(va) + " is not a live pool block (double free or wrong pointer)");
        return false;
    }
    const Meta m = it->second;
    verify(va, m, "at ExFreePool");
    blocks_.erase(it);
    in_use_ -= m.size;
    const uint32_t start = va - kHeader;
    if (m.large) return mm_.free_pages(start, MemKind::Pool, "ExFreePool");
    mem_.fill(start, MemoryManager::kFreedFill, m.total);
    add_free(start, m.total);
    return true;
}

uint32_t Pool::size_of(uint32_t va) const {
    auto it = blocks_.find(va);
    return it == blocks_.end() ? 0 : it->second.size;
}

std::vector<Pool::Block> Pool::live() const {
    std::vector<Block> v;
    for (const auto& kv : blocks_) v.push_back({kv.first, kv.second.size, kv.second.tag, kv.second.seq});
    return v;
}

size_t Pool::report_leaks(Sev sev) const {
    for (const auto& kv : blocks_)
        diag_.report(sev, "leak: pool block " + hex32(kv.first) + " size " + std::to_string(kv.second.size) +
                              " tag '" + tag_string(kv.second.tag) + "' #" + std::to_string(kv.second.seq));
    return blocks_.size();
}

size_t Pool::check() const {
    size_t bad = 0;
    for (const auto& kv : blocks_)
        if (!verify(kv.first, kv.second, "by Pool::check")) ++bad;
    return bad;
}

}  // namespace ngb::kshim
