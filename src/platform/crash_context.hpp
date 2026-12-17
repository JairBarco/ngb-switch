// SPDX-License-Identifier: GPL-3.0-or-later
// What a crash line needs to be read without guessing (rc2 lesson: "CRASH data abort ... at host pc 0x4ccaa67f98"
// could not be symbolized): the build, the guest window's host range (a fault inside it is a guest memory access), and
// the host thread ids of the busy threads. Written once at start-up, read by the CPU exception handler. Header-only
// (inline state) so every module can fill it in without a link change. No game data.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace ngb::platform {

struct CrashContext {
    char build[64] = {};                        // version string, e.g. "ngb-switch 0.9.0-rc3 (abcdef12)"
    std::atomic<uint64_t> guest_base{0};        // host address of guest va 0 (the guest window), 0 = not set
    std::atomic<uint64_t> guest_size{0};        // bytes of host address space the window covers
    std::atomic<uint64_t> guest_tid{0}, render_tid{0}, main_tid{0};   // host thread ids (svcGetThreadId), 0 = unknown
};
inline CrashContext& crash_context() {
    static CrashContext c;
    return c;
}
inline void crash_context_set_build(const char* b) {
    std::snprintf(crash_context().build, sizeof crash_context().build, "%s", b ? b : "");
}

// "guest va 0x..." when addr is inside the guest window, else "host".
inline void classify_address(uint64_t addr, char* out, size_t n) {
    const uint64_t b = crash_context().guest_base.load(std::memory_order_relaxed);
    const uint64_t s = crash_context().guest_size.load(std::memory_order_relaxed);
    if (b && addr >= b && addr - b < s) std::snprintf(out, n, "guest va 0x%08llx", (unsigned long long)(addr - b));
    else std::snprintf(out, n, "host");
}
inline const char* thread_role(uint64_t tid) {
    const CrashContext& c = crash_context();
    if (!tid) return "unknown";
    if (tid == c.guest_tid.load(std::memory_order_relaxed)) return "guest";
    if (tid == c.render_tid.load(std::memory_order_relaxed)) return "render";
    if (tid == c.main_tid.load(std::memory_order_relaxed)) return "presenter";
    return "other";
}
// ARMv8 ESR_EL1 fault status code (DFSC/IFSC, bits 5:0) of a data or instruction abort.
inline const char* fault_status_name(uint32_t esr) {
    const uint32_t fsc = esr & 0x3F;
    if (fsc >= 0x04 && fsc <= 0x07) return "translation fault (unmapped)";
    if (fsc >= 0x09 && fsc <= 0x0B) return "access flag fault";
    if (fsc >= 0x0D && fsc <= 0x0F) return "permission fault";
    if (fsc == 0x21) return "alignment fault";
    if (fsc == 0x10) return "external abort";
    if (fsc >= 0x00 && fsc <= 0x03) return "address size fault";
    return "other fault";
}

}  // namespace ngb::platform
