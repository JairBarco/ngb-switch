/* ngb-bench: synthetic recompiled-code microbenchmarks.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Everything here is written for this project. The kernels imitate the *shape* of code that an
 * x86 -> C static recompiler (xboxrecomp style) emits; they contain no game code or data.
 * Design: docs/architecture/PERFORMANCE.md section 4/5 and scripts/bench/README.md. */
#ifndef NGB_BENCH_H
#define NGB_BENCH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NGB_BENCH_VER "1.0.0"

#if defined(__GNUC__)
#define NOINLINE __attribute__((noinline))
#define ALWAYS_INLINE inline __attribute__((always_inline))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define COLD __attribute__((cold, noinline))
#else
#define NOINLINE
#define ALWAYS_INLINE inline
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#define COLD
#endif

/* Makes an A' control variant differ from A by one volatile load, so identical-code folding
 * (GCC -fipa-icf, linker ICF) cannot merge the two symbols. */
#define CTL_TAG() do { static volatile uint32_t ctl_tag_; (void)ctl_tag_; } while (0)

#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)

/* ---------------------------------------------------------------------------------------------
 * Guest memory model.
 * The guest (Xbox) has 64 MB of RAM at guest address 0. The host keeps it in one arena.
 * g_mem_base points at guest address 0. On hosts that support it, the arena sits at the start of
 * a 4 GB reservation ("full address-space window"), so any 32-bit guest offset is a valid host
 * address and needs no check; see guest.c. */
#define GUEST_RAM_SIZE (64u << 20)
#define GUEST_RAM_MASK (GUEST_RAM_SIZE - 1u)
#define GUEST_PAGE_SHIFT 12
#define PT_ENTRIES ((0x80000000u) >> GUEST_PAGE_SHIFT) /* NX-style table over the masked 2 GB */
#define PT_MMIO 1u

extern uint8_t *g_mem_base;          /* guest address 0 */
extern uintptr_t g_mem_base_u;       /* same, as an integer (xboxrecomp g_xbox_mem_offset style) */
extern uint32_t *g_pagetab;          /* NX-style page attribute table (0 = plain RAM) */
extern int g_mem_is_window;          /* 1 if a 4 GB window is reserved */
uint32_t guest_mmio_slow_read(uint32_t addr);         /* cold path, never taken by the kernels */
void guest_mmio_slow_write(uint32_t addr, uint32_t v);

/* Fixed guest layout used by the kernels (synthetic). */
#define GA_CODE_BASE 0x00010000u  /* fake code addresses for dispatch tables, span 3 MB */
#define GA_CODE_STRIDE 0x600u
#define GA_OBJECTS 0x00400000u    /* K1 object list: 8192 objects x 128 B */
#define GA_MATS 0x00500000u       /* K1 materials/matrices: 256 x 64 B */
#define GA_VIN 0x00600000u        /* K1 vertices in: 64K x 16 B */
#define GA_VOUT 0x00700000u       /* K1 vertices out */
#define GA_ISEQ 0x00800000u       /* K4 indirect-call target streams */
#define GA_WORK_IN 0x00900000u    /* K2/K5 integer input 1 MB */
#define GA_WORK_OUT 0x00A00000u   /* K2/K5 integer output 1 MB */
#define GA_FIN 0x00B00000u        /* K6 float input */
#define GA_FOUT 0x00C00000u       /* K6 float output */
#define GA_CG_OUT 0x00D00000u     /* K3/K4/K7 call-graph scratch */
#define GA_HEAP 0x01000000u       /* 48 MB scattered region for cache/TLB misses */
#define GA_HEAP_SIZE (48u << 20)

static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

/* Deterministic PRNG (splitmix64 / xorshift32), so every platform sees the same guest data. */
static inline uint64_t splitmix64(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

/* ---------------------------------------------------------------------------------------------
 * Variant registry. A "kernel" is a workload; a "variant" is one way of compiling it (one lever).
 * Every variant of a kernel must produce the same checksum as the kernel's baseline (oracle),
 * unless it is declared inexact (expect_exact = 0, e.g. fast transcendentals). */
typedef uint64_t (*kern_fn)(uint32_t iters, uint32_t seed);

typedef struct Variant {
  const char *kernel;   /* K1..K8, MIX */
  const char *variant;  /* variant name */
  const char *lever;    /* lever number(s) in PERFORMANCE.md section 4 */
  kern_fn fn;
  uint32_t iters;       /* iterations at scale 1.0 */
  uint32_t out_addr;    /* guest output region hashed into the checksum */
  uint32_t out_len;
  uint32_t guest_insns_per_iter; /* modelled guest x86 instructions per iteration */
  uint8_t is_baseline;  /* reference for ratios within the kernel */
  uint8_t is_control;   /* A' no-op control: identical code, different symbol */
  uint8_t expect_exact; /* must match the baseline checksum bit for bit */
  uint8_t probe;        /* K8-style latency probe: reports ns/op, no checksum */
} Variant;

typedef struct KernelDesc {
  const char *kernel;
  const char *what;
  const Variant *v;
  int n;
} KernelDesc;

extern const KernelDesc k1_desc, k2_desc, k3_desc, k4_desc, k5_desc, k6_desc, k6s_desc, k7_desc,
    k8_desc, mix_desc;

/* Called once before any kernel runs (fills guest RAM and runtime tables from the seed). */
void guest_init(uint32_t seed);
void k3_init(void);
void k4_init(uint32_t seed);
void k7_init(void);

/* ---------------------------------------------------------------------------------------------
 * Platform layer (platform_host.c or bench/switch/platform_nx.c). */
typedef struct PlatformInfo {
  char platform[32];
  char cpu_model[96];
  char mode[16];          /* handheld / docked / na */
  uint32_t cpu_hz, gpu_hz, emc_hz; /* read back, 0 if unknown */
  int clock_ok;           /* 1 = stock (NX) or not applicable (host); 0 = boosted/unknown on NX */
  int core;               /* current core, -1 unknown */
} PlatformInfo;

void plat_init(void);
void plat_pin_thread(void);                /* best effort: pin or prefer a fast core */
uint64_t plat_wall_ns(void);
uint64_t plat_thread_cpu_ns(void);
void plat_readback(PlatformInfo *pi);      /* refresh clocks/mode/core; never changes them */
int plat_current_core(void);
void plat_progress(const char *msg);       /* console progress (stdout on host) */
uint64_t plat_tick_raw(void);              /* raw counter, for K8 */
void plat_yield(void);                     /* for K8 */
void *plat_alloc_window(size_t ram, int *is_window); /* guest arena */

/* K8 probes need these. */
typedef struct Fiber { void *sp; } Fiber;
int fiber_supported(void);
void fiber_make(Fiber *f, void *stack, size_t size, void (*entry)(void));
void fiber_switch(Fiber *from, Fiber *to);

/* Harness entry (harness.c), shared by host and Switch mains. */
typedef struct BenchOpts {
  int reps;          /* measured repetitions per variant */
  int warmup;        /* discarded leading repetitions (written with warmup=1) */
  double scale;      /* work scale */
  uint32_t seed;
  const char *only_kernel; /* NULL = all */
  const char *flagset;
  const char *git_commit;
  const char *binary_path; /* for SHA-256 */
  const char *out_path;
  int list_only;
} BenchOpts;

int bench_run(const BenchOpts *o);
void sha256_file_hex(const char *path, char out[65]);

#endif
