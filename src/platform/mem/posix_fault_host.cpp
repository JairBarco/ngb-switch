// SPDX-License-Identifier: GPL-3.0-or-later
// Signal-context layouts: Linux arch/arm64/include/uapi/asm/sigcontext.h (regs[31], sp, pc, FPSIMD record in
// __reserved), macOS <mach/arm/_structs.h> (__ss.__x[29], __fp, __lr, __sp, __pc; __ns.__v[32]).
#include "posix_fault_host.hpp"

#if defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
#define NGB_POSIX_FAULT 1
#include <signal.h>
#include <string.h>
#if defined(__linux__)
#include <asm/sigcontext.h>
#include <ucontext.h>
#else
#include <sys/ucontext.h>  // <ucontext.h> is the deprecated makecontext API on macOS
#endif
#endif

namespace ngb::mem::posix {

#if NGB_POSIX_FAULT
namespace {

MmioBus* g_bus = nullptr;
ExceptionSlotPool* g_pool = nullptr;
FaultLog* g_log = nullptr;
GuestWindow g_window;
struct sigaction g_old_segv, g_old_bus;
std::atomic<uint8_t> g_last{uint8_t(FaultResult::Handled)};
std::atomic<uint64_t> g_handled{0};
bool g_installed = false;

#if defined(__linux__)
fpsimd_context* find_fpsimd(ucontext_t* uc) {
    auto* p = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
    const auto* end = p + sizeof uc->uc_mcontext.__reserved;
    while (p + sizeof(_aarch64_ctx) <= end) {
        auto* h = reinterpret_cast<_aarch64_ctx*>(p);
        if (h->magic == 0 || h->size == 0) return nullptr;
        if (h->magic == FPSIMD_MAGIC) return reinterpret_cast<fpsimd_context*>(p);
        p += h->size;
    }
    return nullptr;
}

void load(FaultContext& c, ucontext_t* uc) {
    memcpy(c.x, uc->uc_mcontext.regs, sizeof c.x);
    c.sp = uc->uc_mcontext.sp;
    c.pc = uc->uc_mcontext.pc;
    if (fpsimd_context* f = find_fpsimd(uc)) memcpy(c.v, f->vregs, sizeof c.v);
}
void store(const FaultContext& c, ucontext_t* uc) {
    memcpy(uc->uc_mcontext.regs, c.x, sizeof c.x);
    uc->uc_mcontext.sp = c.sp;
    uc->uc_mcontext.pc = c.pc;
    if (fpsimd_context* f = find_fpsimd(uc)) memcpy(f->vregs, c.v, sizeof c.v);
}
#else  // __APPLE__
void load(FaultContext& c, ucontext_t* uc) {
    auto& ss = uc->uc_mcontext->__ss;
    memcpy(c.x, ss.__x, sizeof ss.__x);  // x0..x28
    c.x[29] = ss.__fp;
    c.x[30] = ss.__lr;
    c.sp = ss.__sp;
    c.pc = ss.__pc;
    memcpy(c.v, uc->uc_mcontext->__ns.__v, sizeof c.v);
}
void store(const FaultContext& c, ucontext_t* uc) {
    auto& ss = uc->uc_mcontext->__ss;
    memcpy(ss.__x, c.x, sizeof ss.__x);
    ss.__fp = c.x[29];
    ss.__lr = c.x[30];
    ss.__sp = c.sp;
    ss.__pc = c.pc;
    memcpy(uc->uc_mcontext->__ns.__v, c.v, sizeof c.v);
}
#endif

void handler(int sig, siginfo_t* si, void* raw) {
    auto* uc = static_cast<ucontext_t*>(raw);
    FaultResult r = FaultResult::Undecodable;
    // Only threads that run guest code decode MMIO faults; a fault on the NV2A pusher thread is a host bug (ADR 0033).
    ExceptionSlotPool::Slot* slot = thread_not_guest() ? nullptr : g_pool->acquire();
    if (slot) {
        load(slot->ctx, uc);
        uint32_t insn;
        // Reading *pc is safe here: the fault came from a data access, so the faulting instruction itself was
        // fetched, i.e. its page is mapped executable (and readable on Horizon/macOS arm64 user code). An
        // instruction-fetch fault would have pc == si_addr, which the fault_addr/ea check later rejects as a mismatch.
        memcpy(&insn, reinterpret_cast<const void*>(slot->ctx.pc), sizeof insn);
        r = handle_mmio_fault(*g_bus, g_window, slot->ctx, insn, reinterpret_cast<uint64_t>(si->si_addr), g_log);
        if (r == FaultResult::Handled) store(slot->ctx, uc);
        g_pool->release(slot);
    }
    g_last.store(uint8_t(r), std::memory_order_relaxed);
    if (r == FaultResult::Handled) {
        g_handled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Not ours (or pool exhausted): restore the previous disposition; returning re-executes the instruction,
    // which faults again into the previous handler (default: terminate with this signal).
    sigaction(SIGSEGV, &g_old_segv, nullptr);
    sigaction(SIGBUS, &g_old_bus, nullptr);
    (void)sig;
}

}  // namespace

bool supported() { return true; }

bool install(MmioBus* bus, GuestWindow window, ExceptionSlotPool* pool, FaultLog* log) {
    if (g_installed || !bus || !pool) return false;
    g_bus = bus;
    g_pool = pool;
    g_log = log;
    g_window = window;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &g_old_segv) != 0) return false;
    if (sigaction(SIGBUS, &sa, &g_old_bus) != 0) {
        sigaction(SIGSEGV, &g_old_segv, nullptr);
        return false;
    }
    g_installed = true;
    return true;
}

void uninstall() {
    if (!g_installed) return;
    sigaction(SIGSEGV, &g_old_segv, nullptr);
    sigaction(SIGBUS, &g_old_bus, nullptr);
    g_installed = false;
}

FaultResult last_result() { return FaultResult(g_last.load(std::memory_order_relaxed)); }
uint64_t handled_count() { return g_handled.load(std::memory_order_relaxed); }

#else  // not an arm64 POSIX host

bool supported() { return false; }
bool install(MmioBus*, GuestWindow, ExceptionSlotPool*, FaultLog*) { return false; }
void uninstall() {}
FaultResult last_result() { return FaultResult::Undecodable; }
uint64_t handled_count() { return 0; }

#endif

}  // namespace ngb::mem::posix
