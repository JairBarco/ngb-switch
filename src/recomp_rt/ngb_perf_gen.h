/* SPDX-License-Identifier: GPL-3.0-or-later
 * Counter hooks for lifted chunks (ngb_perf.h), force-included into every generated file of a local perf build:
 *   GEN_OPT="-O2 -DNGB_PERF=1 -include <repo>/src/recomp_rt/ngb_perf_gen.h"   (tools/host-boot)
 * It includes the toolkit's recomp_types.h first (include-guarded, so the generated file's own #include is a no-op)
 * and then redefines three of its hooks. Nothing from the toolkit is copied; the generated code is not edited.
 *   RECOMP_ENTRY  every lifted function's first statement: counts lifted calls.
 *   RECOMP_SPIN   busy-wait back edge: counts every iteration (the pause every 1024 is the runtime's).
 *   level 2: g_xbox_mem_offset becomes a counting call, so every MEMn/PUSH32/POP32/XMM access through XBOX_PTR is
 *   counted, in 32-bit units for XMM (four per 16-byte access) and one per MMX 8-byte access.
 * Optional, measurement only: NGB_PERF_SPIN_MASK=63u pauses every 64 spin iterations instead of 1024;
 * NGB_PERF_GLOBAL_REGS=1 makes the register block a plain global instead of __thread
 * (ADR 0009 B4 A/B); rt_gen_bridge.c must be built with the same define (NGB_RT_CFLAGS). */
#ifndef NGB_PERF_GEN_H
#define NGB_PERF_GEN_H

#include "ngb_perf.h"

#if defined(NGB_PERF) && NGB_PERF > 0

#if defined(NGB_PERF_GLOBAL_REGS) && NGB_PERF_GLOBAL_REGS
#define __thread /* plain global: guest threads are fibers on one host thread (ADR 0023) */
#endif

#if NGB_PERF >= 2
ptrdiff_t ngb_perf_mem_off(void);
#define g_xbox_mem_offset ngb_perf_mem_off()
#endif

/* The generated files define RECOMP_GENERATED_CODE before their include; it must be set before the guarded header
 * is first seen, or the register-name aliases are skipped. recomp_dispatch.c does not set it and uses no register
 * names, so setting it for every file is harmless. */
#ifndef RECOMP_GENERATED_CODE
#define RECOMP_GENERATED_CODE
#endif
#ifdef NGB_GEN_TYPES_H
#include NGB_GEN_TYPES_H
#else
#include "recomp_types.h"
#endif

#undef RECOMP_ENTRY
#define RECOMP_ENTRY(va) do { ngb_perf.lifted_calls++; \
        if (__builtin_expect(g_recomp_capture_va != 0, 0) && recomp_capture_entry(va)) return; } while (0)

/* NGB_PERF_SPIN_MASK (measurement only): iterations per spin pause minus one; the toolkit's value is 1023. */
#ifndef NGB_PERF_SPIN_MASK
#define NGB_PERF_SPIN_MASK 1023u
#endif
#undef RECOMP_SPIN
#define RECOMP_SPIN(va) do { static RECOMP_TLS unsigned _spin; ngb_perf.spin_edges++; \
    if ((++_spin & (NGB_PERF_SPIN_MASK)) == 0) recomp_spin_pause(va); } while (0)

#endif
#endif
