// SPDX-License-Identifier: GPL-3.0-or-later
// Host test of the lifted-code runtime (src/recomp_rt) on the synthetic lift fixture (tests/fixtures/synthetic_lift):
// indirect-call tiers, kernel import binding to the kernel shim (ADR 0015/0022), log-once stubs. No game data.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "../platform/check.hpp"
#include "binding.hpp"
#include "kernel.hpp"
#include "ngb_rt.h"
#include "sched_stub.hpp"

extern "C" {
#include "fixture_types.h"
}

using namespace ngb::kshim;

namespace {
std::vector<std::string> g_lines;
void sink(const char* l) { g_lines.push_back(l); }
size_t count_lines(const std::string& needle) {
    size_t n = 0;
    for (const auto& l : g_lines) n += l.find(needle) != std::string::npos;
    return n;
}
}  // namespace

TEST(runtime_on_synthetic_lift) {
    ngb_rt_log_sink = sink;

    // Kernel VA encoding round-trips and stays in the lifter's always-allowed range.
    uint32_t ord = 0;
    CHECK(ngb_rt_kernel_va(127) == 0xFE00E000u + 4 * 127);
    CHECK(ngb_rt_kernel_ordinal(ngb_rt_kernel_va(127), &ord) && ord == 127);
    CHECK(!ngb_rt_kernel_ordinal(0x0000E000u + 4 * 127, &ord));  // a bare kshim token is not a recomp kernel VA
    CHECK(!ngb_rt_kernel_ordinal(0xFE00E002u, &ord));
    CHECK(ngb_rt_kernel_va(0) == 0 && ngb_rt_kernel_va(367) == 0);

    KernelConfig c;
    c.window = 16u << 20;
    c.ram = 8u << 20;
    c.roots.root = "sd";
    c.roots.title_id = "4E470001";
    MemVfs vfs;
    SchedStub sched;
    Kernel k(c, vfs, sched);
    std::vector<std::string> fatals;
    k.diag.sink = [](Sev, const std::string&) {};
    k.diag.on_fatal = [&](const std::string& m) { fatals.push_back(m); };

    // No kernel attached: a kernel call answers STATUS_NOT_IMPLEMENTED, pops the stdcall frame, logs once.
    {
        static uint8_t scratch[0x2000];
        g_xbox_mem_offset = reinterpret_cast<ptrdiff_t>(scratch);
        g_esp = 0x1000;
        FX_MEM32(0x100) = ngb_rt_kernel_va(127);
        for (int i = 0; i < 2; ++i) {
            FX_PUSH32(0x2u);  // caller's return address, popped by fx_kernel_call's own return
            g_ecx = 0x100;
            fx_kernel_call();
        }
        CHECK(g_eax == 0xC0000002u);
        CHECK(g_esp == 0x1000);
        CHECK(count_lines("no kernel attached") == 1);
    }

    ngb_rt_attach_kernel(&k);
    CHECK(g_xbox_mem_offset == reinterpret_cast<ptrdiff_t>(k.mem.host_base()));

    // Guest stack and a thunk table in guest RAM.
    const uint32_t stack = k.mm.alloc_pages(0x10000, MemKind::System, prot::READWRITE, "rt test stack");
    const uint32_t thunk = k.mm.alloc_pages(0x1000, MemKind::System, prot::READWRITE, "rt test thunks");
    CHECK(stack != 0 && thunk != 0);
    k.mem.wr32(thunk + 0, 0x80000000u | 127);  // KeQueryPerformanceFrequency (function, stdcall, no args)
    k.mem.wr32(thunk + 4, 0x80000000u | 156);  // KeTickCount (data)
    k.mem.wr32(thunk + 8, 0);
    CHECK(ngb_rt_bind_kernel_imports(thunk) == 2);
    CHECK(k.mem.rd32(thunk) == ngb_rt_kernel_va(127));
    CHECK(k.mem.rd32(thunk + 4) == k.data_address(156));

    // Kernel call through the bound slot reaches the shim.
    g_esp = stack + 0x8000;
    FX_PUSH32(0x2u);
    g_ecx = thunk;
    fx_kernel_call();
    CHECK(g_eax == c.perf_frequency);
    CHECK(g_esp == stack + 0x8000);

    // Dispatch tier: a lifted-style call with stdcall arguments.
    g_esp = stack + 0x8000;
    FX_PUSH32(0x12345678u);
    fx_call_add();
    CHECK(g_eax == 5);
    CHECK(g_esp == stack + 0x8000);

    // Manual tier (hook table) wins over dispatch.
    CHECK(recomp_lookup_manual(FX_VA_HOOKED) == fx_hooked);
    CHECK(recomp_lookup_kernel(FX_VA_ADD) == nullptr);
    // The manual tier's indirect-call cache answers what the later tiers would: the generated function (twice, the
    // second time from the cache), the kernel trampoline for a kernel VA, nothing for an unknown VA.
    CHECK(recomp_lookup_manual(FX_VA_ADD) == recomp_lookup(FX_VA_ADD));
    CHECK(recomp_lookup_manual(FX_VA_ADD) == recomp_lookup(FX_VA_ADD) && recomp_lookup(FX_VA_ADD) != nullptr);
    CHECK(recomp_lookup_manual(ngb_rt_kernel_va(127)) == recomp_lookup_kernel(ngb_rt_kernel_va(127)));
    CHECK(recomp_lookup_manual(0x00011FFCu) == nullptr && recomp_lookup_manual(0x00011FFCu) == nullptr);
    // A cached kernel target keeps its own ordinal: call 126 after resolving another kernel VA through the cache.
    CHECK(recomp_lookup_manual(ngb_rt_kernel_va(127)) != nullptr);
    CHECK(recomp_lookup_manual(ngb_rt_kernel_va(126)) != nullptr);  // KeQueryPerformanceCounter: last one resolved
    {
        recomp_func_t kf = recomp_lookup_manual(ngb_rt_kernel_va(127));  // KeQueryPerformanceFrequency, from cache
        g_esp = stack + 0x8000;
        FX_PUSH32(0x2u);
        kf();
        CHECK(g_eax == c.perf_frequency);
        CHECK(g_esp == stack + 0x8000);
    }

    // Services: every one returns, and repeated sites are logged once. The misses here are deliberate, so strict mode
    // (NGB_ICALL_STRICT=1, which CI sets for this job) is off for this block; icall_strict_aborts covers it.
    ngb_rt_set_icall_strict(0);
    g_xbox_code_lo = 0x00011000u;
    g_xbox_code_hi = 0x00012000u;
    g_esp = stack + 0x8000;
    for (int i = 0; i < 2; ++i) {
        FX_PUSH32(0x1u);  // caller's return address; misses pop only what they pushed
        fx_touch_services();
    }
    CHECK(g_esp == stack + 0x8000);
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    CHECK(st.unimpl == 4);
    CHECK(count_lines("untranslated instruction") == 1);
    CHECK(st.icall_fail == 2 && count_lines("no translated function") == 1);
    CHECK(st.icall_not_code == 2 && count_lines("outside the title's code range") == 1);
    CHECK(count_lines("port-in") == 1 && count_lines("port-out") == 1);
    ngb_rt_set_icall_strict(-1);  // back to the environment's setting
    CHECK(st.kernel_unattached == 2 && st.kernel_calls == 4);
    CHECK(fatals.empty());

    // Guest debug print (INT 2D service 1) goes to the log sink.
    const uint32_t s = stack + 0x100;
    const char msg[] = "hello from guest\n";
    k.mem.write(s + 0x10, msg, sizeof msg - 1);
    k.mem.wr16(s, sizeof msg - 1);
    k.mem.wr16(s + 2, sizeof msg - 1);
    k.mem.wr32(s + 4, s + 0x10);
    recomp_debug_service(1, s);
    CHECK(count_lines("[guest] hello from guest") == 1);

    // RDTSC and the ACPI PM timer follow the guest clock (the scheduler's interrupt time, 100 ns units), as the
    // kernel's clocks do: 733.33 MHz and 3.375 MHz (24 bit).
    sched.now = 30000000;  // 3 s
    CHECK(xbox_ReadTimeStampCounter() == 2200000000ull);
    CHECK(xbox_PortIn(0x8008u, 4) == (10125000u & 0x00FFFFFFu));
    sched.now += 3;  // 300 ns: 220 ticks
    CHECK(xbox_ReadTimeStampCounter() == 2200000220ull);
    // The guest clock does not move between scheduler points: repeated reads still increase by at least one tick,
    // and the guest clock takes over again once it passes them.
    CHECK(xbox_ReadTimeStampCounter() == 2200000221ull && xbox_ReadTimeStampCounter() == 2200000222ull);
    const uint32_t pm0 = xbox_PortIn(0x8008u, 4);
    CHECK(xbox_PortIn(0x8008u, 4) == ((pm0 + 1u) & 0x00FFFFFFu));
    sched.now += 3;
    CHECK(xbox_ReadTimeStampCounter() == 2200000440ull);

    ngb_rt_attach_kernel(nullptr);
}

// Function-entry checkpoints (ngb_rt_set_entry_hook): arming sets the capture flag RECOMP_ENTRY tests, the hook runs
// every `every` entries with the caller's registers restored afterwards, and disarming clears the flag.
namespace {
unsigned g_entry_calls = 0;
uint32_t g_entry_va = 0;
void entry_hook(uint32_t va) {
    ++g_entry_calls;
    g_entry_va = va;
    g_esp = 0xDEAD0000u;  // a hook may run other guest threads: the caller's block must come back
}
}  // namespace

TEST(entry_checkpoint_hook) {
    CHECK(g_recomp_capture_va == 0u);
    ngb_rt_set_entry_hook(entry_hook, 3);
    CHECK(g_recomp_capture_va != 0u);
    g_esp = 0x00012340u;
    for (uint32_t i = 0; i < 7; ++i) CHECK(recomp_capture_entry(0x00011000u + i) == 0);  // never skips the body
    CHECK(g_entry_calls == 2 && g_entry_va == 0x00011005u);
    CHECK(g_esp == 0x00012340u);
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    CHECK(st.entry_checkpoints == 2);
    ngb_rt_set_entry_hook(nullptr, 0);
    CHECK(g_recomp_capture_va == 0u);
    CHECK(recomp_capture_entry(0x00011000u) == 0 && g_entry_calls == 2);
}

// The same checkpoint through ngb_gen_prelude.h's inline RECOMP_ENTRY (a fixture function compiled as a lift is):
// only every `every`-th entry leaves the function, and a disarmed hook never runs.
extern "C" void fx_entry_fn(void);
extern "C" void fx_spin_loop(void);
TEST(entry_checkpoint_inline_countdown) {
    g_entry_calls = 0;
    ngb_rt_set_entry_hook(nullptr, 0);
    CHECK(ngb_rt_entry_left == INT32_MAX);  // disarmed
    ngb_rt_set_entry_hook(entry_hook, 4);
    CHECK(ngb_rt_entry_left == 4);
    g_esp = 0x00012340u;
    g_eax = 0;
    for (int i = 0; i < 10; ++i) fx_entry_fn();
    CHECK(g_eax == 10u);  // every body ran
    CHECK(g_entry_calls == 2 && g_entry_va == 0x00011300u);
    CHECK(g_esp == 0x00012340u);
    CHECK(ngb_rt_entry_left == 2);
    ngb_rt_set_entry_hook(nullptr, 0);
    for (int i = 0; i < 10; ++i) fx_entry_fn();
    CHECK(g_entry_calls == 2 && ngb_rt_entry_left == INT32_MAX - 10);
    ngb_rt_entry_left = 1;  // a disarmed slow call only reloads the counter
    fx_entry_fn();
    CHECK(g_entry_calls == 2 && ngb_rt_entry_left == INT32_MAX);
}

// ngb_gen_prelude.h's RECOMP_SPIN pauses every 64 back edges (the toolkit's macro: every 1024).
TEST(spin_pause_every_64) {
    ngb_rt_stats a, b;
    ngb_rt_get_stats(&a);
    g_ecx = 64u * 5u + 10u;
    fx_spin_loop();
    ngb_rt_get_stats(&b);
    CHECK(b.spin_pauses - a.spin_pauses == 5u);
}

// Classified MMIO (ngb_gen_prelude.h accessors, ngb_rt.h API; ADR 0021 PERF-11): fixture_mmio.c holds the calls the
// post-lift stage emits. A fake device at 0xFD000000-0xFD0000FF stands in for the bus; the guest window maps
// 0xFCFFF000-0xFD001FFF to plain memory, so an access the device does not serve lands there, as the plain access
// (and, on a real window, the fault path) would.
namespace {
struct FakeDev {
    uint8_t regs[0x100] = {};
    int reads = 0, writes = 0;
} g_dev;
constexpr uint32_t kDevBase = 0xFD000000u, kRamBase = 0xFCFFF000u;
int dev_rd(void* u, uint32_t a, unsigned n, uint64_t* v) {
    auto* d = static_cast<FakeDev*>(u);
    if (a < kDevBase || a + n > kDevBase + sizeof d->regs) return 0;
    uint64_t x = 0;
    std::memcpy(&x, d->regs + (a - kDevBase), n);
    *v = x;
    ++d->reads;
    return 1;
}
int dev_wr(void* u, uint32_t a, unsigned n, uint64_t v) {
    auto* d = static_cast<FakeDev*>(u);
    if (a < kDevBase || a + n > kDevBase + sizeof d->regs) return 0;
    std::memcpy(d->regs + (a - kDevBase), &v, n);
    ++d->writes;
    return 1;
}
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
}  // namespace

TEST(mmio_classified_accessors) {
    static uint8_t ram[0x3000];
    std::memset(ram, 0, sizeof ram);
    g_xbox_mem_offset = reinterpret_cast<ptrdiff_t>(ram) - ptrdiff_t(kRamBase);
    ngb_rt_set_mmio(dev_rd, dev_wr, &g_dev);
    const uint32_t r14 = 0x12345678u;
    std::memcpy(g_dev.regs + 0x14, &r14, 4);
    g_dev.regs[0x20] = 0x01;
    g_dev.regs[0x40] = 0xEF;
    g_dev.regs[0x41] = 0xBE;
    const uint64_t direct0 = ngb_rt_mmio_direct;

    // Direct: every claimed access goes to the device, none touches the window; the unclaimed one falls through.
    g_eax = 0xCAFEF00Du;
    fx_mmio_direct();
    CHECK(rd32(g_dev.regs + 0x10) == 0xCAFEF00Du);
    CHECK(g_ecx == 0x12345678u);
    CHECK(g_dev.regs[0x20] == 0x81);
    CHECK(g_edx == 0xBEEFu);
    CHECK(rd32(ram + (0xFD001000u - kRamBase)) == 0xCAFEF00Cu);  // -50327552 == 0xFD001000: no device there
    CHECK(rd32(ram + (0xFD000010u - kRamBase)) == 0 && ram[0xFD000020u - kRamBase] == 0);
    CHECK(g_dev.writes == 2 && g_dev.reads == 3);
    CHECK(ngb_rt_mmio_direct - direct0 == 5);

    // Guarded: a device base in esi reaches the device; a RAM base does not; base + register offset both ways.
    g_esi = kDevBase;
    g_eax = 0x55u;
    g_edi = 0x30u;
    g_dev.regs[0x08] = 0x99;
    fx_mmio_guarded();
    CHECK(g_dev.regs[0x04] == 0x55 && g_ebx == 0x99u && g_dev.regs[0x30] == 7);
    const int dev_ops = g_dev.reads + g_dev.writes;
    g_esi = 0xFCFFF800u;
    g_edi = 0x1800u;  // 0xFD001800: in the device range, but no device: the plain access
    ram[0x808] = 0x42;
    fx_mmio_guarded();
    CHECK(ram[0x804] == 0x55 && g_ebx == 0x42u && ram[0xFD001800u - kRamBase] == 7);
    CHECK(g_dev.reads + g_dev.writes == dev_ops);

    // No bus attached: everything is a plain access (what a build without the runtime hook would do).
    ngb_rt_set_mmio(nullptr, nullptr, nullptr);
    g_eax = 0x77u;
    fx_mmio_direct();
    CHECK(rd32(ram + (0xFD000010u - kRamBase)) == 0x77u && g_dev.reads + g_dev.writes == dev_ops);

    // The range guard at the window edges: 0xFD000000-0xFEFFFFFF inclusive, nothing on either side, no wrap.
    CHECK(fx_mmio_is(0xFCFFFFFFu) == 0 && fx_mmio_is(0xFD000000u) == 1 && fx_mmio_is(0xFEFFFFFFu) == 1);
    CHECK(fx_mmio_is(0xFF000000u) == 0 && fx_mmio_is(0u) == 0 && fx_mmio_is(0xFFFFFFFFu) == 0);

    // Page-class table (the guard of NGB_MMIO_GUARD_TABLE=1).
    ngb_rt_mmio_unmap_all();
    ngb_rt_mmio_map(kDevBase, 0x100);
    ngb_rt_mmio_map(0xFED08000u, 0x1000);
    CHECK(ngb_mmio_page[0xFD000] == 1 && ngb_mmio_page[0xFD001] == 0 && ngb_mmio_page[0xFCFFF] == 0);
    CHECK(ngb_mmio_page[0xFED08] == 1 && ngb_mmio_page[0xFED07] == 0 && ngb_mmio_page[0xFED09] == 0);
    ngb_rt_mmio_map(0xFFFFF000u, 0x1000);
    CHECK(ngb_mmio_page[0xFFFFF] == 1);
    ngb_rt_mmio_unmap_all();
}

// Strict mode (NGB_ICALL_STRICT): the variable is read once and can be overridden; with it on, the first missed
// indirect call (either kind) aborts with the target and a backtrace on stderr instead of being skipped. Each abort
// runs in a forked child; the parent checks the signal and the message.
namespace {
struct StrictRun {
    int sig = 0;
    std::string err;
};
StrictRun run_strict_child(void (*miss)(uint32_t), uint32_t va) {
    StrictRun r;
    int fds[2];
    if (pipe(fds) != 0) return r;
    std::fflush(stdout);
    std::fflush(stderr);
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        ngb_rt_log_sink = nullptr;
        ngb_rt_set_icall_strict(1);
        miss(va);
        _exit(0);  // not reached when strict mode works
    }
    close(fds[1]);
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) r.err.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    r.sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    return r;
}
}  // namespace

TEST(icall_strict_aborts) {
    const char* saved = std::getenv("NGB_ICALL_STRICT");
    const std::string keep = saved ? saved : "";
    setenv("NGB_ICALL_STRICT", "1", 1);
    ngb_rt_set_icall_strict(-1);
    CHECK(ngb_rt_icall_strict() == 1);
    setenv("NGB_ICALL_STRICT", "0", 1);
    CHECK(ngb_rt_icall_strict() == 1);  // read once: a later change needs the -1 reset
    ngb_rt_set_icall_strict(-1);
    CHECK(ngb_rt_icall_strict() == 0);
    unsetenv("NGB_ICALL_STRICT");
    ngb_rt_set_icall_strict(-1);
    CHECK(ngb_rt_icall_strict() == 0);
    ngb_rt_set_icall_strict(1);
    CHECK(ngb_rt_icall_strict() == 1);

    // Default (off): a miss is counted and skipped, the process goes on.
    ngb_rt_set_icall_strict(0);
    ngb_rt_stats a, b;
    ngb_rt_get_stats(&a);
    recomp_icall_fail_log(0x00011FF4u);
    ngb_rt_get_stats(&b);
    CHECK(b.icall_fail == a.icall_fail + 1);

    // On: the first miss aborts, for both kinds of miss.
    g_icall_trace[g_icall_trace_idx & 15u] = 0x00011FF8u;
    ++g_icall_trace_idx;
    const StrictRun miss = run_strict_child(recomp_icall_fail_log, 0x00011FF8u);
    CHECK(miss.sig == SIGABRT);
    CHECK(miss.err.find("NGB_ICALL_STRICT: no translated function at 0x00011FF8") != std::string::npos);
    CHECK(miss.err.find("host backtrace") != std::string::npos);
    const StrictRun not_code = run_strict_child(recomp_icall_not_code_log, 0x7FFF0000u);
    CHECK(not_code.sig == SIGABRT);
    CHECK(not_code.err.find("outside the title's code range to 0x7FFF0000") != std::string::npos);

    if (saved) setenv("NGB_ICALL_STRICT", keep.c_str(), 1);
    ngb_rt_set_icall_strict(-1);
}

// Register promotion (ADR 0030 item 5) keeps guarded MMIO accesses out of its sync points, which is sound only while
// no device access reads or writes the register block. The runtime guard sees a device callback that does, and stays
// silent for one that does not.
namespace {
int dev_rd_touching(void* u, uint32_t a, unsigned n, uint64_t* v) {
    uint32_t r[8];
    ngb_rt_gpr_get(r);  // what a device must never do
    return dev_rd(u, a, n, v);
}
int dev_wr_touching(void* u, uint32_t a, unsigned n, uint64_t v) {
    alignas(16) unsigned char saved[1024];
    if (ngb_rt_regs_size() <= sizeof saved) ngb_rt_regs_save(saved);
    return dev_wr(u, a, n, v);
}
}  // namespace

TEST(mmio_never_touches_registers) {
    static uint8_t ram[0x3000];
    std::memset(ram, 0, sizeof ram);
    g_xbox_mem_offset = reinterpret_cast<ptrdiff_t>(ram) - ptrdiff_t(kRamBase);
    const uint64_t uses0 = ngb_rt_mmio_reg_uses;
    ngb_rt_set_mmio(dev_rd, dev_wr, &g_dev);
    fx_mmio_direct();
    g_esi = kDevBase;
    fx_mmio_guarded();
    CHECK(ngb_rt_mmio_reg_uses == uses0 && ngb_rt_mmio_depth == 0);
    uint32_t r[8];
    ngb_rt_gpr_get(r);  // outside a device access: fine
    CHECK(ngb_rt_mmio_reg_uses == uses0);

    ngb_rt_mmio_reg_use_fatal = 0;
    ngb_rt_set_mmio(dev_rd_touching, dev_wr_touching, &g_dev);
    fx_mmio_direct();
    CHECK(ngb_rt_mmio_reg_uses - uses0 >= 5 && ngb_rt_mmio_depth == 0);  // every bus callback, served or not
    ngb_rt_mmio_reg_use_fatal = 1;
    ngb_rt_set_mmio(nullptr, nullptr, nullptr);
}

// Indirect-call target sets (ADR 0030 item d): the runtime half of `ngb icall-sites`. Counts per (site, tag,
// target), the code-range flag, the file format tools/ngbtool/devirt.py reads, and the refusal inside a work tree.
TEST(icall_target_sets) {
    char dir[] = "/tmp/ngb-icall-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string path = std::string(dir) + "/icall_sites.txt";
    const uint32_t lo = g_xbox_code_lo, hi = g_xbox_code_hi;
    g_xbox_code_lo = 0x00011000u;
    g_xbox_code_hi = 0x00020000u;
    ngb_rt_icall_sites_reset(path.c_str());
    CHECK(ngb_rt_icall_recording == 1);
    ngb_rt_icall_record(0x00011234u, 0, 0x00011800u);
    ngb_rt_icall_record(0x00011234u, 0, 0x00011800u);
    ngb_rt_icall_record(0x00011234u, 0, 0xFE000010u);
    ngb_rt_icall_record(0x00011000u, 2, 0x00000040u);  // a tail jump to a non-code address
    CHECK(ngb_rt_icall_sites_flush() == 3);
    std::FILE* f = std::fopen(path.c_str(), "r");
    CHECK(f != nullptr);
    char buf[512] = {};
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    const std::string text(buf, n);
    CHECK(text.rfind("# ngb-icall-sites 1\n", 0) == 0);
    CHECK(text.find("\n00011000 2 00000040 1 0\n00011234 0 00011800 2 1\n00011234 0 fe000010 1 1\n") !=
          std::string::npos);
    ngb_rt_icall_sites_reset(nullptr);
    CHECK(ngb_rt_icall_recording == 0 && ngb_rt_icall_sites_flush() == -1);
    std::remove(path.c_str());
    rmdir(dir);
    g_xbox_code_lo = lo;
    g_xbox_code_hi = hi;
}
