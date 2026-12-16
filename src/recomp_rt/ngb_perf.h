/* SPDX-License-Identifier: GPL-3.0-or-later
 * Per-frame performance counters for gate G1 (ADR 0021, docs/perf/FRAME_BUDGET.md). LOCAL measurement aid.
 *
 * Off by default and zero cost when off: every hook below expands to nothing unless the build defines NGB_PERF.
 *   NGB_PERF=1  boundary counters (lifted function entries, spin back edges, guest entries from the host) and a
 *               two-state host timer (lifted code vs runtime), switched at the kernel trampoline, ngb_rt_enter and
 *               the spin hook. Adds a few ns per boundary; the timing runs use this level.
 *   NGB_PERF=2  level 1 plus a count of every guest-memory access the lifted code makes (one call per access:
 *               counts only, its timings are not used) and of the kernel shim's checked accessor (slow path).
 * The lifted chunks get the counters through ngb_perf_gen.h (force-included with -include, no change to generated
 * code). The report (counts and host ns only, no addresses) is appended to the boot report by rt_boot.cpp.
 * Single guest host thread (fibers, ADR 0014/0017), so plain globals, no atomics. */
#ifndef NGB_PERF_H
#define NGB_PERF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(NGB_PERF) && NGB_PERF > 0

enum { NGB_PERF_RUNTIME = 0, NGB_PERF_LIFTED = 1 };

typedef struct ngb_perf_counters {
    uint64_t lifted_calls;  /* lifted function entries (RECOMP_ENTRY) */
    uint64_t spin_edges;    /* busy-wait back edges (RECOMP_SPIN), every iteration */
    uint64_t enters;        /* host -> guest entries (thread starts, DPCs, callbacks; ngb_rt_enter) */
    uint64_t mem_lifted;    /* level 2: guest-memory accesses by lifted code (direct window = fast path) */
    uint64_t dv_hits;       /* indirect calls taken by a guarded direct arm (devirtualise stage, ADR 0030 item d) */
    uint64_t dv_tail_hits;  /* indirect tail jumps taken by a guarded direct arm */
    uint64_t itail_generic; /* indirect tail jumps through the generic dispatch (RECOMP_ITAIL) */
    uint64_t ns[2];         /* host ns spent with the guest thread in runtime / lifted code */
    uint64_t t_last;        /* host ns at the last mode change */
    int mode;
} ngb_perf_counters;

extern ngb_perf_counters ngb_perf;
/* Kernel shim checked accessor (GuestMemory::ptr) calls, level 2 (defined in src/kshim/guest_mem.cpp). */
extern uint64_t ngb_perf_shim_mem;

uint64_t ngb_perf_now_ns(void);
/* Charge the time since the last change to the current mode, switch to m, return the previous mode. */
static inline int ngb_perf_mode(int m)
{
    const uint64_t t = ngb_perf_now_ns();
    ngb_perf.ns[ngb_perf.mode] += t - ngb_perf.t_last;
    ngb_perf.t_last = t;
    const int old = ngb_perf.mode;
    ngb_perf.mode = m;
    return old;
}
#define NGB_PERF_INC(field) ((void)(ngb_perf.field++))
#define NGB_PERF_MODE_SAVE(var, m) const int var = ngb_perf_mode(m)
#define NGB_PERF_MODE_RESTORE(var) ((void)ngb_perf_mode(var))

#else

#define NGB_PERF_INC(field) ((void)0)
#define NGB_PERF_MODE_SAVE(var, m) ((void)0)
#define NGB_PERF_MODE_RESTORE(var) ((void)0)

#endif

#ifdef __cplusplus
}
#endif

#endif
