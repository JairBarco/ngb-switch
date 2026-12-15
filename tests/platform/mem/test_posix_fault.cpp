// SPDX-License-Identifier: GPL-3.0-or-later
// End-to-end MMIO fault path on a real CPU (arm64 Linux/macOS): reserve a 4 GB guest window with no access, make a
// small RAM part readable, register a synthetic device at 0xFD000000, then run real loads and stores (inline asm,
// so the exact instruction is known) against the device pages. Each access faults, the handler decodes and
// emulates it, and execution resumes after it. On other hosts the test reports a skip.
#include "posix_fault_host.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define HAVE_REAL 1
#endif

#include "../check.hpp"

// Let our handler see SIGSEGV/SIGBUS under AddressSanitizer.
extern "C" const char* __asan_default_options() { return "handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1"; }

using namespace ngb::mem;

#if HAVE_REAL
namespace {

constexpr uint64_t kWindow = 0x100000000ull;
constexpr uint32_t kRam = 0x00100000;   // first 1 MB is plain RAM (no faults)
constexpr uint32_t kDev = 0xFD000000u;  // synthetic NV2A-like device; its pages stay inaccessible
constexpr uint32_t kDevSize = 0x10000;
constexpr uint32_t kCounter = 0x100;    // reading this register returns and increments a counter

struct Device {
    uint8_t regs[kDevSize] = {};
    std::atomic<uint64_t> counter{0};
    static bool rd(void* u, uint32_t off, unsigned size, uint64_t& v) {
        auto* d = static_cast<Device*>(u);
        if (off == kCounter && size == 4) { v = d->counter.fetch_add(1) + 1; return true; }
        v = 0;
        std::memcpy(&v, d->regs + off, size);
        return true;
    }
    static bool wr(void* u, uint32_t off, unsigned size, uint64_t v) {
        std::memcpy(static_cast<Device*>(u)->regs + off, &v, size);
        return true;
    }
};

struct World {
    uint8_t* base = nullptr;
    Device dev;
    MmioBus bus;
    ExceptionSlotPool pool{8, 16 * 1024};
    FaultLog log;
    bool ok = false;

    World() {
        void* p = mmap(nullptr, kWindow, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return;
        base = static_cast<uint8_t*>(p);
        if (mprotect(base, kRam, PROT_READ | PROT_WRITE) != 0) return;
        if (!bus.add("test-dev", kDev, kDevSize, MmioOps{&dev, Device::rd, Device::wr})) return;
        ok = posix::install(&bus, GuestWindow{reinterpret_cast<uint64_t>(base), kWindow}, &pool, &log);
    }
    ~World() {
        posix::uninstall();
        if (base) munmap(base, kWindow);
    }
    uint8_t* at(uint32_t guest) const { return base + guest; }
    void put32(uint32_t off, uint32_t v) { std::memcpy(dev.regs + off, &v, 4); }
    uint32_t get32(uint32_t off) const { uint32_t v; std::memcpy(&v, dev.regs + off, 4); return v; }
    uint64_t get64(uint32_t off) const { uint64_t v; std::memcpy(&v, dev.regs + off, 8); return v; }
};

World& world() {
    static World w;
    return w;
}

typedef uint64_t v2u64 __attribute__((vector_size(16)));

}  // namespace

TEST(window_reserved_and_handler_installed) {
    World& w = world();
    CHECK(w.ok);
    w.at(0x1000)[0] = 0x5A;  // RAM part is ordinary memory: no fault
    CHECK(w.at(0x1000)[0] == 0x5A);
    CHECK(posix::handled_count() == 0);
}

TEST(real_word_load_and_store) {
    World& w = world();
    w.put32(0x10, 0xCAFEBABE);
    uint8_t* p = w.at(kDev + 0x10);
    uint32_t v = 0;
    asm volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    CHECK(v == 0xCAFEBABE);
    const uint32_t val = 0x12345678;
    asm volatile("str %w0, [%1, #4]" : : "r"(val), "r"(p) : "memory");
    CHECK(w.get32(0x14) == 0x12345678);
    int64_t s = 0;
    w.put32(0x20, 0x0000FFFE);
    uint8_t* q = w.at(kDev + 0x20);
    asm volatile("ldrsh %x0, [%1]" : "=r"(s) : "r"(q) : "memory");
    CHECK(s == -2);
    CHECK(posix::last_result() == FaultResult::Handled);
}

TEST(real_b2_register_offset) {
    World& w = world();
    w.put32(0x200, 0x600DF00D);
    uint32_t v = 0;
    const uint32_t guest = kDev + 0x200;
    asm volatile("ldr %w0, [%1, %w2, uxtw]" : "=r"(v) : "r"(w.base), "r"(guest) : "memory");
    CHECK(v == 0x600DF00D);
}

TEST(real_writeback_and_pairs) {
    World& w = world();
    for (uint32_t i = 0; i < 16; ++i) w.dev.regs[0x300 + i] = uint8_t(0xA0 + i);
    uint8_t* p = w.at(kDev + 0x300);
    uint32_t b = 0;
    asm volatile("ldrb %w0, [%1], #1" : "=&r"(b), "+r"(p) : : "memory");
    CHECK(b == 0xA0 && p == w.at(kDev + 0x301));
    uint64_t x0 = 0, x1 = 0;
    uint8_t* q = w.at(kDev + 0x2F0);
    asm volatile("ldp %x0, %x1, [%2, #16]!" : "=&r"(x0), "=&r"(x1), "+r"(q) : : "memory");
    CHECK(q == w.at(kDev + 0x300));
    CHECK(x0 == 0xA7A6A5A4A3A2A1A0ull && x1 == 0xAFAEADACABAAA9A8ull);
    const uint32_t a = 0x11, c = 0x22;
    uint8_t* r = w.at(kDev + 0x400);
    asm volatile("stp %w0, %w1, [%2]" : : "r"(a), "r"(c), "r"(r) : "memory");
    CHECK(w.get32(0x400) == 0x11 && w.get32(0x404) == 0x22);
}

TEST(real_simd_and_acquire_release) {
    World& w = world();
    w.put32(0x500, 0x40490FDB);  // 3.14159274f
    float f = 0;
    uint8_t* p = w.at(kDev + 0x500);
    asm volatile("ldr %s0, [%1]" : "=w"(f) : "r"(p) : "memory");
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    CHECK(bits == 0x40490FDB);
    v2u64 vq = {0x0102030405060708ull, 0x090A0B0C0D0E0F10ull};
    uint8_t* q = w.at(kDev + 0x600);
    asm volatile("str %q0, [%1]" : : "w"(vq), "r"(q) : "memory");
    CHECK(w.get64(0x600) == 0x0102030405060708ull && w.get64(0x608) == 0x090A0B0C0D0E0F10ull);
    v2u64 back = {0, 0};
    asm volatile("ldr %q0, [%1]" : "=w"(back) : "r"(q) : "memory");
    CHECK(back[0] == 0x0102030405060708ull && back[1] == 0x090A0B0C0D0E0F10ull);
    uint64_t x = 0;
    asm volatile("ldar %x0, [%1]" : "=r"(x) : "r"(q) : "memory");
    CHECK(x == 0x0102030405060708ull);
    const uint32_t y = 0x77;
    uint8_t* r = w.at(kDev + 0x700);
    asm volatile("stlr %w0, [%1]" : : "r"(y), "r"(r) : "memory");
    CHECK(w.get32(0x700) == 0x77);
}

TEST(real_concurrent_faults) {
    World& w = world();
    const uint64_t before = w.dev.counter.load();
    const uint64_t handled_before = posix::handled_count();
    constexpr int kThreads = 4, kIters = 5000;
    std::vector<std::thread> ts;
    std::atomic<int> bad{0};
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&] {
            uint8_t* p = w.at(kDev + kCounter);
            uint32_t last = 0;
            for (int i = 0; i < kIters; ++i) {
                uint32_t v;
                asm volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
                if (v <= last) bad.fetch_add(1);  // per thread, the counter only moves forward
                last = v;
            }
        });
    }
    for (auto& th : ts) th.join();
    CHECK(bad.load() == 0);
    CHECK(w.dev.counter.load() - before == uint64_t(kThreads) * kIters);
    CHECK(posix::handled_count() - handled_before == uint64_t(kThreads) * kIters);
    CHECK(w.pool.exhausted() == 0 && w.pool.in_use() == 0 && w.pool.peak() <= unsigned(kThreads));
    std::printf("  %d faults on %d threads, slot peak %u of %u\n", kThreads * kIters, kThreads, w.pool.peak(),
                w.pool.slots());
}

TEST(unhandled_fault_still_crashes) {
    // A guest access to an unmapped page with no device must not be swallowed: the child dies with the signal.
    World& w = world();
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(w.at(0x08000000));
        (void)*p;
        _exit(0);  // reaching here means the fault was swallowed
    }
    int status = 0;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
}

#else

TEST(real_fault_path_skipped_on_this_host) {
    CHECK(!posix::supported());
    std::printf("  skip: the real-fault test needs an arm64 Linux or macOS host\n");
}

#endif
