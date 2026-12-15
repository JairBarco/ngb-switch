// SPDX-License-Identifier: GPL-3.0-or-later
// Executive pool: ExAllocatePool, ExAllocatePoolWithTag, ExFreePool, ExQueryPoolBlockSize, overrun/double-free
// detection, leak reports, large blocks and reuse.
#include "kshim_test.hpp"

using namespace kt;

TEST(ExAllocatePool_basics) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.ExAllocatePool(100);
    CHECK(a != 0 && a % Pool::kAlign == 0);
    CHECK(k.ExQueryPoolBlockSize(a) == 100);
    for (uint32_t i = 0; i < 100; ++i) CHECK(k.mem.rd8(a + i) == 0);
    k.mem.fill(a, 0x11, 100);
    const uint32_t b = k.ExAllocatePool(1);
    CHECK(b != a && (b >= a + 100 || b + 1 <= a));
    k.ExFreePool(a);
    k.ExFreePool(b);
    CHECK(k.ExQueryPoolBlockSize(a) == 0);
    CHECK(k.pool.check() == 0);
}

TEST(ExAllocatePoolWithTag_tags_and_leaks) {
    Env e;
    Kernel& k = e.k;
    const size_t base = k.pool.live().size();
    const uint32_t a = k.ExAllocatePoolWithTag(64, 0x74736554);  // "Test"
    CHECK(a != 0);
    CHECK(k.pool.live().size() == base + 1);
    CHECK(k.pool.report_leaks() == base + 1);
    CHECK(e.saw("tag 'Test'"));
    k.ExFreePool(a);
    CHECK(k.pool.live().size() == base);
    CHECK(Pool::tag_string(0x00414243) == "CBA.");
}

TEST(ExFreePool_detects_overrun_and_double_free) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.ExAllocatePoolWithTag(20, 0x6E75724F);  // "Orun"
    k.mem.wr8(a + 20, 0xEE);  // first byte past the block
    CHECK(k.pool.check() == 1);
    k.ExFreePool(a);
    CHECK(e.saw("pool overflow detected at ExFreePool"));
    CHECK(e.saw("tag 'Orun'"));
    k.ExFreePool(a);
    CHECK(e.saw("not a live pool block (double free or wrong pointer)"));
    k.ExFreePool(0x00123456);
    CHECK(k.diag.count(Sev::Fatal) == 0);  // corruption is loud (Error) but not fatal
}

TEST(pool_header_underrun_detected) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.ExAllocatePool(32);
    k.mem.wr32(a - Pool::kHeader, 0);  // clobber the magic (underrun of this block / overrun of the previous one)
    CHECK(k.pool.check() == 1);
    CHECK(e.saw("header of block"));
}

TEST(pool_large_blocks_use_pages) {
    Env e;
    Kernel& k = e.k;
    const uint32_t before = k.mm.committed_pages();
    const uint32_t a = k.ExAllocatePool(0x20000);
    CHECK(a != 0);
    CHECK(k.ExQueryPoolBlockSize(a) == 0x20000);
    CHECK(k.mm.committed_pages() >= before + 0x20000 / kPageSize);
    k.ExFreePool(a);
    CHECK(k.mm.committed_pages() == before);
}

TEST(pool_reuses_and_coalesces_freed_blocks) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = k.ExAllocatePool(100), b = k.ExAllocatePool(100), c = k.ExAllocatePool(100);
    k.ExFreePool(a);
    k.ExFreePool(b);
    const uint32_t d = k.ExAllocatePool(200);  // fits in the coalesced a+b hole
    CHECK(d == a);
    k.ExFreePool(c);
    k.ExFreePool(d);
    CHECK(k.pool.check() == 0);
}

TEST(pool_exhaustion_reports) {
    KernelConfig c = small_config();
    c.window = 4u << 20;
    c.ram = 2u << 20;
    Env e(c);
    Kernel& k = e.k;
    std::vector<uint32_t> v;
    for (int i = 0; i < 1000; ++i) {
        const uint32_t p = k.ExAllocatePool(0x4000);
        if (!p) break;
        v.push_back(p);
    }
    CHECK(v.size() < 1000);
    CHECK(e.saw("out of pool memory"));
    for (uint32_t p : v) k.ExFreePool(p);
    CHECK(k.pool.check() == 0);
}
