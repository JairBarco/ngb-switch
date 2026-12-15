/* K2: where guest registers live (PERFORMANCE.md lever 3) and register-file layout.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "bench.h"
#include "k2_regs.h"

/* All K2 variants use the same guest-memory path so only the register model changes. */
#define GMEM_STRATEGY 6
#include "gmem_select.inc"

/* Hot registers packed into one cache line (one guest CPU, so one context per thread). */
static __thread GuestRegs t_regs;
static GuestRegs g_regs;
static __thread GuestRegsScattered t_regs_sc;

/* --- A: xboxrecomp/NG style: every register access goes through a thread-local struct --- */
#define K2_DECL
#define K2_LEAVE
#define K2_SYNC_OUT
#define K2_SYNC_IN
#define GET(r) (t_regs.r)
#define SET(r, v) (t_regs.r = (uint32_t)(v))
#define K2_FN k2_tls_struct
#define K2_INNER k2_tls_struct_inner
#include "k2_body.inc"
#undef K2_FN
#undef K2_INNER
#define K_IS_CTL
#define K2_FN k2_tls_struct_ctl
#define K2_INNER k2_tls_struct_ctl_inner
#include "k2_body.inc"
#undef K_IS_CTL
#undef K2_FN
#undef K2_INNER

/* --- plain global struct (the game has one guest CPU; no TLS needed) --- */
#undef GET
#undef SET
#define GET(r) (g_regs.r)
#define SET(r, v) (g_regs.r = (uint32_t)(v))
#define K2_FN k2_global_struct
#define K2_INNER k2_global_struct_inner
#include "k2_body.inc"
#undef K2_FN
#undef K2_INNER

/* --- TLS struct, pointer cached once per function --- */
#undef K2_DECL
#undef GET
#undef SET
#define K2_DECL GuestRegs *const rr = &t_regs;
#define GET(r) (rr->r)
#define SET(r, v) (rr->r = (uint32_t)(v))
#define K2_FN k2_tls_cached_ptr
#define K2_INNER k2_tls_cached_ptr_inner
#include "k2_body.inc"
#undef K2_FN
#undef K2_INNER

/* --- layout: same as A but the hot registers are spread over 8 cache lines --- */
#undef K2_DECL
#undef GET
#undef SET
#define K2_DECL
#define GET(r) (t_regs_sc.r)
#define SET(r, v) (t_regs_sc.r = (uint32_t)(v))
#define K2_FN k2_tls_scattered
#define K2_INNER k2_tls_scattered_inner
#include "k2_body.inc"
#undef K2_FN
#undef K2_INNER

/* --- C locals (MW non_volatile_as_local): load at entry, store at exit; across a call store
 *     everything, reload only the caller-saved x86 registers eax/ecx/edx --- */
#undef K2_DECL
#undef K2_LEAVE
#undef K2_SYNC_OUT
#undef K2_SYNC_IN
#undef GET
#undef SET
#define K2_DECL                                                                         \
  GuestRegs *const rr = &t_regs;                                                         \
  uint32_t l_eax = rr->eax, l_ecx = rr->ecx, l_edx = rr->edx, l_ebx = rr->ebx,           \
           l_ebp = rr->ebp, l_esi = rr->esi, l_edi = rr->edi;
#define K2_STORE_ALL                                                                    \
  rr->eax = l_eax; rr->ecx = l_ecx; rr->edx = l_edx; rr->ebx = l_ebx; rr->ebp = l_ebp;   \
  rr->esi = l_esi; rr->edi = l_edi;
#define K2_LEAVE K2_STORE_ALL
#define K2_SYNC_OUT K2_STORE_ALL
#define K2_SYNC_IN l_eax = rr->eax; l_ecx = rr->ecx; l_edx = rr->edx;
#define GET(r) (l_##r)
#define SET(r, v) (l_##r = (uint32_t)(v))
#define K2_FN k2_locals
#define K2_INNER k2_locals_inner
#include "k2_body.inc"
#undef K2_FN
#undef K2_INNER

#define K2_GI (16u * 12u + 2u)
#define K2V(name, fn, base, ctl) \
  { "K2", name, ctl ? "control" : "3", fn, 200000, GA_WORK_OUT, 0x100000u, K2_GI, base, ctl, 1, 0 }

static const Variant k2_v[] = {
    K2V("tls_struct", k2_tls_struct, 1, 0),
    K2V("tls_struct_ctl", k2_tls_struct_ctl, 0, 1),
    K2V("global_struct", k2_global_struct, 0, 0),
    K2V("tls_cached_ptr", k2_tls_cached_ptr, 0, 0),
    K2V("tls_scattered_layout", k2_tls_scattered, 0, 0),
    K2V("locals", k2_locals, 0, 0),
#if K2_HAVE_PINNED
    K2V("pinned_x19_x25", k2_pinned_call, 0, 0),
#endif
};
const KernelDesc k2_desc = {"K2", "guest register file: TLS struct vs global vs locals vs pinned",
                            k2_v, (int)(sizeof k2_v / sizeof k2_v[0])};

#if K2_HAVE_PINNED
uint64_t k2_pinned_entry(uint32_t iters, uint32_t seed);
/* Call into the pinned-register TU; x19-x25 are clobbered from this caller's point of view, so
 * the compiler saves and restores them here. */
uint64_t k2_pinned_call(uint32_t iters, uint32_t seed) {
  register uint64_t x0 __asm__("x0") = iters;
  register uint64_t x1 __asm__("x1") = seed;
  register uint64_t x16 __asm__("x16") = (uint64_t)(uintptr_t)&k2_pinned_entry;
  __asm__ volatile("blr x16"
                   : "+r"(x0), "+r"(x1), "+r"(x16)
                   :
                   : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                     "x14", "x15", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25",
                     "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18",
                     "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29",
                     "v30", "v31", "cc", "memory");
  return x0;
}
#endif
