// SPDX-License-Identifier: GPL-3.0-or-later
// Shared fixture for the kernel shim tests: a small guest window, an in-memory VFS, the scheduler stub, a recorder
// for fatal errors, and helpers that build guest structures (strings, OBJECT_ATTRIBUTES, stacks). All synthetic.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../platform/check.hpp"
#include "binding.hpp"
#include "kernel.hpp"
#include "sched_stub.hpp"

namespace kt {
using namespace ngb::kshim;

inline KernelConfig small_config() {
    KernelConfig c;
    c.window = 16u << 20;
    c.ram = 8u << 20;
    c.roots.root = "sd";
    c.roots.title_id = "4E470001";
    return c;
}

struct Env {
    MemVfs vfs;
    SchedStub sched;
    Kernel k;
    std::vector<std::string> fatals;
    uint32_t scratch = 0, used = 0;
    static constexpr uint32_t kScratch = 0x40000;

    // `async`: the scheduler stub supports deferred work and user APCs before the kernel is built, so overlapped
    // reads run on the I/O worker (file_io.cpp).
    static SchedStub& prep(SchedStub& s, bool async) {
        s.defer_supported = s.apc_supported = async;
        return s;
    }
    explicit Env(const KernelConfig& c = small_config(), bool async = false) : k(c, vfs, prep(sched, async)) {
        k.diag.sink = [](Sev, const std::string&) {};  // quiet; tests inspect k.diag.recent()
        k.diag.min_sev = Sev::Debug;
        k.diag.keep = 4096;
        k.diag.on_fatal = [this](const std::string& m) { fatals.push_back(m); };
        scratch = k.mm.alloc_pages(kScratch, MemKind::System, prot::READWRITE, "test scratch");
    }
    // Bump allocator for guest test buffers (16-byte aligned, zeroed).
    uint32_t buf(uint32_t size) {
        used = (used + 15) & ~15u;
        const uint32_t va = scratch + used;
        used += size;
        if (used > kScratch) { std::printf("test scratch exhausted\n"); std::abort(); }
        k.mem.fill(va, 0, size);
        return va;
    }
    uint32_t cstr(const std::string& s) {
        const uint32_t va = buf(static_cast<uint32_t>(s.size() + 1));
        k.mem.write(va, s.data(), static_cast<uint32_t>(s.size()));
        return va;
    }
    uint32_t wstr(const std::u16string& s) {
        const uint32_t va = buf(static_cast<uint32_t>(s.size() * 2 + 2));
        for (size_t i = 0; i < s.size(); ++i) k.mem.wr16(va + 2 * static_cast<uint32_t>(i), s[i]);
        return va;
    }
    // ANSI_STRING pointing at a fresh copy of s (MaximumLength = len + extra).
    uint32_t ansi(const std::string& s, uint16_t extra = 1) {
        const uint32_t b = buf(static_cast<uint32_t>(s.size() + extra));
        k.mem.write(b, s.data(), static_cast<uint32_t>(s.size()));
        const uint32_t va = buf(8);
        k.mem.wr16(va, static_cast<uint16_t>(s.size()));
        k.mem.wr16(va + 2, static_cast<uint16_t>(s.size() + extra));
        k.mem.wr32(va + 4, b);
        return va;
    }
    uint32_t unicode(const std::u16string& s, uint16_t extra_bytes = 2) {
        const uint32_t b = buf(static_cast<uint32_t>(s.size() * 2 + extra_bytes));
        for (size_t i = 0; i < s.size(); ++i) k.mem.wr16(b + 2 * static_cast<uint32_t>(i), s[i]);
        const uint32_t va = buf(8);
        k.mem.wr16(va, static_cast<uint16_t>(s.size() * 2));
        k.mem.wr16(va + 2, static_cast<uint16_t>(s.size() * 2 + extra_bytes));
        k.mem.wr32(va + 4, b);
        return va;
    }
    uint32_t empty_string(uint16_t max) {  // counted string with an empty buffer of `max` bytes
        const uint32_t b = buf(max);
        const uint32_t va = buf(8);
        k.mem.wr16(va, 0);
        k.mem.wr16(va + 2, max);
        k.mem.wr32(va + 4, b);
        return va;
    }
    uint32_t oa(const std::string& name, uint32_t root = 0) {
        const uint32_t va = buf(12);
        k.mem.wr32(va, root);
        k.mem.wr32(va + 4, ansi(name));
        k.mem.wr32(va + 8, 0x40);  // OBJ_CASE_INSENSITIVE
        return va;
    }
    std::string ansi_text(uint32_t va) { return k.read_ansi(va); }
    // A guest stack with the given argument slots; returns regs with esp at the (fake) return address.
    CpuRegs stack(const std::vector<uint32_t>& slots, uint32_t ecx = 0, uint32_t edx = 0) {
        const uint32_t top = buf(0x400) + 0x400;
        uint32_t esp = top - 4 * static_cast<uint32_t>(slots.size() + 1);
        k.mem.wr32(esp, 0x00012345);  // return address
        for (size_t i = 0; i < slots.size(); ++i) k.mem.wr32(esp + 4 + 4 * static_cast<uint32_t>(i), slots[i]);
        CpuRegs r;
        r.esp = esp;
        r.ecx = ecx;
        r.edx = edx;
        return r;
    }
    bool saw(const std::string& s) const { return k.diag.saw(s); }
};

}  // namespace kt
