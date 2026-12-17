// SPDX-License-Identifier: GPL-3.0-or-later
// libnx references (switchbrew/libnx, read for this file): nx/source/runtime/exception.s (__libnx_exception_entry
// copies the faulting state into __nx_exceptiondump and enters __libnx_exception_handler on __nx_exception_stack;
// if the handler returns, the process ends in svcBreak), nx/source/runtime/init.c (the weak __nx_exception_stack /
// __nx_exception_stack_size overrides), nx/source/kernel/jit.c (code memory owner mapping), nx/source/kernel/virtmem.c.
//
// Resuming: the kernel frame is gone once the handler runs, so the handler restores the (modified) context itself
// and branches to the new pc. That needs one scratch register for the branch target: ngb_diag_resume clobbers x16
// and x17 (IP0/IP1). The probe's faulting instructions declare both clobbered. Production use would have to give
// the lifter the same rule (recorded in docs/architecture/EMULATOR_RUNS.md, MEM-1).
#include "diag_guestmem.hpp"

#include <malloc.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#include "mem/mmio_bus.hpp"
#include "mem/mmio_fault.hpp"

using ngb::platform::DiagReport;

namespace {

constexpr uint64_t kWindowBytes = 0x100000000ull;  // 4 GB: every 32-bit guest offset lands inside
constexpr uint64_t kRamBytes = 64ull << 20;        // Xbox RAM size; what the window backs
constexpr uint32_t kDevBase = 0xFD000000u;         // NV2A register base (ADR 0018); a synthetic device here
constexpr uint32_t kDevSize = 0x1000;
constexpr uint32_t kTimed = 256;

// Register file handed to ngb_diag_resume. Offsets are fixed by the assembly below.
struct alignas(16) ResumeFrame {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t nzcv;
    uint64_t v[64];  // q0..q31, low half first
};
static_assert(offsetof(ResumeFrame, sp) == 248 && offsetof(ResumeFrame, pc) == 256 && offsetof(ResumeFrame, nzcv) == 264 &&
                  offsetof(ResumeFrame, v) == 272,
              "ngb_diag_resume offsets");

// Synthetic device: reads return 0xC0DE0000 | offset, writes are remembered.
uint64_t g_dev_last_write = 0;
uint32_t g_dev_last_write_off = 0xFFFFFFFFu;
bool dev_read(void*, uint32_t off, unsigned, uint64_t& v) { v = 0xC0DE0000u | off; return true; }
bool dev_write(void*, uint32_t off, unsigned, uint64_t v) { g_dev_last_write = v; g_dev_last_write_off = off; return true; }

ngb::mem::MmioBus g_bus;
ngb::mem::GuestWindow g_window;
ngb::mem::FaultLog g_log;
ngb::mem::FaultContext g_ctx;
ResumeFrame g_frame;
volatile bool g_armed = false;
uint32_t g_entered = 0, g_handled = 0;  // written only by the handler
uint32_t g_first_desc = 0;
uint64_t g_first_far = 0;
uint8_t g_first_result = 0xFF;

bool range_unmapped(uint64_t start, uint64_t bytes) {
    const uint64_t end = start + bytes;
    for (uint64_t a = start; a < end;) {
        MemoryInfo mi;
        u32 pi = 0;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a))) return false;
        if ((mi.type & 0xFF) != MemType_Unmapped) return false;
        const uint64_t next = mi.addr + mi.size;
        if (next <= a) return false;
        a = next;
    }
    return true;
}

}  // namespace

extern "C" {
// One exception stack per process (libnx); 16 KB like an ADR 0018 slot (MEM-2).
alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

void ngb_diag_resume(const void* frame) __attribute__((noreturn));  // a ResumeFrame

// Only the probe arms the handler. Any other crash in ngb-diag returns from here and libnx ends the process with
// svcBreak, as an unhandled crash would.
void __libnx_exception_handler(ThreadExceptionDump* d) {
    if (g_entered++ == 0) {
        g_first_desc = d->error_desc;
        g_first_far = d->far.x;
    }
    if (!g_armed || ngb::mem::thread_not_guest()) return;  // a non-guest thread's fault is a host bug (ADR 0033 section 8)
    ngb::mem::FaultContext& c = g_ctx;
    for (int i = 0; i < 29; ++i) c.x[i] = d->cpu_gprs[i].x;
    c.x[29] = d->fp.x;
    c.x[30] = d->lr.x;
    c.sp = d->sp.x;
    c.pc = d->pc.x;
    for (int i = 0; i < 32; ++i) memcpy(&c.v[i], &d->fpu_gprs[i], 16);
    const uint32_t insn = *reinterpret_cast<const volatile uint32_t*>(c.pc);
    const ngb::mem::FaultResult res = ngb::mem::handle_mmio_fault(g_bus, g_window, c, insn, d->far.x, &g_log);
    if (g_first_result == 0xFF) g_first_result = static_cast<uint8_t>(res);
    if (res != ngb::mem::FaultResult::Handled) return;
    ++g_handled;
    for (int i = 0; i < 31; ++i) g_frame.x[i] = c.x[i];
    g_frame.sp = c.sp;
    g_frame.pc = c.pc;
    g_frame.nzcv = d->pstate & 0xF0000000u;
    for (int i = 0; i < 32; ++i) { g_frame.v[2 * i] = c.v[i].lo; g_frame.v[2 * i + 1] = c.v[i].hi; }
    ngb_diag_resume(&g_frame);
}
}  // extern "C"

// x0 = ResumeFrame*. Restores q0-q31, NZCV, sp and every GPR except x16/x17, then branches to pc through x17.
asm(R"(
    .section .text.ngb_diag_resume, "ax", %progbits
    .global ngb_diag_resume
    .type ngb_diag_resume, %function
    .align 2
ngb_diag_resume:
    add  x16, x0, #272
    ldp  q0, q1, [x16], #32
    ldp  q2, q3, [x16], #32
    ldp  q4, q5, [x16], #32
    ldp  q6, q7, [x16], #32
    ldp  q8, q9, [x16], #32
    ldp  q10, q11, [x16], #32
    ldp  q12, q13, [x16], #32
    ldp  q14, q15, [x16], #32
    ldp  q16, q17, [x16], #32
    ldp  q18, q19, [x16], #32
    ldp  q20, q21, [x16], #32
    ldp  q22, q23, [x16], #32
    ldp  q24, q25, [x16], #32
    ldp  q26, q27, [x16], #32
    ldp  q28, q29, [x16], #32
    ldp  q30, q31, [x16], #32
    ldr  x16, [x0, #264]
    msr  nzcv, x16
    ldr  x16, [x0, #248]
    mov  sp, x16
    ldr  x17, [x0, #256]
    ldp  x2, x3, [x0, #16]
    ldp  x4, x5, [x0, #32]
    ldp  x6, x7, [x0, #48]
    ldp  x8, x9, [x0, #64]
    ldp  x10, x11, [x0, #80]
    ldp  x12, x13, [x0, #96]
    ldp  x14, x15, [x0, #112]
    ldp  x18, x19, [x0, #144]
    ldp  x20, x21, [x0, #160]
    ldp  x22, x23, [x0, #176]
    ldp  x24, x25, [x0, #192]
    ldp  x26, x27, [x0, #208]
    ldp  x28, x29, [x0, #224]
    ldr  x30, [x0, #240]
    ldp  x0, x1, [x0]
    br   x17
    .size ngb_diag_resume, . - ngb_diag_resume
    .text
)");

namespace ngb::diag {

bool probe_guest_window(DiagReport& r, GuestWindowState& s) {
    platform::DiagGuestWindow& w = r.window;
    w.probed = true;
    w.requested = kWindowBytes;
    w.backing = "none";

    // Code memory lives in the ASLR region on 2.0.0+ (libnx virtmem.c), the largest region of a 39-bit process.
    virtmemLock();
    s.base = virtmemFindCodeMemory(kWindowBytes, 0x10000);
    if (s.base) s.reservation = virtmemAddReservation(s.base, kWindowBytes);
    virtmemUnlock();
    if (!s.base || !s.reservation) {
        r.notes.push_back("guest window: no free 4 GB range in the code-memory (ASLR) region");
        s.base = nullptr;
        return false;
    }
    w.reserved = true;
    w.base = reinterpret_cast<uint64_t>(s.base);
    w.range_free = range_unmapped(w.base, kWindowBytes);

    // Back the first 64 MB: a heap block turned into a code memory object, mapped RW (owner view) at the window base.
    // Same mechanism as libnx jitCreate; usable only where the loader hints svcCreateCodeMemory/svcControlCodeMemory.
    if (!envIsSyscallHinted(0x4B) || !envIsSyscallHinted(0x4C)) {
        r.notes.push_back("guest window: svcCreateCodeMemory/svcControlCodeMemory not hinted; window reserved but not backed");
        return true;
    }
    s.backing = memalign(0x1000, kRamBytes);
    if (!s.backing) {
        r.notes.push_back("guest window: could not allocate 64 MB of backing");
        return true;
    }
    Handle h = INVALID_HANDLE;
    w.create.attempted = true;
    w.create.rc = svcCreateCodeMemory(&h, s.backing, kRamBytes);
    if (R_FAILED(w.create.rc)) { free(s.backing); s.backing = nullptr; return true; }
    s.code_mem = h;
    w.map.attempted = true;
    w.map.rc = svcControlCodeMemory(h, CodeMapOperation_MapOwner, s.base, kRamBytes, Perm_Rw);
    if (R_FAILED(w.map.rc)) return true;
    s.backed = kRamBytes;
    w.backing = "code_memory_owner";
    w.backed_bytes = kRamBytes;
    w.tail_unmapped = range_unmapped(w.base + kRamBytes, kWindowBytes - kRamBytes);

    volatile uint32_t* p = static_cast<volatile uint32_t*>(s.base);
    p[0] = 0x4E474221u;
    p[kRamBytes / 4 - 1] = 0x12345678u;
    w.rw_ok = p[0] == 0x4E474221u && p[kRamBytes / 4 - 1] == 0x12345678u;

    // ADR 0009 B2: a 32-bit guest offset zero-extended onto the window base, no bounds check.
    const uint32_t off = 0x00123450u;
    p[off / 4] = 0xB2B2B2B2u;
    uint32_t v = 0;
    asm volatile("ldr %w0, [%1, %w2, uxtw]" : "=r"(v) : "r"(s.base), "r"(off) : "memory");
    w.b2_load_ok = v == 0xB2B2B2B2u;
    return true;
}

void probe_mmio_fault(DiagReport& r, GuestWindowState& s, void (*before_fault)(void*), void* ctx) {
    platform::DiagMmioFault& f = r.fault;
    if (!s.base) return;
    f.probed = true;
    if (g_bus.devices() == 0) {
        mem::MmioOps ops;
        ops.read = dev_read;
        ops.write = dev_write;
        g_bus.add("diag-probe", kDevBase, kDevSize, ops);
    }
    g_window.host_base = reinterpret_cast<uint64_t>(s.base);
    g_window.size = kWindowBytes;
    r.notes.push_back("checkpoint: about to fault on purpose at window+0xFD000010 (MEM-1). If diag.json ends here, the "
                      "fault could not be resumed and ended the process.");
    if (before_fault) before_fault(ctx);
    r.notes.pop_back();

    void* base = s.base;
    g_armed = true;
    uint32_t v = 0, off = kDevBase + 0x10;
    asm volatile("ldr %w0, [%1, %w2, uxtw]" : "=r"(v) : "r"(base), "r"(off) : "x16", "x17", "memory");
    f.resumed = true;
    f.load_ok = v == (0xC0DE0000u | 0x10u);
    const uint32_t val = 0xA5A5F00Du, offw = kDevBase + 0x20;
    asm volatile("str %w0, [%1, %w2, uxtw]" : : "r"(val), "r"(base), "r"(offw) : "x16", "x17", "memory");
    f.store_ok = g_dev_last_write == val && g_dev_last_write_off == 0x20;

    // Cost: faulting loads against direct bus reads of the same register.
    uint64_t sink = 0;
    const u64 t0 = armGetSystemTick();
    for (uint32_t i = 0; i < kTimed; ++i) {
        asm volatile("ldr %w0, [%1, %w2, uxtw]" : "=r"(v) : "r"(base), "r"(off) : "x16", "x17", "memory");
        sink += v;
    }
    const u64 t1 = armGetSystemTick();
    g_armed = false;
    for (uint32_t i = 0; i < kTimed; ++i) {
        uint64_t dv = 0;
        g_bus.read(kDevBase + 0x10, 4, dv);
        sink += dv;
        asm volatile("" : : "r"(sink) : "memory");
    }
    const u64 t2 = armGetSystemTick();
    f.timed_iterations = kTimed;
    f.ns_per_fault = static_cast<double>(armTicksToNs(t1 - t0)) / kTimed;
    f.ns_per_direct_call = static_cast<double>(armTicksToNs(t2 - t1)) / kTimed;
    f.handler_entered = g_entered > 0;
    f.error_desc = g_first_desc;
    f.fault_addr = g_first_far ? g_first_far - reinterpret_cast<uint64_t>(base) : 0;
    f.first_result = g_first_result == 0xFF ? "" : mem::to_string(static_cast<mem::FaultResult>(g_first_result));
    f.faults_handled = g_handled;
    if (sink == 0) r.notes.push_back("mmio fault: timing sink was zero");
}

void close_guest_window(DiagReport& r, GuestWindowState& s) {
    if (s.backed) {
        r.window.unmap.attempted = true;
        r.window.unmap.rc = svcControlCodeMemory(s.code_mem, CodeMapOperation_UnmapOwner, s.base, s.backed, 0);
        s.backed = 0;
    }
    if (s.code_mem) { svcCloseHandle(s.code_mem); s.code_mem = 0; }
    if (s.backing) { free(s.backing); s.backing = nullptr; }
    if (s.reservation) {
        virtmemLock();
        virtmemRemoveReservation(static_cast<VirtmemReservation*>(s.reservation));
        virtmemUnlock();
        s.reservation = nullptr;
    }
    s.base = nullptr;
}

}  // namespace ngb::diag
