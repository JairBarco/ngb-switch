// SPDX-License-Identifier: GPL-3.0-or-later
// Fiber backends (see fiber.hpp). The assembly is our own; its aarch64 frame layout is the one already used by the K8
// probe in bench/src/fiber_a64.S (same project, same licence).
#include "fiber.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#if !defined(__SWITCH__)
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <condition_variable>
#include <mutex>
#define NGB_SCHED_HAVE_THREADS 1
#else
#include <switch.h>  // virtmem + svcMapMemory: guarded fiber stacks (libnx threadCreate does the same)
#include <malloc.h>
#define NGB_SCHED_HAVE_THREADS 0
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NGB_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define NGB_TSAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(NGB_ASAN)
#define NGB_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(NGB_TSAN)
#define NGB_TSAN 1
#endif
#ifdef NGB_ASAN
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#endif
#ifdef NGB_TSAN
#include <sanitizer/tsan_interface.h>
#endif

#if (defined(__aarch64__) || defined(__x86_64__)) && !defined(_WIN32)
#define NGB_SCHED_HAVE_ASM 1
#else
#define NGB_SCHED_HAVE_ASM 0
#endif

namespace ngb::sched {

const char* to_string(BackendKind k) { return k == BackendKind::Asm ? "asm" : "threads"; }

bool backend_available(BackendKind k) {
    if (k == BackendKind::Asm) return NGB_SCHED_HAVE_ASM != 0;
    return NGB_SCHED_HAVE_THREADS != 0;
}

}  // namespace ngb::sched

// ---------------------------------------------------------------------------------------------------------------------
// Asm backend
// ---------------------------------------------------------------------------------------------------------------------
#if NGB_SCHED_HAVE_ASM

#if defined(__APPLE__)
#define NGB_SYM(x) "_" #x
#define NGB_FUNC_BEGIN(x) ".globl " NGB_SYM(x) "\n.p2align 4\n" NGB_SYM(x) ":\n"
#define NGB_FUNC_END(x) ""
#else
#define NGB_SYM(x) #x
#define NGB_FUNC_BEGIN(x) ".globl " #x "\n.type " #x ", %function\n.p2align 4\n" #x ":\n"
#define NGB_FUNC_END(x) ".size " #x ", . - " #x "\n"
#endif

extern "C" {
// Saves the callee-saved state on the current stack, stores sp to *save_sp, loads load_sp, restores, returns.
void ngb_fiber_swap(void** save_sp, void* load_sp);
// First "return" target of a new fiber: calls ngb_fiber_entry_c(fiber) with the Fiber* kept in a callee-saved reg.
void ngb_fiber_start();
void ngb_fiber_entry_c(void* fiber);
}

#if defined(__aarch64__)
// Frame (160 bytes): x19..x28, x29 (fp), x30 (lr), d8..d15. AAPCS64 callee-saved set; Horizon uses the same ABI.
// "hint #34" is BTI c (a NOP on cores without BTI).
__asm__(".text\n" NGB_FUNC_BEGIN(ngb_fiber_swap)
        "  hint #34\n"
        "  sub sp, sp, #160\n"
        "  stp x19, x20, [sp, #0]\n"
        "  stp x21, x22, [sp, #16]\n"
        "  stp x23, x24, [sp, #32]\n"
        "  stp x25, x26, [sp, #48]\n"
        "  stp x27, x28, [sp, #64]\n"
        "  stp x29, x30, [sp, #80]\n"
        "  stp d8, d9, [sp, #96]\n"
        "  stp d10, d11, [sp, #112]\n"
        "  stp d12, d13, [sp, #128]\n"
        "  stp d14, d15, [sp, #144]\n"
        "  mov x2, sp\n"
        "  str x2, [x0]\n"
        "  mov sp, x1\n"
        "  ldp x19, x20, [sp, #0]\n"
        "  ldp x21, x22, [sp, #16]\n"
        "  ldp x23, x24, [sp, #32]\n"
        "  ldp x25, x26, [sp, #48]\n"
        "  ldp x27, x28, [sp, #64]\n"
        "  ldp x29, x30, [sp, #80]\n"
        "  ldp d8, d9, [sp, #96]\n"
        "  ldp d10, d11, [sp, #112]\n"
        "  ldp d12, d13, [sp, #128]\n"
        "  ldp d14, d15, [sp, #144]\n"
        "  add sp, sp, #160\n"
        "  ret\n" NGB_FUNC_END(ngb_fiber_swap)
        NGB_FUNC_BEGIN(ngb_fiber_start)
        "  hint #34\n"
        "  mov x0, x19\n"
        "  bl " NGB_SYM(ngb_fiber_entry_c) "\n"
        "  brk #0\n" NGB_FUNC_END(ngb_fiber_start));
static constexpr std::size_t kFrameBytes = 160;
#elif defined(__x86_64__)
// Frame (64 bytes from the saved sp): [mxcsr, x87 cw][r15][r14][r13][r12][rbx][rbp][return address].
__asm__(".text\n" NGB_FUNC_BEGIN(ngb_fiber_swap)
        "  pushq %rbp\n"
        "  pushq %rbx\n"
        "  pushq %r12\n"
        "  pushq %r13\n"
        "  pushq %r14\n"
        "  pushq %r15\n"
        "  subq $8, %rsp\n"
        "  stmxcsr (%rsp)\n"
        "  fnstcw 4(%rsp)\n"
        "  movq %rsp, (%rdi)\n"
        "  movq %rsi, %rsp\n"
        "  ldmxcsr (%rsp)\n"
        "  fldcw 4(%rsp)\n"
        "  addq $8, %rsp\n"
        "  popq %r15\n"
        "  popq %r14\n"
        "  popq %r13\n"
        "  popq %r12\n"
        "  popq %rbx\n"
        "  popq %rbp\n"
        "  ret\n" NGB_FUNC_END(ngb_fiber_swap)
        NGB_FUNC_BEGIN(ngb_fiber_start)
        "  movq %rbx, %rdi\n"
        "  call " NGB_SYM(ngb_fiber_entry_c) "\n"
        "  ud2\n" NGB_FUNC_END(ngb_fiber_start));
static constexpr std::size_t kFrameBytes = 64;
#endif
#if defined(__SWITCH__)
static constexpr std::size_t kGuardBytes = 0x4000;  // unmapped space kept around a fiber stack (as libnx threads)
#endif

namespace ngb::sched {
namespace {

class AsmBackend;

}  // namespace

struct Fiber {
    void* sp = nullptr;
    void* mem = nullptr;        // allocation (includes the guard page on hosts; the heap backing on the Switch)
    std::size_t mem_size = 0;
    void* mirror = nullptr;     // Switch: the stack's mapping in the stack region, with unmapped guard space around it
    void* stack_lo = nullptr;   // usable stack [stack_lo, stack_lo + stack_size)
    std::size_t stack_size = 0;
    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    void* owner = nullptr;      // AsmBackend*
    bool is_main = false;
    bool adopted = false;       // adopt(): a record for a context this backend did not create (no stack of its own)
    // Sanitizer bookkeeping
    const void* asan_bottom = nullptr;
    std::size_t asan_size = 0;
    void* tsan = nullptr;       // the TSan fiber this backend created (destroyed with the record)
    void* tsan_resume = nullptr;  // the TSan fiber that was current when this context last switched away
#if NGB_SCHED_HAVE_THREADS
    // Threads backend
    pthread_t th{};
    bool has_thread = false;
    std::mutex m;
    std::condition_variable cv;
    bool go = false;
    bool cancel = false;
    bool started = false;
#endif
};

namespace {

class AsmBackend final : public FiberBackend {
public:
    AsmBackend() {
        main_.is_main = true;
        main_.owner = this;
#ifdef NGB_TSAN
        main_.tsan = __tsan_get_current_fiber();
#endif
    }
    ~AsmBackend() override = default;
    BackendKind kind() const override { return BackendKind::Asm; }
    Fiber* main_fiber() override { return &main_; }

    Fiber* create(void (*fn)(void*), void* arg, std::size_t stack_size) override {
        Fiber* f = new (std::nothrow) Fiber;
        if (!f) return nullptr;
        if (stack_size < 64 * 1024) stack_size = 64 * 1024;
#if defined(__SWITCH__)
        // Heap pages mapped into the stack region with unmapped guard space on both sides (virtmemFindStack), so an
        // overflow faults instead of corrupting the heap: the same steps as libnx's threadCreate.
        stack_size = (stack_size + 0xFFF) & ~std::size_t(0xFFF);
        f->mem = memalign(0x1000, stack_size);  // newlib
        if (!f->mem) { delete f; return nullptr; }
        f->mem_size = stack_size;
        virtmemLock();
        f->mirror = virtmemFindStack(stack_size, kGuardBytes);
        const Result rc = f->mirror ? svcMapMemory(f->mirror, f->mem, stack_size) : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        virtmemUnlock();
        if (R_FAILED(rc)) {
            std::free(f->mem);
            delete f;
            return nullptr;
        }
        f->stack_lo = f->mirror;
#else
        const std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        stack_size = (stack_size + page - 1) & ~(page - 1);
        f->mem_size = stack_size + page;  // one guard page below the stack catches overflow
        f->mem = mmap(nullptr, f->mem_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (f->mem == MAP_FAILED) { delete f; return nullptr; }
        mprotect(f->mem, page, PROT_NONE);
        f->stack_lo = static_cast<char*>(f->mem) + page;
#endif
        f->stack_size = stack_size;
        f->fn = fn;
        f->arg = arg;
        f->owner = this;
        f->asan_bottom = f->stack_lo;
        f->asan_size = f->stack_size;
        auto top = (reinterpret_cast<std::uintptr_t>(f->stack_lo) + stack_size) & ~std::uintptr_t(15);
#if defined(__aarch64__)
        auto* frame = reinterpret_cast<std::uint64_t*>(top - kFrameBytes);
        std::memset(frame, 0, kFrameBytes);
        frame[0] = reinterpret_cast<std::uint64_t>(f);                                    // x19
        frame[11] = reinterpret_cast<std::uint64_t>(reinterpret_cast<void*>(&ngb_fiber_start));  // x30
#else
        // After the final `ret` sp = frame + 64 must be 16-byte aligned so that `call` inside ngb_fiber_start
        // enters ngb_fiber_entry_c with the SysV alignment.
        auto* frame = reinterpret_cast<std::uint64_t*>(top - 16 - kFrameBytes);
        std::memset(frame, 0, kFrameBytes);
        const std::uint32_t mx = 0x1F80, cw = 0x037F;
        std::memcpy(reinterpret_cast<char*>(frame), &mx, 4);
        std::memcpy(reinterpret_cast<char*>(frame) + 4, &cw, 4);
        frame[5] = reinterpret_cast<std::uint64_t>(f);                                    // rbx
        frame[7] = reinterpret_cast<std::uint64_t>(reinterpret_cast<void*>(&ngb_fiber_start));  // return address
#endif
        f->sp = frame;
#ifdef NGB_TSAN
        f->tsan = __tsan_create_fiber(0);
#endif
        return f;
    }

    // Sanitizer stacks. A context may leave on a stack other than the one this backend gave it (a guest thread that
    // entered a guest fiber of another backend instance, rt_fibers.cpp), so every switch records what the sanitizers
    // say the departing context really ran on: ASan's previous stack bounds (finish_switch_fiber, on arrival) and
    // TSan's current fiber (before leaving). Switching back then names the right stack.
    void switch_to(Fiber* from, Fiber* to) override {
        last_from_ = from;
#ifdef NGB_ASAN
        void* fake = nullptr;
        __sanitizer_start_switch_fiber(&fake, to->asan_bottom, to->asan_size);
#endif
#ifdef NGB_TSAN
        from->tsan_resume = __tsan_get_current_fiber();
        __tsan_switch_to_fiber(to->tsan_resume ? to->tsan_resume : to->tsan, 0);
#endif
        ngb_fiber_swap(&from->sp, to->sp);
#ifdef NGB_ASAN
        const void* b = nullptr;
        std::size_t s = 0;
        __sanitizer_finish_switch_fiber(fake, &b, &s);
        learn(b, s);
#endif
    }

    void exit_to(Fiber* from, Fiber* to) override {
        last_from_ = from;
#ifdef NGB_ASAN
        __sanitizer_start_switch_fiber(nullptr, to->asan_bottom, to->asan_size);
#endif
#ifdef NGB_TSAN
        __tsan_switch_to_fiber(to->tsan_resume ? to->tsan_resume : to->tsan, 0);
#endif
        // Save into the heap Fiber, never a local: start_switch_fiber(nullptr, ...) has just released this frame's
        // ASan fake stack (detect_stack_use_after_return), so a stack slot here may already be unmapped.
        ngb_fiber_swap(&from->sp, to->sp);
        std::fprintf(stderr, "ngb-sched: a finished fiber was resumed\n");
        std::abort();
    }

    Fiber* adopt() override {
        Fiber* f = new (std::nothrow) Fiber;
        if (!f) return nullptr;
        f->owner = this;
        f->adopted = true;  // asan_bottom stays null: switch_to learns the bounds when this context first leaves
#ifdef NGB_TSAN
        f->tsan_resume = __tsan_get_current_fiber();
#endif
        return f;
    }

    void destroy(Fiber* f) override {
        if (!f || f->is_main) return;
#ifdef NGB_TSAN
        if (f->tsan && !f->adopted) __tsan_destroy_fiber(f->tsan);
#endif
        if (f->adopted) {  // nothing of ours but the record
            delete f;
            return;
        }
#if defined(__SWITCH__)
        svcUnmapMemory(f->mirror, f->mem, f->mem_size);
        std::free(f->mem);
#else
#ifdef NGB_ASAN
        // Frames left on a dead fiber's stack keep their redzones; clear them so a later mapping at the same address
        // does not inherit stale poison.
        __asan_unpoison_memory_region(f->stack_lo, f->stack_size);
#endif
        munmap(f->mem, f->mem_size);
#endif
        delete f;
    }

    void entered(Fiber* self) {
#ifdef NGB_ASAN
        const void* b = nullptr;
        std::size_t s = 0;
        __sanitizer_finish_switch_fiber(nullptr, &b, &s);
        learn(b, s);
#endif
        (void)self;
    }

private:
#ifdef NGB_ASAN
    // The departed context ran on [b, b + s): ASan's previous stack, which is what we last told it on the way in or
    // what another backend instance told it since (a nested fiber switch). Resuming the context names that stack.
    void learn(const void* b, std::size_t s) {
        if (!last_from_ || !b) return;
        last_from_->asan_bottom = b;
        last_from_->asan_size = s;
    }
#endif
    Fiber main_;
    Fiber* last_from_ = nullptr;
};

}  // namespace
}  // namespace ngb::sched

// used: only the asm trampolines above call it, which link-time optimisation cannot see (ADR 0026).
extern "C" __attribute__((used)) void ngb_fiber_entry_c(void* p) {
    auto* f = static_cast<ngb::sched::Fiber*>(p);
    static_cast<ngb::sched::AsmBackend*>(f->owner)->entered(f);
    f->fn(f->arg);
    std::fprintf(stderr, "ngb-sched: fiber entry returned on the asm backend\n");
    std::abort();
}

#else  // no asm backend on this host

namespace ngb::sched {
struct Fiber {
#if NGB_SCHED_HAVE_THREADS
    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    bool is_main = false;
    pthread_t th{};
    bool has_thread = false;
    std::mutex m;
    std::condition_variable cv;
    bool go = false;
    bool cancel = false;
    bool started = false;
#endif
};
}  // namespace ngb::sched
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Threads backend (host only)
// ---------------------------------------------------------------------------------------------------------------------
namespace ngb::sched {
namespace {

#if NGB_SCHED_HAVE_THREADS
class ThreadsBackend final : public FiberBackend {
public:
    ThreadsBackend() { main_.is_main = true; }
    ~ThreadsBackend() override = default;
    BackendKind kind() const override { return BackendKind::Threads; }
    Fiber* main_fiber() override { return &main_; }

    Fiber* create(void (*fn)(void*), void* arg, std::size_t stack_size) override {
        Fiber* f = new (std::nothrow) Fiber;
        if (!f) return nullptr;
        f->fn = fn;
        f->arg = arg;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        if (stack_size < 256 * 1024) stack_size = 256 * 1024;
        pthread_attr_setstacksize(&attr, stack_size);
        const int rc = pthread_create(&f->th, &attr, &ThreadsBackend::thread_main, f);
        pthread_attr_destroy(&attr);
        if (rc != 0) { delete f; return nullptr; }
        f->has_thread = true;
        return f;
    }

    void switch_to(Fiber* from, Fiber* to) override {
        wake(to);
        std::unique_lock<std::mutex> lk(from->m);
        from->cv.wait(lk, [from] { return from->go; });
        from->go = false;
    }

    void exit_to(Fiber*, Fiber* to) override { wake(to); }

    void destroy(Fiber* f) override {
        if (!f || f->is_main) return;
        {
            std::lock_guard<std::mutex> lk(f->m);
            if (!f->started) { f->cancel = true; f->go = true; }
        }
        f->cv.notify_one();
        if (f->has_thread) pthread_join(f->th, nullptr);
        delete f;
    }

private:
    // Notify under the lock: once `to` runs it may finish and be destroyed by another fiber's host thread, so the
    // waker must not touch to->cv after releasing to->m (TSan found this on Linux).
    static void wake(Fiber* to) {
        std::lock_guard<std::mutex> lk(to->m);
        to->go = true;
        to->cv.notify_one();
    }
    static void* thread_main(void* p) {
        auto* f = static_cast<Fiber*>(p);
        {
            std::unique_lock<std::mutex> lk(f->m);
            f->cv.wait(lk, [f] { return f->go; });
            f->go = false;
            if (f->cancel) return nullptr;
            f->started = true;
        }
        f->fn(f->arg);
        return nullptr;
    }
    Fiber main_;
};
#endif

}  // namespace

std::unique_ptr<FiberBackend> make_backend(BackendKind k) {
#if NGB_SCHED_HAVE_ASM
    if (k == BackendKind::Asm) return std::unique_ptr<FiberBackend>(new AsmBackend);
#endif
#if NGB_SCHED_HAVE_THREADS
    if (k == BackendKind::Threads) return std::unique_ptr<FiberBackend>(new ThreadsBackend);
#endif
    (void)k;
    return nullptr;
}

}  // namespace ngb::sched
