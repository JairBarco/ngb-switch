/* SPDX-License-Identifier: GPL-3.0-or-later
 * Prelude force-included (-include) into every lifted C file of a game build: tools/host-boot/build.sh and the
 * Switch Makefile's GEN_CFLAGS. It includes the generated types header first (include-guarded, so the generated
 * file's own #include is a no-op) and then redefines two of the toolkit's hooks. Nothing from the toolkit is copied
 * and the generated code is not edited (ADR 0022).
 *
 *   RECOMP_ENTRY  every lifted function's first statement. The toolkit's macro calls recomp_capture_entry() out of
 *                 line on every entry while the entry checkpoint is armed (ADR 0023). Here the countdown is inline:
 *                 one global decrement and a not-taken branch, and only every Nth entry (N = 64 in the boot) calls
 *                 ngb_rt_entry_slow(). Disarmed, the counter starts at INT32_MAX and the call is never reached in
 *                 practice. A plain global, not TLS: one host thread runs guest code at a time (ADR 0009 B4).
 *   RECOMP_SPIN   busy-wait back edge. The toolkit pauses every 1024 iterations through a __thread counter; here
 *                 every 64 (NGB_SPIN_MASK), with a plain static per site (no TLS helper on the Switch's -mtp=soft).
 *                 Measured in docs/perf/FRAME_BUDGET.md (section G1).
 *
 *   XMM_*         packed SSE helpers (addps, mulps, shufps, movaps loads and stores, ...). On AArch64 the generated
 *                 header's per-lane loops are replaced by NEON with x86-exact results (ngb_gen_sse.h, ADR 0030 item
 *                 4); NGB_SSE_NEON=0 keeps the toolkit's helpers.
 *   MMX_*         MMX integer helpers (paddw, packuswb, pavgb, psraw, ...): NEON on AArch64, bit-exact
 *                 (ngb_gen_mmx.h); NGB_MMX_NEON=0 keeps the toolkit's lane loops.
 *
 * A/B knobs (measurement only): -DNGB_ENTRY_TOOLKIT=1 keeps the toolkit's out-of-line RECOMP_ENTRY,
 * -DNGB_SPIN_MASK=1023u the toolkit's spin interval (NGB_PERF_SPIN_MASK is accepted as an alias).
 *
 * Local perf counters (NGB_PERF, ngb_perf.h; off by default and compiled out):
 *   level 1  RECOMP_ENTRY counts lifted calls, RECOMP_SPIN every back edge.
 *   level 2  g_xbox_mem_offset becomes a counting call, so every MEMn/PUSH32/POP32/XMM access through XBOX_PTR is
 *            counted, in 32-bit units for XMM (four per 16-byte access) and one per MMX 8-byte access.
 *
 * NGB_GLOBAL_REGS (default 1, ADR 0009 B4): the lifter's register block (g_regs, RECOMP_TLS = __thread in the
 * generated header) is a plain global. One host thread runs guest code at a time (fibers, ADR 0017/0023) and the
 * runtime keeps each guest thread's registers across switches itself (rt_gen_bridge.c), so the thread-local copy only
 * cost an indirection per access: a _tlv_get_addr call on macOS, the __aarch64_read_tp helper under the Switch's
 * -mtp=soft. Measured in gameplay in docs/perf/FRAME_BUDGET.md ("Gameplay"). rt_gen_bridge.c reads the same knob;
 * a mismatch fails at link time (TLS and non-TLS definitions of one symbol). NGB_GLOBAL_REGS=0 restores __thread
 * (the older measurement-only spelling NGB_PERF_GLOBAL_REGS=1 is still accepted). */
#ifndef NGB_GEN_PRELUDE_H
#define NGB_GEN_PRELUDE_H

/* NGB_GEN_HIDDEN=1 (the Switch Makefile's default, ADR 0026): every declaration in a lifted file, including the
 * runtime globals read on each guest access (g_xbox_mem_offset, ngb_rt_entry_left, the register block), is hidden.
 * Under -fPIE GCC otherwise reaches an extern variable through a GOT load that GNU ld does not relax; hidden makes it
 * one PC-relative address (and the TLS register block local-exec). Valid only when the lifted code and the runtime
 * are linked into one executable, which the NRO and the host harness are. -fvisibility=hidden alone does not do
 * this: it changes definitions, not declarations. */
#if defined(NGB_GEN_HIDDEN) && NGB_GEN_HIDDEN
/* The C library comes first, outside the pragma: on a host with a shared libc (the macOS harness) its data symbols
 * (stderr) must keep default visibility. These are the system headers the generated code includes. */
#include <math.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma GCC visibility push(hidden)
#endif

#include "ngb_perf.h"

#if !defined(NGB_GLOBAL_REGS) && defined(NGB_PERF_GLOBAL_REGS)
#define NGB_GLOBAL_REGS NGB_PERF_GLOBAL_REGS
#endif
#ifndef NGB_GLOBAL_REGS
#define NGB_GLOBAL_REGS 1
#endif
#if NGB_GLOBAL_REGS
/* The system headers the generated code includes come first, so that only the generated header's RECOMP_TLS
 * declarations see the empty __thread below (it is undefined again after them). */
#include <math.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define __thread /* plain global: one host thread runs guest code (ADR 0009 B4, ADR 0017) */
#define NGB_GEN_UNDEF_THREAD 1
#endif

#if defined(NGB_PERF) && NGB_PERF > 0
#if NGB_PERF >= 2
ptrdiff_t ngb_perf_mem_off(void);
#define g_xbox_mem_offset ngb_perf_mem_off()
#endif
#define NGB_GEN_COUNT_ENTRY() (ngb_perf.lifted_calls++)
#define NGB_GEN_COUNT_SPIN() (ngb_perf.spin_edges++)
#else
#define NGB_GEN_COUNT_ENTRY() ((void)0)
#define NGB_GEN_COUNT_SPIN() ((void)0)
#endif

/* Guest base in a local (ADR 0041 R1, NGB_BASE_LOCAL, default 1). Every guest access adds g_xbox_mem_offset, a global.
 * Under -fno-strict-aliasing a guest store may alias it, so the compiler reloads it after every store (one load per
 * access). With NGB_BASE_LOCAL, RECOMP_ENTRY (every lifted function's first statement) copies it into a const local
 * whose address never escapes, and every accessor reads the base through NGB_MB: inside a lifted function that is
 * the local (a register), anywhere else (helpers, tests) the global through a file-scope pointer. The base is set
 * once before guest code runs and never changes (recomp_types.h), so the copy is exact. NGB_PERF >= 2 counts base
 * reads and keeps the global. NGB_BASE_LOCAL=0 restores the global everywhere. A fixed register (-ffixed-x28) was
 * not taken: every object, libnx callbacks and new threads would have to agree on it, which no host test can show. */
#ifndef NGB_BASE_LOCAL
#define NGB_BASE_LOCAL 1
#endif
#if defined(NGB_PERF) && NGB_PERF >= 2
#undef NGB_BASE_LOCAL
#define NGB_BASE_LOCAL 0
#endif

/* The generated files define RECOMP_GENERATED_CODE before their include; it must be set before the guarded header
 * is first seen, or the register-name aliases are skipped. recomp_dispatch.c does not set it and uses no register
 * names, so setting it for every file is harmless. */
#ifndef RECOMP_GENERATED_CODE
#define RECOMP_GENERATED_CODE
#endif

/* Packed SSE as NEON (ngb_gen_sse.h, ADR 0030 item 4): on AArch64 hosts the generated header's packed helpers are
 * renamed out of the way while it is read (ngb_tk_<name>, defined and unused) and ngb_gen_sse.h defines the names
 * again after it. NGB_SSE_NEON=0 keeps the toolkit's helpers. Other hosts keep them too (x86-64 has its own
 * intrinsics there). */
#ifndef NGB_SSE_NEON
#if defined(__aarch64__)
#define NGB_SSE_NEON 1
#else
#define NGB_SSE_NEON 0
#endif
#endif
#if NGB_SSE_NEON
#define XMM_ADD ngb_tk_XMM_ADD
#define XMM_SUB ngb_tk_XMM_SUB
#define XMM_MUL ngb_tk_XMM_MUL
#define XMM_DIV ngb_tk_XMM_DIV
#define XMM_MIN ngb_tk_XMM_MIN
#define XMM_MAX ngb_tk_XMM_MAX
#define XMM_SQRT ngb_tk_XMM_SQRT
#define XMM_RCP ngb_tk_XMM_RCP
#define XMM_RSQRT ngb_tk_XMM_RSQRT
#define XMM_AND ngb_tk_XMM_AND
#define XMM_OR ngb_tk_XMM_OR
#define XMM_XOR ngb_tk_XMM_XOR
#define XMM_ANDN ngb_tk_XMM_ANDN
#define XMM_CMP_EQ ngb_tk_XMM_CMP_EQ
#define XMM_CMP_LT ngb_tk_XMM_CMP_LT
#define XMM_CMP_LE ngb_tk_XMM_CMP_LE
#define XMM_CMP_NEQ ngb_tk_XMM_CMP_NEQ
#define XMM_CMP_PRED ngb_tk_XMM_CMP_PRED
#define XMM_MOVEMASK ngb_tk_XMM_MOVEMASK
#define XMM_UNPACK_LOW ngb_tk_XMM_UNPACK_LOW
#define XMM_UNPACK_HIGH ngb_tk_XMM_UNPACK_HIGH
#define XMM_SHUFFLE ngb_tk_XMM_SHUFFLE
#define XMM_MOVE_LOW_TO_HIGH ngb_tk_XMM_MOVE_LOW_TO_HIGH
#define XMM_MOVE_HIGH_TO_LOW ngb_tk_XMM_MOVE_HIGH_TO_LOW
#define XMM_MEM ngb_tk_XMM_MEM
#define XMM_STORE ngb_tk_XMM_STORE
#endif

/* MMX as NEON (ngb_gen_mmx.h): on AArch64 the generated header's lane-at-a-time MMX helpers are renamed out of the
 * way while it is read (ngb_tk_MMX_<name>, defined and unused) and ngb_gen_mmx.h defines the names again after it, one
 * NEON instruction each, bit-exact. NGB_MMX_NEON=0 keeps the toolkit's helpers. */
#ifndef NGB_MMX_NEON
#if defined(__aarch64__)
#define NGB_MMX_NEON 1
#else
#define NGB_MMX_NEON 0
#endif
#endif
#if NGB_MMX_NEON
#define MMX_PADDB ngb_tk_MMX_PADDB
#define MMX_PADDW ngb_tk_MMX_PADDW
#define MMX_PADDD ngb_tk_MMX_PADDD
#define MMX_PSUBB ngb_tk_MMX_PSUBB
#define MMX_PSUBW ngb_tk_MMX_PSUBW
#define MMX_PSUBD ngb_tk_MMX_PSUBD
#define MMX_PADDSB ngb_tk_MMX_PADDSB
#define MMX_PADDSW ngb_tk_MMX_PADDSW
#define MMX_PSUBSB ngb_tk_MMX_PSUBSB
#define MMX_PSUBSW ngb_tk_MMX_PSUBSW
#define MMX_PADDUSB ngb_tk_MMX_PADDUSB
#define MMX_PADDUSW ngb_tk_MMX_PADDUSW
#define MMX_PSUBUSB ngb_tk_MMX_PSUBUSB
#define MMX_PSUBUSW ngb_tk_MMX_PSUBUSW
#define MMX_PMULLW ngb_tk_MMX_PMULLW
#define MMX_PMULHW ngb_tk_MMX_PMULHW
#define MMX_PAVGB ngb_tk_MMX_PAVGB
#define MMX_PAVGW ngb_tk_MMX_PAVGW
#define MMX_PMINSW ngb_tk_MMX_PMINSW
#define MMX_PMAXSW ngb_tk_MMX_PMAXSW
#define MMX_PCMPEQB ngb_tk_MMX_PCMPEQB
#define MMX_PCMPEQW ngb_tk_MMX_PCMPEQW
#define MMX_PCMPEQD ngb_tk_MMX_PCMPEQD
#define MMX_PCMPGTB ngb_tk_MMX_PCMPGTB
#define MMX_PCMPGTW ngb_tk_MMX_PCMPGTW
#define MMX_PCMPGTD ngb_tk_MMX_PCMPGTD
#define MMX_PMADDWD ngb_tk_MMX_PMADDWD
#define MMX_PUNPCKLBW ngb_tk_MMX_PUNPCKLBW
#define MMX_PUNPCKHBW ngb_tk_MMX_PUNPCKHBW
#define MMX_PUNPCKLWD ngb_tk_MMX_PUNPCKLWD
#define MMX_PUNPCKHWD ngb_tk_MMX_PUNPCKHWD
#define MMX_PUNPCKLDQ ngb_tk_MMX_PUNPCKLDQ
#define MMX_PUNPCKHDQ ngb_tk_MMX_PUNPCKHDQ
#define MMX_PACKSSWB ngb_tk_MMX_PACKSSWB
#define MMX_PACKUSWB ngb_tk_MMX_PACKUSWB
#define MMX_PACKSSDW ngb_tk_MMX_PACKSSDW
#define MMX_PSADBW ngb_tk_MMX_PSADBW
#define MMX_PSLLW ngb_tk_MMX_PSLLW
#define MMX_PSRLW ngb_tk_MMX_PSRLW
#define MMX_PSRAW ngb_tk_MMX_PSRAW
#define MMX_PSLLD ngb_tk_MMX_PSLLD
#define MMX_PSRLD ngb_tk_MMX_PSRLD
#define MMX_PSRAD ngb_tk_MMX_PSRAD
#endif

/* Console memory layout (NGB_CONSOLE_MEM; default on under __SWITCH__, -DNGB_CONSOLE_MEM=1 for the host harness's
 * console-faithful build). Horizon has no reserved 4 GiB guest space and no fault handler: the guest window is
 * kshim's own allocation, so host = base + va is only memory for va inside it. Every guest access then goes through
 * ngb_xptr (below): one compare against NGB_CONSOLE_WINDOW, and out-of-window addresses take ngb_xslow
 * (rt_runtime.cpp), which serves the kernel alias at 0x80000000 (contiguous memory), the kernel's PE header page
 * and, for anything else, a scratch page with a log line, never a wild host address. The generated header's two
 * inline MMX helpers bind XBOX_PTR when it is read, so they are renamed out of the way and defined again after. */
#if !defined(NGB_CONSOLE_MEM) && defined(__SWITCH__)
#define NGB_CONSOLE_MEM 1
#endif
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM
#define MMX_MEM ngb_tk_MMX_MEM
#define MMX_STORE ngb_tk_MMX_STORE
#endif

#if defined(NGB_GEN_TYPES_H)
#include NGB_GEN_TYPES_H
#define NGB_GEN_HAVE_TYPES 1
#elif defined(__has_include)
#if __has_include("recomp_types.h")
#include "recomp_types.h"
#define NGB_GEN_HAVE_TYPES 1
#endif
#endif
#if defined(NGB_GEN_UNDEF_THREAD)
#undef __thread
#undef NGB_GEN_UNDEF_THREAD
#endif

/* NGB_MB: the guest base as the accessors read it (NGB_BASE_LOCAL above). NGB_BASE_DECL() declares the local copy;
 * RECOMP_ENTRY runs it. The local pointer shadows the file-scope one, so code outside a lifted function is unchanged. */
#if NGB_BASE_LOCAL && defined(XBOX_PTR)
static ptrdiff_t *const ngb_mbp __attribute__((unused)) = &g_xbox_mem_offset;
#define NGB_MB (*ngb_mbp)
#define NGB_BASE_DECL() const ptrdiff_t ngb_mb_l = g_xbox_mem_offset; \
    const ptrdiff_t *const ngb_mbp __attribute__((unused)) = &ngb_mb_l;
#else
#define NGB_MB g_xbox_mem_offset
#define NGB_BASE_DECL()
#endif
#if NGB_BASE_LOCAL && defined(XBOX_PTR) && !(defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM)
/* Host layout: the generated header's own shape over NGB_MB (the console layout redefines it below). */
#undef XBOX_PTR
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + NGB_MB)
#endif

/* Guest RAM without volatile (ADR 0041 R2, NGB_GUEST_VOLATILE, default 0). The generated MEMn macros make every
 * guest access volatile, so the compiler may not keep a loaded value, merge accesses or drop a store that is
 * overwritten before anything can read it. One host thread runs all guest code, and everything that can observe guest
 * memory from outside a lifted function is reached through a call (kernel calls, the device bus, fiber switches,
 * the entry checkpoint, spin pauses), and a compiler emits every pending store before an opaque call and reloads
 * after it, as with volatile. What stays volatile: the device paths of the MMIO accessors (NGB_VMEMn: a bus miss
 * still performs the lifter's own access), locked operations (RECOMP_ATOMIC_*, their own volatile casts) and the
 * SSE helpers' per-lane device fallback. Memory written by another host thread (the async pusher's semaphores and
 * notifiers) is polled by guest loops: every loop back edge (tools/ngbtool/backedge.py) and every spin site carry
 * NGB_BACK_EDGE(), a compiler barrier, so each iteration reads memory again, as volatile did, while a loop body keeps
 * the freedom inside one pass. NGB_GUEST_VOLATILE=1 restores volatile and turns the barriers off. */
#ifndef NGB_GUEST_VOLATILE
#define NGB_GUEST_VOLATILE 0
#endif
#if NGB_GUEST_VOLATILE
#define NGB_GV volatile
#define NGB_BACK_EDGE() ((void)0)
#else
#define NGB_GV
#define NGB_BACK_EDGE() __asm__ __volatile__("" ::: "memory")
#endif
#if defined(XBOX_PTR) && defined(MEM32)
#define NGB_VMEM8(addr) (*(volatile uint8_t *)XBOX_PTR(addr))
#define NGB_VMEM16(addr) (*(volatile uint16_t *)XBOX_PTR(addr))
#define NGB_VMEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))
#undef MEM8
#undef MEM16
#undef MEM32
#undef SMEM8
#undef SMEM16
#undef SMEM32
#undef SMEM64
#undef MEMF
#undef MEMD
#define MEM8(addr) (*(NGB_GV uint8_t *)XBOX_PTR(addr))
#define MEM16(addr) (*(NGB_GV uint16_t *)XBOX_PTR(addr))
#define MEM32(addr) (*(NGB_GV uint32_t *)XBOX_PTR(addr))
#define SMEM8(addr) (*(NGB_GV int8_t *)XBOX_PTR(addr))
#define SMEM16(addr) (*(NGB_GV int16_t *)XBOX_PTR(addr))
#define SMEM32(addr) (*(NGB_GV int32_t *)XBOX_PTR(addr))
#define SMEM64(addr) (*(NGB_GV int64_t *)XBOX_PTR(addr))
#define MEMF(addr) (*(NGB_GV float *)XBOX_PTR(addr))
#define MEMD(addr) (*(NGB_GV double *)XBOX_PTR(addr))
#endif

#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM
#undef MMX_MEM
#undef MMX_STORE
#if defined(XBOX_PTR)
#ifndef NGB_CONSOLE_WINDOW
#define NGB_CONSOLE_WINDOW 0x08000000u /* BootOptions::window; rt_boot refuses a smaller window in this build */
#endif
#ifndef NGB_CONSOLE_RAM
#define NGB_CONSOLE_RAM 0x04000000u /* KernelConfig::ram; a larger RAM's alias tail is served by ngb_xslow */
#endif
uint8_t *ngb_xslow(uint32_t va);
/* Contiguous memory (MmAllocateContiguousMemory, the NV2A push buffer and textures) is addressed through the
 * 0x80000000 alias: hot (about 14 million accesses per guest second in gameplay), so the alias above the kernel PE
 * header page is folded inline with one compare (NGB_ALIAS_FAST). The first 64 KiB of the alias, the header page
 * [0x80010000, +0x50000) (its own memory, guest_mem.hpp kKernelImage) and the rest go to ngb_xslow. */
#define NGB_ALIAS_FAST(a) ((uint32_t)(a) - 0x80060000u < NGB_CONSOLE_RAM - 0x60000u)
/* The RAM alias folded onto the window (ADR 0041 R4, NGB_ALIAS_MASK, default 1): a & 0x7FFFFFFF maps
 * [0x80060000, 0x80000000 + RAM) onto the window's [0x60000, RAM). Used by the register-based accesses of R3b
 * (NGB_RB_ALIAS below): a base register in that alias range, at least the 64 KiB slack below its end, takes one
 * compare on the register (shared by every access through it, as the window test is) and base + (reg & 0x7FFFFFFF) +
 * disp. Contiguous memory (push buffer, textures) is reached this way; before, those accesses failed the register's
 * window test and paid the whole-address window and alias tests as well. The alias's first 0x60000 bytes stay on the
 * cold path (0x8001xxxx is the kernel header page, its own memory: the ADR 0036 abort case, so no wider mask), as do
 * the alias tail, devices and strays. */
#ifndef NGB_ALIAS_MASK
#define NGB_ALIAS_MASK 1
#endif
#define NGB_FOLD_PTR(mb, a) ((uintptr_t)(((uint32_t)(a)) & 0x7FFFFFFFu) + (mb))
_Static_assert(NGB_CONSOLE_RAM <= NGB_CONSOLE_WINDOW, "the folded alias must lie inside the window");
static inline uintptr_t ngb_xptr_b(ptrdiff_t mb, uint32_t a) {
    if (__builtin_expect(a < NGB_CONSOLE_WINDOW, 1)) return (uintptr_t)a + mb;
    if (__builtin_expect(NGB_ALIAS_FAST(a), 1)) return (uintptr_t)(a - 0x80000000u) + mb;
    return (uintptr_t)ngb_xslow(a);
}
#define ngb_xptr(a) ngb_xptr_b(NGB_MB, (uint32_t)(a))
#undef XBOX_PTR
#define XBOX_PTR(addr) ngb_xptr_b(NGB_MB, (uint32_t)(addr))
/* Stack accesses (esp-relative, NGB_STK_* from mmioclassify.py, and PUSH32/POP32) skip the check: guest stacks come
 * from MemoryManager::create_stack, which hands out window VAs (never the alias), and they are about half of all
 * accesses. Same text as the generated header's PUSH32/POP32 otherwise. */
#define NGB_STACK_PTR(addr) ((uintptr_t)(uint32_t)(addr) + NGB_MB)
#if defined(PUSH32)
#undef PUSH32
#define PUSH32(sp, val) do { uint32_t _pv = (uint32_t)(val); (sp) -= 4; *(NGB_GV uint32_t *)NGB_STACK_PTR(sp) = _pv; \
    } while (0)
#endif
#if defined(POP32)
#undef POP32
#define POP32(sp, dst) do { (dst) = *(NGB_GV uint32_t *)NGB_STACK_PTR(sp); (sp) += 4; } while (0)
#endif
/* Block string operations (mmioclassify.rewrite_blocks): no pointer (0) outside the window and the folded alias, so
 * NGB_BLOCK_PLAIN fails and the guarded element loop runs; no slow-path call for merely computing the pointer. */
static inline uintptr_t ngb_block_ptr_b(ptrdiff_t mb, uint32_t a) {
    if (__builtin_expect(a < NGB_CONSOLE_WINDOW, 1)) return (uintptr_t)a + mb;
    if (a - 0x80000000u < 0x10000u || NGB_ALIAS_FAST(a)) return (uintptr_t)(a - 0x80000000u) + mb;
    return 0;
}
#define NGB_BLOCK_PTR(addr) ngb_block_ptr_b(NGB_MB, (uint32_t)(addr))
#if defined(RECOMP_MMX_DEFINED)
static inline RecompMmx ngb_mmx_mem_b(ptrdiff_t mb, uint32_t addr) {
    RecompMmx r; memcpy(&r, (const void *)ngb_xptr_b(mb, addr), 8); return r; }
static inline void ngb_mmx_store_b(ptrdiff_t mb, uint32_t addr, RecompMmx v) {
    memcpy((void *)ngb_xptr_b(mb, addr), &v, 8); }
#define MMX_MEM(addr) ngb_mmx_mem_b(NGB_MB, (uint32_t)(addr))
#define MMX_STORE(addr, v) ngb_mmx_store_b(NGB_MB, (uint32_t)(addr), (v))
#endif
#endif
#endif

#ifndef NGB_STACK_PTR
#define NGB_STACK_PTR(addr) XBOX_PTR(addr)
#endif
#ifndef NGB_BLOCK_PTR
#define NGB_BLOCK_PTR(addr) XBOX_PTR(addr)
#endif
/* esp-relative accesses as renamed by mmioclassify.py (mode all): the generated macros' shape over NGB_STACK_PTR. */
#define NGB_STK_MEM8(addr) (*(NGB_GV uint8_t *)NGB_STACK_PTR(addr))
#define NGB_STK_MEM16(addr) (*(NGB_GV uint16_t *)NGB_STACK_PTR(addr))
#define NGB_STK_MEM32(addr) (*(NGB_GV uint32_t *)NGB_STACK_PTR(addr))
#define NGB_STK_SMEM8(addr) (*(NGB_GV int8_t *)NGB_STACK_PTR(addr))
#define NGB_STK_SMEM16(addr) (*(NGB_GV int16_t *)NGB_STACK_PTR(addr))
#define NGB_STK_SMEM32(addr) (*(NGB_GV int32_t *)NGB_STACK_PTR(addr))
#define NGB_STK_SMEM64(addr) (*(NGB_GV int64_t *)NGB_STACK_PTR(addr))
#define NGB_STK_MEMF(addr) (*(NGB_GV float *)NGB_STACK_PTR(addr))
#define NGB_STK_MEMD(addr) (*(NGB_GV double *)NGB_STACK_PTR(addr))

#if NGB_SSE_NEON
#undef XMM_ADD
#undef XMM_SUB
#undef XMM_MUL
#undef XMM_DIV
#undef XMM_MIN
#undef XMM_MAX
#undef XMM_SQRT
#undef XMM_RCP
#undef XMM_RSQRT
#undef XMM_AND
#undef XMM_OR
#undef XMM_XOR
#undef XMM_ANDN
#undef XMM_CMP_EQ
#undef XMM_CMP_LT
#undef XMM_CMP_LE
#undef XMM_CMP_NEQ
#undef XMM_CMP_PRED
#undef XMM_MOVEMASK
#undef XMM_UNPACK_LOW
#undef XMM_UNPACK_HIGH
#undef XMM_SHUFFLE
#undef XMM_MOVE_LOW_TO_HIGH
#undef XMM_MOVE_HIGH_TO_LOW
#undef XMM_MEM
#undef XMM_STORE
#define NGB_SSE_DEFINE_XMM 1
#endif
#if NGB_MMX_NEON
#undef MMX_PADDB
#undef MMX_PADDW
#undef MMX_PADDD
#undef MMX_PSUBB
#undef MMX_PSUBW
#undef MMX_PSUBD
#undef MMX_PADDSB
#undef MMX_PADDSW
#undef MMX_PSUBSB
#undef MMX_PSUBSW
#undef MMX_PADDUSB
#undef MMX_PADDUSW
#undef MMX_PSUBUSB
#undef MMX_PSUBUSW
#undef MMX_PMULLW
#undef MMX_PMULHW
#undef MMX_PAVGB
#undef MMX_PAVGW
#undef MMX_PMINSW
#undef MMX_PMAXSW
#undef MMX_PCMPEQB
#undef MMX_PCMPEQW
#undef MMX_PCMPEQD
#undef MMX_PCMPGTB
#undef MMX_PCMPGTW
#undef MMX_PCMPGTD
#undef MMX_PMADDWD
#undef MMX_PUNPCKLBW
#undef MMX_PUNPCKHBW
#undef MMX_PUNPCKLWD
#undef MMX_PUNPCKHWD
#undef MMX_PUNPCKLDQ
#undef MMX_PUNPCKHDQ
#undef MMX_PACKSSWB
#undef MMX_PACKUSWB
#undef MMX_PACKSSDW
#undef MMX_PSADBW
#undef MMX_PSLLW
#undef MMX_PSRLW
#undef MMX_PSRAW
#undef MMX_PSLLD
#undef MMX_PSRLD
#undef MMX_PSRAD
#if defined(RECOMP_MMX_DEFINED)
#define NGB_MMX_DEFINE 1
#include "ngb_gen_mmx.h"
#endif
#endif
/* The vector forms (NGB_V_*) on every GCC/Clang host, for promoted functions (tools/ngbtool/regpromote.py). */
#if defined(RECOMP_XMM_DEFINED) && defined(XBOX_PTR) && defined(__GNUC__)
#include "ngb_gen_sse.h"
#endif

#ifdef NGB_GEN_HAVE_TYPES

/* rt_runtime.cpp. ngb_rt_entry_left counts down to the next checkpoint; ngb_rt_entry_slow() runs it and reloads. */
extern int32_t ngb_rt_entry_left;
void ngb_rt_entry_slow(uint32_t va);
int recomp_capture_entry(uint32_t va);
extern uint32_t g_recomp_capture_va;
void recomp_spin_pause(uint32_t loop_va);

#undef RECOMP_ENTRY
#if defined(NGB_ENTRY_TOOLKIT) && NGB_ENTRY_TOOLKIT
/* The toolkit's shape (an out-of-line call per entry while armed), for A/B only. */
#define RECOMP_ENTRY(va) NGB_BASE_DECL() do { NGB_GEN_COUNT_ENTRY(); \
        if (__builtin_expect(g_recomp_capture_va != 0, 0) && recomp_capture_entry(va)) return; } while (0)
#else
#define RECOMP_ENTRY(va) NGB_BASE_DECL() do { NGB_GEN_COUNT_ENTRY(); \
        if (__builtin_expect(--ngb_rt_entry_left <= 0, 0)) ngb_rt_entry_slow(va); } while (0)
#endif

#if !defined(NGB_SPIN_MASK) && defined(NGB_PERF_SPIN_MASK)
#define NGB_SPIN_MASK NGB_PERF_SPIN_MASK
#endif
#ifndef NGB_SPIN_MASK
#define NGB_SPIN_MASK 63u
#endif
#undef RECOMP_SPIN
#define RECOMP_SPIN(va) do { static unsigned _spin; NGB_GEN_COUNT_SPIN(); NGB_BACK_EDGE(); \
    if ((++_spin & (NGB_SPIN_MASK)) == 0) recomp_spin_pause(va); } while (0)

/* Classified MMIO (tools/ngbtool/mmioclassify.py, ADR 0021 PERF-11). The post-lift stage rewrites device-register
 * accesses to these accessors so they reach the device bus without the ADR 0018 fault:
 *   ngb_mldN / ngb_mstN  direct: a constant device address. The bus is asked first; a miss performs the plain
 *                        access (MEMn), which faults exactly as an unclassified site would.
 *   ngb_gldN / ngb_gstN  guarded: a variable address. NGB_MMIO_IS() picks the bus path for device addresses and the
 *                        plain access for everything else. Default check: one range compare over 0xFD000000-
 *                        0xFEFFFFFF, where every device window lies; NGB_MMIO_GUARD_TABLE=1 reads the runtime's
 *                        page-class table instead (one byte per 4 KiB page; measured as option B in PERF-11).
 * The plain access is the generated header's own MEMn macro, so a site rewritten by mistake still does exactly what
 * the lifter emitted. Defined only when the generated header provides MEM32 (the fixture tests define their own). */
#if defined(MEM32) && defined(MEM8) && defined(MEM16)
int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t *value);
int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value);
extern uint8_t ngb_mmio_page[1u << 20];
#if defined(NGB_MMIO_GUARD_TABLE) && NGB_MMIO_GUARD_TABLE
#define NGB_MMIO_IS(a) (ngb_mmio_page[(uint32_t)(a) >> 12] != 0)
#else
#define NGB_MMIO_IS(a) ((uint32_t)((uint32_t)(a) - 0xFD000000u) < 0x02000000u)
#endif
#define NGB_MMIO_PLAIN64(a) (*(volatile uint64_t *)XBOX_PTR(a))
/* Written as conditional expressions: a macro expands to one line, where an if/else trips -Wmisleading-indentation. */
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM && defined(NGB_CONSOLE_WINDOW)
/* Console layout: the in-window test is the one compare on the hot path (it excludes the device range too); device
 * addresses go to the bus and every other out-of-window address to ngb_xslow through PLAIN. */
#define NGB_MMIO_GUARD(N, T, a, BUS, MISS) \
    (__builtin_expect((uint32_t)(a) < NGB_CONSOLE_WINDOW, 1) \
         ? (*(NGB_GV T *)((uintptr_t)(uint32_t)(a) + mb)) \
         : NGB_ALIAS_FAST(a) ? (*(NGB_GV T *)((uintptr_t)((uint32_t)(a) - 0x80000000u) + mb)) \
         : (NGB_MMIO_IS(a) ? BUS : MISS))
#define NGB_MMIO_GUARD_ST(N, T, a, v, PLAIN) \
    __builtin_expect((uint32_t)(a) < NGB_CONSOLE_WINDOW, 1) \
        ? (void)(*(NGB_GV T *)((uintptr_t)(uint32_t)(a) + mb) = v) \
        : NGB_ALIAS_FAST(a) ? (void)(*(NGB_GV T *)((uintptr_t)((uint32_t)(a) - 0x80000000u) + mb) = v) \
        : NGB_MMIO_IS(a) ? ngb_mst##N(a, v) : (void)(PLAIN(a) = v);
#else
/* Host layout: anything outside the device range is guest RAM in the reserved space (NGB_GV, R2). */
#define NGB_MMIO_GUARD(N, T, a, BUS, MISS) \
    (__builtin_expect(NGB_MMIO_IS(a), 0) ? BUS : (*(NGB_GV T *)XBOX_PTR(a)))
#define NGB_MMIO_GUARD_ST(N, T, a, v, PLAIN) \
    __builtin_expect(NGB_MMIO_IS(a), 0) ? ngb_mst##N(a, v) : (void)((*(NGB_GV T *)XBOX_PTR(a)) = v);
#endif
#define NGB_MMIO_ACCESSORS(N, T, PLAIN) \
    static inline T ngb_mld##N(uint32_t a) { uint64_t v = 0; \
        return ngb_mmio_rd(a, N / 8, &v) ? (T)v : PLAIN(a); } \
    static inline void ngb_mst##N(uint32_t a, T v) { \
        (void)(ngb_mmio_wr(a, N / 8, (uint64_t)v) || ((PLAIN(a) = v), 0)); } \
    static inline T ngb_gld##N##_b(ptrdiff_t mb, uint32_t a) { \
        const ptrdiff_t *const ngb_mbp = &mb; (void)ngb_mbp; (void)mb; \
        return NGB_MMIO_GUARD(N, T, a, ngb_mld##N(a), PLAIN(a)); } \
    static inline void ngb_gst##N##_b(ptrdiff_t mb, uint32_t a, T v) { \
        const ptrdiff_t *const ngb_mbp = &mb; (void)ngb_mbp; (void)mb; NGB_MMIO_GUARD_ST(N, T, a, v, PLAIN) }
NGB_MMIO_ACCESSORS(8, uint8_t, NGB_VMEM8)
NGB_MMIO_ACCESSORS(16, uint16_t, NGB_VMEM16)
NGB_MMIO_ACCESSORS(32, uint32_t, NGB_VMEM32)
NGB_MMIO_ACCESSORS(64, uint64_t, NGB_MMIO_PLAIN64)
#undef NGB_MMIO_ACCESSORS
#undef NGB_MMIO_GUARD
#undef NGB_MMIO_GUARD_ST
/* The guarded accessors take the base from the caller (NGB_MB: the lifted function's local, NGB_BASE_LOCAL). */
#define ngb_gld8(a) ngb_gld8_b(NGB_MB, (uint32_t)(a))
#define ngb_gld16(a) ngb_gld16_b(NGB_MB, (uint32_t)(a))
#define ngb_gld32(a) ngb_gld32_b(NGB_MB, (uint32_t)(a))
#define ngb_gld64(a) ngb_gld64_b(NGB_MB, (uint32_t)(a))
#define ngb_gst8(a, v) ngb_gst8_b(NGB_MB, (uint32_t)(a), (v))
#define ngb_gst16(a, v) ngb_gst16_b(NGB_MB, (uint32_t)(a), (v))
#define ngb_gst32(a, v) ngb_gst32_b(NGB_MB, (uint32_t)(a), (v))
#define ngb_gst64(a, v) ngb_gst64_b(NGB_MB, (uint32_t)(a), (v))
/* Range check on the base register (ADR 0041 R3b, NGB_RANGE_BASE, default 1 with R4). Most guarded accesses address
 * `reg + small constant` (x86 [reg+disp]). tools/ngbtool/rangebase.py rewrites them as ngb_gldNo(reg, disp) /
 * ngb_gstNo(reg, disp, v) for 0 <= disp < NGB_RANGE_SLACK. In the console layout the check is then on the register
 * alone: reg below NGB_RB_LIMIT (window minus slack or less) puts reg + disp inside the window, so accesses through one register
 * share one compare (the compiler CSEs it while the register is unchanged) and address base + reg with an immediate
 * offset. The slack is the window's own last 64 KiB: nothing is mapped beyond the window, and a register in it, or
 * any other address, takes the full guarded accessor on reg + disp, so the result is the same access in every case.
 * NGB_ELIDE_VERIFY=1 also computes the full checked pointer on the fast path and stops (ngb_elide_fail) if the two
 * differ. Host layout, or NGB_RANGE_BASE=0: the plain guarded accessor on reg + disp. */
/* Default on with R4 (NGB_ALIAS_MASK below adds the alias test on the register). Alone it measured +3.5 % A64
 * instructions per gameplay frame on the host proxy: registers in the RAM alias (push buffer, textures) failed the
 * register test and paid the full path out of line. */
#ifndef NGB_RANGE_BASE
#define NGB_RANGE_BASE 1
#endif
#define NGB_RANGE_SLACK 0x10000u
#if NGB_RANGE_BASE && defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM && defined(NGB_CONSOLE_WINDOW)
#if defined(NGB_ELIDE_VERIFY) && NGB_ELIDE_VERIFY
void ngb_elide_fail(uint32_t reg, uint32_t disp);
#define NGB_ELIDE_CHECK(mb, r, d) \
    (ngb_xptr_b((mb), (r) + (d)) == (uintptr_t)(mb) + (uintptr_t)(r) + (d) ? (void)0 : ngb_elide_fail((r), (d)))
#else
#define NGB_ELIDE_CHECK(mb, r, d) ((void)0)
#endif
/* The register's bound: the window minus the slack. (A power-of-two bound, 64 MiB, would make the test one tst
 * instruction, but guest heap pointers above 64 MiB then take the full path: +3 % instructions per gameplay frame on
 * the host proxy.) d is a literal at every rewritten site, so its test folds away; it keeps any other call exact. */
#ifndef NGB_RB_LIMIT
#define NGB_RB_LIMIT (NGB_CONSOLE_WINDOW - NGB_RANGE_SLACK)
#endif
_Static_assert(NGB_RB_LIMIT + NGB_RANGE_SLACK <= NGB_CONSOLE_WINDOW, "the slack must stay inside the window");
#define NGB_RB_FAST(r, d) ((d) < NGB_RANGE_SLACK && __builtin_expect((r) < NGB_RB_LIMIT, 1))
/* NGB_RB_ALIAS (R4): a register in the folded RAM alias, at least the slack below its end, keeps reg + disp in the
 * alias, which lands at base + (reg & 0x7FFFFFFF) + disp: one more test on the register, shared like the window's. */
#if NGB_ALIAS_MASK
#define NGB_RB_ALIAS(r, d) ((d) < NGB_RANGE_SLACK && \
                            __builtin_expect((r) - 0x80060000u < NGB_CONSOLE_RAM - 0x60000u - NGB_RANGE_SLACK, 1))
#else
#define NGB_RB_ALIAS(r, d) 0
#endif
/* Negative displacements (rc9, rangebase.py VERSION 2: x86 [reg - disp], lifted as `reg + -disp`, mostly ebp frame
 * slots): ngb_gldNm(reg, d) / ngb_gstNm(reg, d, v) address reg - d for 0 < d <= NGB_RANGE_SLACK. The register test is
 * the window's own range shifted up by the slack: reg in [slack, NGB_RB_LIMIT) puts reg - d in [0, NGB_RB_LIMIT),
 * inside the window, with one compare shared by every access through the register. The alias test likewise keeps
 * reg - d at or above 0x80060000. Anything else takes the full guarded accessor on reg - d (the same 32-bit address
 * the lifter's `reg + -d` computes), so the access, its fault behaviour and its value are unchanged. */
#define NGB_RB_FASTM(r, d) ((d) <= NGB_RANGE_SLACK && \
                            __builtin_expect((r) - NGB_RANGE_SLACK < NGB_RB_LIMIT - NGB_RANGE_SLACK, 1))
#if NGB_ALIAS_MASK
#define NGB_RB_ALIASM(r, d) ((d) <= NGB_RANGE_SLACK && \
                             __builtin_expect((r) - (0x80060000u + NGB_RANGE_SLACK) < NGB_CONSOLE_RAM - 0x60000u - NGB_RANGE_SLACK, 1))
#else
#define NGB_RB_ALIASM(r, d) 0
#endif
#if defined(NGB_ELIDE_VERIFY) && NGB_ELIDE_VERIFY
#define NGB_ELIDE_CHECKM(mb, r, d) \
    (ngb_xptr_b((mb), (r) - (d)) == (uintptr_t)(mb) + (uintptr_t)(r) - (d) ? (void)0 : ngb_elide_fail((r), 0u - (d)))
#else
#define NGB_ELIDE_CHECKM(mb, r, d) ((void)0)
#endif
#define NGB_RB_ACCESSORS(N, T) \
    static inline T ngb_gld##N##o_b(ptrdiff_t mb, uint32_t r, uint32_t d) { \
        if (NGB_RB_FAST(r, d)) { NGB_ELIDE_CHECK(mb, r, d); \
            return *(NGB_GV T *)((uintptr_t)mb + (uintptr_t)r + d); } \
        if (NGB_RB_ALIAS(r, d)) return *(NGB_GV T *)(NGB_FOLD_PTR(mb, r) + d); \
        return ngb_gld##N##_b(mb, r + d); } \
    static inline void ngb_gst##N##o_b(ptrdiff_t mb, uint32_t r, uint32_t d, T v) { \
        if (NGB_RB_FAST(r, d)) { NGB_ELIDE_CHECK(mb, r, d); \
            *(NGB_GV T *)((uintptr_t)mb + (uintptr_t)r + d) = v; return; } \
        if (NGB_RB_ALIAS(r, d)) { *(NGB_GV T *)(NGB_FOLD_PTR(mb, r) + d) = v; return; } \
        ngb_gst##N##_b(mb, r + d, v); } \
    static inline T ngb_gld##N##m_b(ptrdiff_t mb, uint32_t r, uint32_t d) { \
        if (NGB_RB_FASTM(r, d)) { NGB_ELIDE_CHECKM(mb, r, d); \
            return *(NGB_GV T *)((uintptr_t)mb + (uintptr_t)r - d); } \
        if (NGB_RB_ALIASM(r, d)) return *(NGB_GV T *)(NGB_FOLD_PTR(mb, r) - d); \
        return ngb_gld##N##_b(mb, r - d); } \
    static inline void ngb_gst##N##m_b(ptrdiff_t mb, uint32_t r, uint32_t d, T v) { \
        if (NGB_RB_FASTM(r, d)) { NGB_ELIDE_CHECKM(mb, r, d); \
            *(NGB_GV T *)((uintptr_t)mb + (uintptr_t)r - d) = v; return; } \
        if (NGB_RB_ALIASM(r, d)) { *(NGB_GV T *)(NGB_FOLD_PTR(mb, r) - d) = v; return; } \
        ngb_gst##N##_b(mb, r - d, v); }
#else
#define NGB_RB_ACCESSORS(N, T) \
    static inline T ngb_gld##N##o_b(ptrdiff_t mb, uint32_t r, uint32_t d) { return ngb_gld##N##_b(mb, r + d); } \
    static inline void ngb_gst##N##o_b(ptrdiff_t mb, uint32_t r, uint32_t d, T v) { ngb_gst##N##_b(mb, r + d, v); } \
    static inline T ngb_gld##N##m_b(ptrdiff_t mb, uint32_t r, uint32_t d) { return ngb_gld##N##_b(mb, r - d); } \
    static inline void ngb_gst##N##m_b(ptrdiff_t mb, uint32_t r, uint32_t d, T v) { ngb_gst##N##_b(mb, r - d, v); }
#endif
NGB_RB_ACCESSORS(8, uint8_t)
NGB_RB_ACCESSORS(16, uint16_t)
NGB_RB_ACCESSORS(32, uint32_t)
NGB_RB_ACCESSORS(64, uint64_t)
#undef NGB_RB_ACCESSORS
#define ngb_gld8o(r, d) ngb_gld8o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld16o(r, d) ngb_gld16o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld32o(r, d) ngb_gld32o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld64o(r, d) ngb_gld64o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gst8o(r, d, v) ngb_gst8o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst16o(r, d, v) ngb_gst16o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst32o(r, d, v) ngb_gst32o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst64o(r, d, v) ngb_gst64o_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gld8m(r, d) ngb_gld8m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld16m(r, d) ngb_gld16m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld32m(r, d) ngb_gld32m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gld64m(r, d) ngb_gld64m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d))
#define ngb_gst8m(r, d, v) ngb_gst8m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst16m(r, d, v) ngb_gst16m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst32m(r, d, v) ngb_gst32m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
#define ngb_gst64m(r, d, v) ngb_gst64m_b(NGB_MB, (uint32_t)(r), (uint32_t)(d), (v))
/* Block string operations (mmioclassify.rewrite_blocks): rep movs copies with memcpy only when NGB_BLOCK_PLAIN holds
 * for both host ranges, else through the lifter's guarded element loop; rep stosb is ngb_memset8. Host builds keep
 * the lifter's code (a device range there faults into the ADR 0018 handler). In the console layout a range is plain
 * when its host pointer lies in kshim's window (window or folded alias); a device or stray address is not. */
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM && defined(NGB_CONSOLE_WINDOW)
#define NGB_HOST_PLAIN(p, n) ((uintptr_t)(p) - (uintptr_t)NGB_MB <= (uintptr_t)NGB_CONSOLE_WINDOW - (n) && \
                              (n) <= NGB_CONSOLE_WINDOW)
#define NGB_BLOCK_PLAIN(d, s, n) (NGB_HOST_PLAIN(d, n) && NGB_HOST_PLAIN(s, n))
static inline void ngb_memset8_b(ptrdiff_t ngb_mb_a, uint32_t a, uint8_t v, uint32_t n) {
    const ptrdiff_t *const ngb_mbp = &ngb_mb_a; /* NGB_MB below is the caller's base */
    uint8_t *p = (uint8_t *)NGB_BLOCK_PTR(a);
    if (__builtin_expect(NGB_HOST_PLAIN(p, n), 1)) { memset(p, v, n); return; }
    (void)ngb_mbp;
    for (uint32_t i = 0; i < n; i++) ngb_gst8(a + i, v);
}
#define ngb_memset8(a, v, n) ngb_memset8_b(NGB_MB, (uint32_t)(a), (uint8_t)(v), (uint32_t)(n))
#else
#define NGB_BLOCK_PLAIN(d, s, n) 1
static inline void ngb_memset8(uint32_t a, uint8_t v, uint32_t n) { memset((void *)XBOX_PTR(a), v, n); }
#endif
static inline float ngb_u2f(uint32_t u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
static inline double ngb_u2d(uint64_t u) { double d; __builtin_memcpy(&d, &u, 8); return d; }
static inline uint32_t ngb_f2u(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4); return u; }
static inline uint64_t ngb_d2u(double d) { uint64_t u; __builtin_memcpy(&u, &d, 8); return u; }
#endif

/* Devirtualised indirect calls (tools/ngbtool/devirt.py, ADR 0030 item d). The devirtualise stage rewrites each
 * indirect-call site of the lift, on its one line, as
 *     NGB_ICALL_SITE(site, 0u, t); NGB_DV_ARM(t, A, sub_A) NGB_DV_ARM(t, B, sub_B) RECOMP_ICALL_SAFE_AT(t, esp0, site);
 * and each indirect tail jump `RECOMP_ITAIL(x);` as
 *     { uint32_t _dv_t = (uint32_t)(x); NGB_ICALL_SITE(fn, k, _dv_t); NGB_DV_TARM(_dv_t, A, sub_A) NGB_DV_ITAIL(_dv_t); }
 * An arm compares the target with a translated function's guest address recorded on that site and calls it
 * directly, as the generic path would after its lookup (the dispatch table, or the hook table whose entries keep the
 * lifted symbol: hooksplit.py); anything else, recorded or not, takes the unchanged generic path, so an unseen target
 * is slow, never wrong. Arms skip the generic path's bookkeeping (the 16-entry recent-target ring and g_icall_count,
 * host diagnostics only), so `icalls` in the perf report counts generic dispatches; NGB_PERF counts the arms
 * (dv_hits, dv_tail_hits) and generic tail jumps (itail_generic). A tail arm's call is followed by the lifter's
 * `return;`, a direct sibling call (a jump) at -O1 and above.
 * NGB_ICALL_SITE records (site, tag, target) for `ngb icall-sites` while ngb_rt_icall_recording is set
 * (NGB_ICALL_SITES_OUT, rt_runtime.cpp): one predictable branch otherwise. NGB_ICALL_RECORD=0 compiles it out; the
 * Switch build does (nothing reads the environment there). */
#ifndef NGB_ICALL_RECORD
#if defined(__SWITCH__)
#define NGB_ICALL_RECORD 0
#else
#define NGB_ICALL_RECORD 1
#endif
#endif
#if NGB_ICALL_RECORD
extern int ngb_rt_icall_recording;
void ngb_rt_icall_record(uint32_t site, uint32_t tag, uint32_t target);
#define NGB_ICALL_SITE(site, tag, t) \
    (__builtin_expect(ngb_rt_icall_recording != 0, 0) ? ngb_rt_icall_record((site), (tag), (t)) : (void)0)
#else
#define NGB_ICALL_SITE(site, tag, t) ((void)0)
#endif
#define NGB_DV_ARM(t, va, fn) if ((t) == (va)) { NGB_PERF_INC(dv_hits); RECOMP_ABI_CALL((va), fn); } else
#define NGB_DV_TARM(t, va, fn) if ((t) == (va)) { NGB_PERF_INC(dv_tail_hits); RECOMP_ABI_CALL((va), fn); } else
#define NGB_DV_ITAIL(t) do { NGB_PERF_INC(itail_generic); RECOMP_ITAIL(t); } while (0)

/* Callee-saved reloads after direct calls (ADR 0041 R5, NGB_CS_TRIM, default 0, see below). tools/ngbtool/csreload.py marks the
 * reload of ebx, esi and edi right after a direct x86 call to a lifted function that keeps the ABI as
 * NGB_CS_RELOAD(local, block): by the ABI the callee returns them unchanged and the local already equals the block, so
 * the reload can be dropped (NGB_CS_TRIM=1). NGB_CS_TRIM=0 keeps the reload; NGB_CS_VERIFY=1 keeps it and reports every difference
 * (ngb_cs_violation, rt_runtime.cpp), which the scripted-gameplay gate requires to be zero. */
/* Default off: the verify run of the scripted gameplay found a direct callee, kept by the static rule, that
 * changed a callee-saved register (0x00DB0071 -> 0x00000071), and the host gain was 0.2 % of instructions. */
#ifndef NGB_CS_TRIM
#define NGB_CS_TRIM 0
#endif
#if defined(NGB_CS_VERIFY) && NGB_CS_VERIFY
void ngb_cs_violation(uint32_t had, uint32_t got);
#define NGB_CS_RELOAD(l, g) do { if ((l) != (g)) ngb_cs_violation((l), (g)); (l) = (g); } while (0)
#elif NGB_CS_TRIM
#define NGB_CS_RELOAD(l, g) ((void)0)
#else
#define NGB_CS_RELOAD(l, g) ((l) = (g))
#endif

/* x87 precision control (ADR 0041 R6, NGB_X87_PC_HOIST, default 1). The lifter rounds every x87 arithmetic result
 * with RECOMP_FP_PC(x): read the control word, and at 24-bit precision (the Xbox's) round through
 * recomp_fp_round24, which first tests that |x| lies in float's normal range with two floating-point compares.
 * ngb_fp_round24 makes that test one integer compare on the bit pattern (ordered like |x| for every non-NaN) and
 * does the rest (zero, NaN, infinities, out of range) the way the header's recomp_fp_round24 does, so the result is
 * the same bit for bit (checked against a reference in tests/recomp_rt/test_console_mem.c). tools/ngbtool/fphoist.py
 * gives each rounding function a local copy of the control word (ngb_fpcw, refreshed after every call out, every
 * write of the word and at every label) and rewrites its sites to NGB_FP_PC.
 * NGB_X87_PC_HOIST=0 keeps the header's RECOMP_FP_PC everywhere. */
#ifndef NGB_X87_PC_HOIST
#define NGB_X87_PC_HOIST 1
#endif
#if defined(RECOMP_FP_PC)
#if NGB_X87_PC_HOIST
static inline double ngb_fp_round24(double x) {
    uint64_t b;
    __builtin_memcpy(&b, &x, 8);
    /* |x| in [FLT_MIN, FLT_MAX] (2^-126 = 0x3810000000000000, FLT_MAX = 0x47EFFFFFE0000000 as doubles) */
    if (__builtin_expect((b & 0x7FFFFFFFFFFFFFFFull) - 0x3810000000000000ull <= 0x47EFFFFFE0000000ull - 0x3810000000000000ull, 1))
        return (double)(float)x;
    /* zero, NaN and infinities: the float cast; anything else outside float's range: round the significand to 24
     * bits and keep the exponent (frexp/ldexp), as the toolkit's routine does */
    if ((b & 0x7FFFFFFFFFFFFFFFull) == 0 || (b & 0x7FF0000000000000ull) == 0x7FF0000000000000ull)
        return (double)(float)x;
    int e;
    double m = frexp(x, &e);
    return ldexp((double)(float)m, e);
}
#undef RECOMP_FP_PC
#define RECOMP_FP_PC(x) ((g_fp_control_word & 0x300u) ? (double)(x) : ngb_fp_round24(x))
#define NGB_FP_PC(x) ((ngb_fpcw & 0x300u) ? (double)(x) : ngb_fp_round24(x))
#else
#define NGB_FP_PC(x) RECOMP_FP_PC(x)
#endif
#endif

/* Register promotion (tools/ngbtool/regpromote.py, ADR 0030 item 5): the x87 stack of a promoted function as eight
 * double locals, ngb_f_st[k] holding g_fp_stack[(ngb_f_top0 + k) & 7] where ngb_f_top0 is the stack top at the last
 * reload, and ngb_f_d the top's offset from it. A balanced push/pop sequence then indexes the locals with constants,
 * which the compiler keeps in registers. Same arithmetic as the lifter's per-function fp_* macros. */
#if defined(g_fp_stack) && defined(g_fp_top)
#define NGB_FP_LOAD8() \
    ngb_f_st[0] = g_fp_stack[(ngb_f_top0 + 0u) & 7u]; ngb_f_st[1] = g_fp_stack[(ngb_f_top0 + 1u) & 7u]; \
    ngb_f_st[2] = g_fp_stack[(ngb_f_top0 + 2u) & 7u]; ngb_f_st[3] = g_fp_stack[(ngb_f_top0 + 3u) & 7u]; \
    ngb_f_st[4] = g_fp_stack[(ngb_f_top0 + 4u) & 7u]; ngb_f_st[5] = g_fp_stack[(ngb_f_top0 + 5u) & 7u]; \
    ngb_f_st[6] = g_fp_stack[(ngb_f_top0 + 6u) & 7u]; ngb_f_st[7] = g_fp_stack[(ngb_f_top0 + 7u) & 7u]
#define NGB_FP_DECL() uint32_t ngb_f_top0 = (uint32_t)g_fp_top & 7u, ngb_f_d = 0; double ngb_f_st[8]; NGB_FP_LOAD8()
#define NGB_FP_RELOAD() do { ngb_f_top0 = (uint32_t)g_fp_top & 7u; ngb_f_d = 0; NGB_FP_LOAD8(); } while (0)
#define NGB_FP_PUBLISH() do { g_fp_top = (int)((ngb_f_top0 + ngb_f_d) & 7u); \
    g_fp_stack[(ngb_f_top0 + 0u) & 7u] = ngb_f_st[0]; g_fp_stack[(ngb_f_top0 + 1u) & 7u] = ngb_f_st[1]; \
    g_fp_stack[(ngb_f_top0 + 2u) & 7u] = ngb_f_st[2]; g_fp_stack[(ngb_f_top0 + 3u) & 7u] = ngb_f_st[3]; \
    g_fp_stack[(ngb_f_top0 + 4u) & 7u] = ngb_f_st[4]; g_fp_stack[(ngb_f_top0 + 5u) & 7u] = ngb_f_st[5]; \
    g_fp_stack[(ngb_f_top0 + 6u) & 7u] = ngb_f_st[6]; g_fp_stack[(ngb_f_top0 + 7u) & 7u] = ngb_f_st[7]; } while (0)
#define NGB_FP_TOP() ngb_f_st[ngb_f_d & 7u]
#define NGB_FP_ST(i) ngb_f_st[(ngb_f_d + (uint32_t)(i)) & 7u]
#define NGB_FP_ST1() NGB_FP_ST(1)
#define NGB_FP_POP() (ngb_f_d = (ngb_f_d + 1u) & 7u)
#define NGB_FP_PUSH(v) do { double _fp_value = (v); ngb_f_d = (ngb_f_d + 7u) & 7u; ngb_f_st[ngb_f_d] = _fp_value; } \
    while (0)
#define NGB_FP_TOPV ((int)((ngb_f_top0 + ngb_f_d) & 7u))
#endif

#endif /* NGB_GEN_HAVE_TYPES */

#endif
