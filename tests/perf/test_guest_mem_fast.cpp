// SPDX-License-Identifier: GPL-3.0-or-later
// GuestMemFast (src/perf/guest_mem_fast.hpp) must be bit-identical to kshim::GuestMemory for every address class:
// flat window, its edges, the NULL guard, the kernel alias and its edges, and faults. Synthetic data only.
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "../platform/check.hpp"
#include "diag.hpp"
#include "guest_mem.hpp"
#include "guest_mem_fast.hpp"

using ngb::kshim::Diag;
using ngb::kshim::GuestMemory;
using ngb::perf::GuestMemFast;

namespace {

constexpr uint32_t kWindow = 4u << 20, kRam = 2u << 20;

struct Pair {
    Diag diag;
    GuestMemory slow{kWindow, kRam, diag};
    int fast_faults = 0;
    GuestMemFast fast{slow.host_base(), slow.window(), slow.ram(),
                      [](void* u, uint32_t, uint32_t, bool) { ++*static_cast<int*>(u); }, &fast_faults};
    Pair() { diag.sink = [](ngb::kshim::Sev, const std::string&) {}; }
};

std::vector<uint32_t> probe_addresses() {
    std::vector<uint32_t> v;
    const uint32_t a = GuestMemFast::kKernelAlias, g = GuestMemFast::kNullGuard;
    for (uint32_t base : {0u, g, kRam, kWindow, a, a + kRam, 0xFFFFFFF0u})
        for (int d = -9; d <= 9; ++d) v.push_back(base + static_cast<uint32_t>(d));
    std::mt19937 rng(12345);
    for (int i = 0; i < 4000; ++i) v.push_back(rng() % (kWindow + 0x20000));
    for (int i = 0; i < 2000; ++i) v.push_back(a - 0x10000 + rng() % (kRam + 0x20000));
    for (int i = 0; i < 500; ++i) v.push_back(rng());
    return v;
}

}  // namespace

TEST(reads_match_every_address_class) {
    Pair p;
    std::mt19937 rng(7);
    for (uint32_t i = 0; i < kWindow; i += 4) {
        const uint32_t x = rng();
        std::memcpy(p.slow.host_base() + i, &x, 4);
    }
    int mismatches = 0;
    for (uint32_t va : probe_addresses()) {
        mismatches += p.slow.rd8(va) != p.fast.rd8(va);
        mismatches += p.slow.rd16(va) != p.fast.rd16(va);
        mismatches += p.slow.rd32(va) != p.fast.rd32(va);
        mismatches += p.slow.rd64(va) != p.fast.rd64(va);
        for (uint32_t len : {0u, 1u, 4u, 64u, kWindow})
            mismatches += (p.slow.ptr(va, len) != nullptr) != (p.fast.ptr(va, len) != nullptr) ||
                           (p.slow.ptr(va, len) && p.slow.ptr(va, len) != p.fast.ptr(va, len));
    }
    CHECK(mismatches == 0);
}

TEST(writes_match_and_faults_are_reported) {
    Pair a, b;  // a: written through GuestMemory, b: through GuestMemFast
    uint32_t slow_faults_before = a.slow.faults();
    int n = 0;
    for (uint32_t va : probe_addresses()) {
        const uint32_t v = 0x9E3779B9u * ++n;
        a.slow.wr8(va, uint8_t(v)); b.fast.wr8(va, uint8_t(v));
        a.slow.wr16(va + 1, uint16_t(v)); b.fast.wr16(va + 1, uint16_t(v));
        a.slow.wr32(va + 3, v); b.fast.wr32(va + 3, v);
        a.slow.wr64(va + 7, uint64_t(v) * 3); b.fast.wr64(va + 7, uint64_t(v) * 3);
    }
    CHECK(std::memcmp(a.slow.host_base(), b.slow.host_base(), a.slow.window()) == 0);
    // Every fault the shim counts is also seen by the fast path (same address classes).
    CHECK(a.slow.faults() - slow_faults_before == b.fast.faults());
    CHECK(b.fast_faults == static_cast<int>(b.fast.faults()));
    CHECK(b.fast.faults() > 0);
}

TEST(window_access_is_raw_offset) {
    Pair p;
    p.fast.wr32_window(0x12344, 0xCAFEF00Du);
    CHECK(p.slow.rd32(0x12344) == 0xCAFEF00Du);
    CHECK(p.fast.rd32_window(0x12344) == 0xCAFEF00Du);
    CHECK(p.fast.rd32(GuestMemFast::kKernelAlias + 0x12344) == 0xCAFEF00Du);  // alias folds onto RAM
}

TEST(null_guard_and_alias_end_fault) {
    Pair p;
    CHECK(p.fast.rd32(0) == 0);
    CHECK(p.fast.rd32(GuestMemFast::kNullGuard - 2) == 0);
    CHECK(p.fast.rd32(GuestMemFast::kKernelAlias + kRam - 2) == 0);
    CHECK(p.fast.rd32(kWindow - 3) == 0);
    CHECK(p.fast.faults() == 4);
    CHECK(p.fast.ptr(kWindow, 0) != nullptr);  // len 0 at the end is valid, as in GuestMemory
}
