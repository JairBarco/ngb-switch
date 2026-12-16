// SPDX-License-Identifier: GPL-3.0-or-later
// Fault-path core on synthetic register contexts: no real fault, runs on any host. Instruction words are from the
// LLVM assembler (see test_a64_ldst.cpp). Device contents are synthetic.
#include "mmio_fault.hpp"

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "../check.hpp"

using namespace ngb::mem;

namespace {

constexpr uint64_t kBase = 0x0000001000000000ull;  // fake host base of the guest window (never dereferenced)
constexpr uint32_t kDev = 0xFD000000u;             // NV2A-like range
constexpr uint32_t kDevSize = 0x1000;

struct FakeDevice {
    uint8_t regs[kDevSize] = {};
    unsigned reads = 0, writes = 0;
    uint32_t last_off = 0;
    unsigned last_size = 0;
    uint64_t last_value = 0;
    bool reject_bytes = false;

    static bool rd(void* u, uint32_t off, unsigned size, uint64_t& v) {
        auto* d = static_cast<FakeDevice*>(u);
        if (d->reject_bytes && size == 1) return false;
        v = 0;
        std::memcpy(&v, d->regs + off, size);
        ++d->reads;
        d->last_off = off;
        d->last_size = size;
        return true;
    }
    static bool wr(void* u, uint32_t off, unsigned size, uint64_t v) {
        auto* d = static_cast<FakeDevice*>(u);
        if (d->reject_bytes && size == 1) return false;
        std::memcpy(d->regs + off, &v, size);
        ++d->writes;
        d->last_off = off;
        d->last_size = size;
        d->last_value = v;
        return true;
    }
    void put32(uint32_t off, uint32_t v) { std::memcpy(regs + off, &v, 4); }
    void put64(uint32_t off, uint64_t v) { std::memcpy(regs + off, &v, 8); }
    uint32_t get32(uint32_t off) const { uint32_t v; std::memcpy(&v, regs + off, 4); return v; }
    uint64_t get64(uint32_t off) const { uint64_t v; std::memcpy(&v, regs + off, 8); return v; }
};

struct Rig {
    FakeDevice dev;
    MmioBus bus;
    GuestWindow win{kBase, 0x100000000ull};
    FaultContext ctx;
    FaultLog log;
    Rig() { bus.add("nv2a-test", kDev, kDevSize, MmioOps{&dev, FakeDevice::rd, FakeDevice::wr}); }
    uint64_t host(uint32_t guest) const { return kBase + guest; }
    FaultResult run(uint32_t insn, uint64_t fault_addr = 0) { return handle_mmio_fault(bus, win, ctx, insn, fault_addr, &log); }
};

}  // namespace

TEST(load_word_clears_upper_and_advances_pc) {
    Rig r;
    r.dev.put32(0x10, 0x89ABCDEF);
    r.ctx.x[0] = 0xFFFFFFFFFFFFFFFFull;
    r.ctx.x[1] = r.host(kDev + 0x10);
    r.ctx.pc = 0x4000;
    CHECK(r.run(0xb9400020, r.host(kDev + 0x10)) == FaultResult::Handled);  // ldr w0, [x1]
    CHECK(r.ctx.x[0] == 0x89ABCDEFull);
    CHECK(r.ctx.pc == 0x4004);
    CHECK(r.dev.last_off == 0x10 && r.dev.last_size == 4);
}

TEST(sign_extending_loads) {
    Rig r;
    r.dev.regs[0] = 0x80;
    r.dev.put32(0x20, 0x00008001);
    r.dev.put32(0x24, 0x80000000);
    r.ctx.x[17] = r.ctx.x[15] = r.host(kDev);
    CHECK(r.run(0x39800230) == FaultResult::Handled);  // ldrsb x16, [x17]
    CHECK(r.ctx.x[16] == 0xFFFFFFFFFFFFFF80ull);
    CHECK(r.run(0x39c001ee) == FaultResult::Handled);  // ldrsb w14, [x15]
    CHECK(r.ctx.x[14] == 0x00000000FFFFFF80ull);
    r.ctx.x[19] = r.host(kDev + 0x20);
    CHECK(r.run(0x79c00272) == FaultResult::Handled);  // ldrsh w18, [x19]
    CHECK(r.ctx.x[18] == 0x00000000FFFF8001ull);
    r.ctx.x[23] = r.host(kDev + 0x20);
    CHECK(r.run(0xb98006f6) == FaultResult::Handled);  // ldrsw x22, [x23, #4]
    CHECK(r.ctx.x[22] == 0xFFFFFFFF80000000ull);
}

TEST(stores_write_only_their_width) {
    Rig r;
    r.dev.put32(0x100, 0xAAAAAAAA);
    r.ctx.x[7] = 0x11223344;
    r.ctx.x[8] = r.host(kDev + 0xFF);
    CHECK(r.run(0x39000507) == FaultResult::Handled);  // strb w7, [x8, #1]
    CHECK(r.dev.get32(0x100) == 0xAAAAAA44u);
    CHECK(r.dev.last_size == 1 && r.dev.last_value == 0x44);
    r.ctx.x[5] = 0xDEADBEEFCAFEF00Dull;
    r.ctx.x[6] = r.host(kDev);
    CHECK(r.run(0xb90ffcc5) == FaultResult::Handled);  // str w5, [x6, #4092]
    CHECK(r.dev.get32(0xFFC) == 0xCAFEF00Du);
    r.ctx.x[1] = r.host(kDev + 0x100);
    CHECK(r.run(0xb900003f) == FaultResult::Handled);  // str wzr, [x1]
    CHECK(r.dev.get32(0x100) == 0);
}

TEST(pre_and_post_index_writeback) {
    Rig r;
    r.dev.put32(0x40, 7);
    r.ctx.x[1] = r.host(kDev + 0x40);
    CHECK(r.run(0xb8404420) == FaultResult::Handled);  // ldr w0, [x1], #4
    CHECK(r.ctx.x[0] == 7 && r.ctx.x[1] == r.host(kDev + 0x44));
    CHECK(r.dev.last_off == 0x40);
    r.dev.put64(0x30, 0x0123456789ABCDEFull);
    r.ctx.x[5] = r.host(kDev + 0x40);
    CHECK(r.run(0xf85f0ca4) == FaultResult::Handled);  // ldr x4, [x5, #-16]!
    CHECK(r.ctx.x[4] == 0x0123456789ABCDEFull && r.ctx.x[5] == r.host(kDev + 0x30));
    r.ctx.sp = r.host(kDev + 0x208);
    r.ctx.x[6] = 0x55;
    CHECK(r.run(0xb81f8fe6) == FaultResult::Handled);  // str w6, [sp, #-8]!
    CHECK(r.ctx.sp == r.host(kDev + 0x200) && r.dev.get32(0x200) == 0x55);
}

TEST(register_offset_b2_form) {
    // ADR 0009 B2: recompiled code addresses guest memory as [xbase, wN, uxtw]; the upper half of xN is ignored.
    Rig r;
    r.dev.put32(0x100, 0xFEEDF00D);
    r.ctx.x[1] = kBase;
    r.ctx.x[2] = 0xDEAD0000FD000100ull;
    CHECK(r.run(0xb8624820) == FaultResult::Handled);  // ldr w0, [x1, w2, uxtw]
    CHECK(r.ctx.x[0] == 0xFEEDF00Du);
    r.ctx.x[2] = (kDev + 0x200) / 4;
    r.dev.put32(0x200, 42);
    CHECK(r.run(0xb8625820) == FaultResult::Handled);  // ldr w0, [x1, w2, uxtw #2]
    CHECK(r.ctx.x[0] == 42);
    r.dev.put32(0x1FC, 0x0000BEEF);
    r.ctx.x[1] = r.host(kDev + 0x200);
    r.ctx.x[2] = 0xFFFFFFFEull;                       // w2 = -2, sxtw #1 -> -4
    CHECK(r.run(0x7862d820) == FaultResult::Handled);  // ldrh w0, [x1, w2, sxtw #1]
    CHECK(r.ctx.x[0] == 0xBEEF && r.dev.last_off == 0x1FC);
}

TEST(pairs) {
    Rig r;
    r.dev.put64(0x10, 0x1111111111111111ull);
    r.dev.put64(0x18, 0x2222222222222222ull);
    r.ctx.x[2] = r.host(kDev);
    CHECK(r.run(0xa9c10440) == FaultResult::Handled);  // ldp x0, x1, [x2, #16]!
    CHECK(r.ctx.x[0] == 0x1111111111111111ull && r.ctx.x[1] == 0x2222222222222222ull);
    CHECK(r.ctx.x[2] == r.host(kDev + 0x10));
    r.dev.put32(0x38, 0xFFFFFFFF);
    r.dev.put32(0x3C, 0x7FFFFFFF);
    r.ctx.x[10] = r.host(kDev + 0x40);
    CHECK(r.run(0x697f2548) == FaultResult::Handled);  // ldpsw x8, x9, [x10, #-8]
    CHECK(r.ctx.x[8] == 0xFFFFFFFFFFFFFFFFull && r.ctx.x[9] == 0x7FFFFFFFull);
    r.ctx.x[11] = 0xABCD;
    r.ctx.x[12] = r.host(kDev);
    r.dev.put64(0xFC, ~0ull);
    CHECK(r.run(0x291ffd8b) == FaultResult::Handled);  // stp w11, wzr, [x12, #252]
    CHECK(r.dev.get32(0xFC) == 0xABCD && r.dev.get32(0x100) == 0);
    r.ctx.sp = r.host(kDev + 0x320);
    r.ctx.x[3] = 3;
    r.ctx.x[4] = 4;
    CHECK(r.run(0xa9be13e3) == FaultResult::Handled);  // stp x3, x4, [sp, #-32]!
    CHECK(r.ctx.sp == r.host(kDev + 0x300) && r.dev.get64(0x300) == 3 && r.dev.get64(0x308) == 4);
}

TEST(simd_scalar_and_q) {
    Rig r;
    r.dev.put32(0x0, 0x3F800000);  // 1.0f
    r.ctx.v[0] = {~0ull, ~0ull};
    r.ctx.x[1] = r.host(kDev);
    CHECK(r.run(0xbd400020) == FaultResult::Handled);  // ldr s0, [x1]
    CHECK(r.ctx.v[0].lo == 0x3F800000u && r.ctx.v[0].hi == 0);
    r.dev.put64(0x20, 0xAAAAAAAAAAAAAAAAull);
    r.dev.put64(0x28, 0xBBBBBBBBBBBBBBBBull);
    r.ctx.x[5] = r.host(kDev);
    const unsigned reads_before = r.dev.reads;
    CHECK(r.run(0x3dc008a4) == FaultResult::Handled);  // ldr q4, [x5, #32]
    CHECK(r.ctx.v[4].lo == 0xAAAAAAAAAAAAAAAAull && r.ctx.v[4].hi == 0xBBBBBBBBBBBBBBBBull);
    CHECK(r.dev.reads - reads_before == 2);  // split into two 8-byte device reads
    r.ctx.v[6] = {0x0102030405060708ull, 0x1112131415161718ull};
    r.ctx.x[7] = r.host(kDev + 0x400);
    CHECK(r.run(0x3c8104e6) == FaultResult::Handled);  // str q6, [x7], #16
    CHECK(r.dev.get64(0x400) == 0x0102030405060708ull && r.dev.get64(0x408) == 0x1112131415161718ull);
    CHECK(r.ctx.x[7] == r.host(kDev + 0x410));
    r.ctx.x[8] = r.host(kDev + 0x3E0);
    CHECK(r.run(0xad411d06) == FaultResult::Handled);  // ldp q6, q7, [x8, #32]
    CHECK(r.ctx.v[6].lo == 0x0102030405060708ull && r.ctx.v[7].lo == 0);
}

TEST(acquire_release) {
    Rig r;
    r.dev.put64(0x80, 0x8877665544332211ull);
    r.ctx.x[3] = r.host(kDev + 0x80);
    CHECK(r.run(0xc8dffc62) == FaultResult::Handled);  // ldar x2, [x3]
    CHECK(r.ctx.x[2] == 0x8877665544332211ull);
    r.ctx.x[8] = 0x99;
    r.ctx.x[9] = r.host(kDev + 0x90);
    CHECK(r.run(0x889ffd28) == FaultResult::Handled);  // stlr w8, [x9]
    CHECK(r.dev.get32(0x90) == 0x99);
}

TEST(window_smaller_than_access) {
    Rig r;
    for (uint64_t sz : {0ull, 1ull, 3ull, 8ull, 15ull}) {
        r.win.size = sz;  // smaller than the 16-byte ldp q access: must not underflow into a huge bound
        r.ctx.x[8] = r.host(0);
        FaultContext before = r.ctx;
        CHECK(r.run(0xad411d06) == FaultResult::OutsideWindow);  // ldp q6, q7, [x8, #32] (32 bytes)
        CHECK(std::memcmp(&before, &r.ctx, sizeof before) == 0);
    }
}

TEST(failures_leave_context_unchanged) {
    Rig r;
    r.ctx.x[1] = r.host(kDev);
    r.ctx.pc = 0x1000;
    FaultContext before = r.ctx;
    CHECK(r.run(0x885f7c20) == FaultResult::Undecodable);  // ldxr w0, [x1]
    CHECK(std::memcmp(&before, &r.ctx, sizeof before) == 0);

    r.ctx.x[1] = kBase - 4;  // below the window
    before = r.ctx;
    CHECK(r.run(0xb9400020) == FaultResult::OutsideWindow);
    CHECK(std::memcmp(&before, &r.ctx, sizeof before) == 0);
    r.ctx.x[1] = kBase + 0xFFFFFFFEull;  // straddles the window end
    CHECK(r.run(0xb9400020) == FaultResult::OutsideWindow);

    r.ctx.x[1] = r.host(kDev);
    CHECK(r.run(0xb9400020, r.host(kDev + 8)) == FaultResult::AddressMismatch);
    CHECK(r.run(0xb9400020, r.host(kDev + 3)) == FaultResult::Handled);  // inside the access is fine

    r.ctx.x[1] = r.host(0x00100000);  // ordinary guest RAM page: not a device
    before = r.ctx;
    CHECK(r.run(0xb9400020) == FaultResult::NotMmio);
    CHECK(std::memcmp(&before, &r.ctx, sizeof before) == 0);

    r.ctx.x[2] = r.host(kDev + kDevSize - 8);  // ldp x0, x1, [x2, #16]! runs past the device end
    CHECK(r.run(0xa9c10440) == FaultResult::NotMmio);

    r.dev.reject_bytes = true;
    r.ctx.x[12] = r.host(kDev);
    r.ctx.x[11] = 0x1234;
    before = r.ctx;
    CHECK(r.run(0x397ffd8b) == FaultResult::DeviceRejected);  // ldrb w11, [x12, #4095]
    CHECK(std::memcmp(&before, &r.ctx, sizeof before) == 0);
    CHECK(r.bus.stats(0).rejected == 1);
}

TEST(fault_log_ring) {
    Rig r;
    r.ctx.x[1] = r.host(kDev);
    for (unsigned i = 0; i < FaultLog::kEntries + 5; ++i) {
        r.ctx.pc = 0x10000 + 4 * i;  // set each time: a handled fault advances pc
        r.run(0xb9400020);
    }
    CHECK(r.log.total() == FaultLog::kEntries + 5);
    FaultRecord rec[FaultLog::kEntries + 8];
    const unsigned n = r.log.snapshot(rec, FaultLog::kEntries + 8);
    CHECK(n == FaultLog::kEntries);
    CHECK(rec[0].pc == 0x10000 + 4 * (FaultLog::kEntries + 4));  // newest first
    CHECK(rec[0].guest_addr == kDev && rec[0].size == 4 && rec[0].write == 0 && rec[0].insn == 0xb9400020);
    CHECK(rec[n - 1].pc == 0x10000 + 4 * 5);
    r.ctx.x[1] = r.host(0x1000);
    r.run(0xb9400020);
    CHECK(r.log.snapshot(rec, 1) == 1 && rec[0].result == FaultResult::NotMmio);
}

TEST(fault_log_sites) {
    Rig r;
    r.ctx.x[1] = r.host(kDev);
    for (unsigned i = 0; i < 10; ++i) {
        r.ctx.pc = 0x20000 + 4 * (i % 3);  // three sites: 4, 3 and 3 faults
        r.run(0xb9400020);
    }
    FaultSite s[8];
    const unsigned n = r.log.sites(s, 8);
    CHECK(n == 3);
    uint64_t sum = 0;
    for (unsigned i = 0; i < n; ++i) {
        CHECK(s[i].pc >= 0x20000 && s[i].pc <= 0x20008 && s[i].guest_addr == kDev && s[i].write == 0);
        CHECK(s[i].count == (s[i].pc == 0x20000 ? 4u : 3u));
        sum += s[i].count;
    }
    CHECK(sum == 10 && r.log.sites_dropped() == 0);
    // A full table counts further pcs as dropped instead of losing them silently.
    FaultLog log;
    for (unsigned i = 0; i < FaultLog::kSites + 7; ++i) log.record(FaultRecord{0x40000ull + 4 * i, kDev, 0, 4, 0, FaultResult::Handled});
    CHECK(log.sites_dropped() == 7);
    CHECK(log.total() == FaultLog::kSites + 7);
}

TEST(bus_registration_rules) {
    MmioBus bus;
    FakeDevice d;
    const MmioOps ops{&d, FakeDevice::rd, FakeDevice::wr};
    CHECK(bus.add("a", 0xFD000000u, 0x1000000, ops));
    CHECK(!bus.add("overlap", 0xFDFFF000u, 0x2000, ops));
    CHECK(!bus.add("inside", 0xFD001000u, 0x10, ops));
    CHECK(!bus.add("zero", 0xFE000000u, 0, ops));
    CHECK(!bus.add("wrap", 0xFFFFF000u, 0x2000, ops));
    CHECK(!bus.add("no-ops", 0xFE000000u, 0x1000, MmioOps{}));
    CHECK(bus.add("b", 0xFE800000u, 0x1000, ops));
    CHECK(bus.add("top", 0xFFFFF000u, 0x1000, ops));  // ends exactly at 4 GB
    CHECK(bus.devices() == 3);
    CHECK(bus.find(0xFD000000u, 4) == 0 && bus.find(0xFE800FFCu, 4) == 1 && bus.find(0xFE800FFEu, 4) == -1);
    CHECK(bus.find(0xFFFFFFFCu, 4) == 2);
    uint64_t v;
    CHECK(!bus.read(0x1000, 4, v));
    CHECK(bus.unmapped() == 1);
    CHECK(!bus.read(0xFD000000u, 3, v));  // odd width never reaches a device
    for (unsigned i = 3; i < MmioBus::kMaxDevices; ++i) CHECK(bus.add("fill", 0x10000000u + i * 0x1000, 0x1000, ops));
    CHECK(!bus.add("full", 0x20000000u, 0x1000, ops));
}

TEST(slot_pool_basics) {
    ExceptionSlotPool pool(4, 1000);
    CHECK(pool.slots() == 4 && pool.stack_bytes() == 1008);
    ExceptionSlotPool::Slot* s[5];
    for (int i = 0; i < 4; ++i) {
        s[i] = pool.acquire();
        CHECK(s[i] != nullptr);
        CHECK((reinterpret_cast<uintptr_t>(s[i]->stack) & 15) == 0);
    }
    s[4] = pool.acquire();
    CHECK(s[4] == nullptr && pool.exhausted() == 1);
    CHECK(pool.in_use() == 4 && pool.peak() == 4);
    pool.release(s[2]);
    CHECK(pool.in_use() == 3);
    pool.release(s[2]);  // double release
    CHECK(pool.bad_releases() == 1);
    ExceptionSlotPool other(1, 64);
    pool.release(other.acquire());  // foreign slot
    CHECK(pool.bad_releases() == 2);
    ExceptionSlotPool::Slot* again = pool.acquire();
    CHECK(again == s[2]);
    for (int i = 0; i < 4; ++i) pool.release(s[i]);
    CHECK(pool.in_use() == 0);
    ExceptionSlotPool big(200, 16);
    CHECK(big.slots() == ExceptionSlotPool::kMaxSlots);
    for (unsigned i = 0; i < ExceptionSlotPool::kMaxSlots; ++i) CHECK(big.acquire() != nullptr);
    CHECK(big.acquire() == nullptr);
}

TEST(slot_pool_concurrent) {
    // Each thread marks its slot and checks nobody else holds it at the same time.
    ExceptionSlotPool pool(4, 256);
    std::atomic<int> collisions{0}, nulls{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < 20000; ++i) {
                ExceptionSlotPool::Slot* s = pool.acquire();
                if (!s) { nulls.fetch_add(1); continue; }
                s->ctx.x[0] = uint64_t(t + 1);
                s->stack[0] = uint8_t(t + 1);
                if (s->ctx.x[0] != uint64_t(t + 1) || s->stack[0] != uint8_t(t + 1)) collisions.fetch_add(1);
                pool.release(s);
            }
        });
    }
    for (auto& th : ts) th.join();
    CHECK(collisions.load() == 0);
    CHECK(nulls.load() == 0);  // 4 threads, 4 slots: never exhausted
    CHECK(pool.in_use() == 0 && pool.bad_releases() == 0 && pool.peak() <= 4);
}
