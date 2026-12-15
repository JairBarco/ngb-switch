/* Guest-memory access strategy selector. Included (no include guard) before each kernel body.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Define GMEM_STRATEGY to one of the values below, then include this file. It (re)defines:
 *   GMEM_PROLOGUE        statement(s) at function entry (e.g. load the base into a local)
 *   LD32(a) / ST32(a,v)  32-bit guest load/store at guest address a (uint32_t)
 *   LDF(a)  / STF(a,v)   float through the same path
 *
 *  1 XR_VOLATILE    xboxrecomp MEM32: *(volatile u32*)((u32)a + g_xbox_mem_offset), base is a global
 *  2 NX_CHECKED     1 + NX's software check: a &= 0x7fffffff, page-attribute table load + compare,
 *                   cold MMIO path
 *  3 PLAIN_GLOBAL   no volatile, base reloaded from the global
 *  4 PLAIN_CHECKED  no volatile, base in a local, bounds check a < 64 MB with a cold MMIO path
 *  5 PLAIN_MASK     no volatile, base in a local, a & (64 MB - 1) (MMIO handled elsewhere)
 *  6 PLAIN_WINDOW   no volatile, base in a local, no check: needs a 4 GB reserved window so any
 *                   32-bit offset is mapped (single  ldr w, [xbase, wN, uxtw])
 */
#undef GMEM_PROLOGUE
#undef LD32
#undef ST32
#undef LDF
#undef STF

#define GMEM_XR_VOLATILE 1
#define GMEM_NX_CHECKED 2
#define GMEM_PLAIN_GLOBAL 3
#define GMEM_PLAIN_CHECKED 4
#define GMEM_PLAIN_MASK 5
#define GMEM_PLAIN_WINDOW 6

#if GMEM_STRATEGY == GMEM_XR_VOLATILE
#define GMEM_PROLOGUE
#define LD32(a) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(a) + g_mem_base_u))
#define ST32(a, v) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(a) + g_mem_base_u) = (uint32_t)(v))

#elif GMEM_STRATEGY == GMEM_NX_CHECKED
#ifndef GMEM_NX_HELPERS
#define GMEM_NX_HELPERS
static ALWAYS_INLINE uint32_t gm_nx_ld(uint32_t a) {
  a &= 0x7fffffffu;
  if (UNLIKELY(g_pagetab[a >> GUEST_PAGE_SHIFT] & PT_MMIO)) return guest_mmio_slow_read(a);
  return *(volatile uint32_t *)((uintptr_t)a + g_mem_base_u);
}
static ALWAYS_INLINE void gm_nx_st(uint32_t a, uint32_t v) {
  a &= 0x7fffffffu;
  if (UNLIKELY(g_pagetab[a >> GUEST_PAGE_SHIFT] & PT_MMIO)) { guest_mmio_slow_write(a, v); return; }
  *(volatile uint32_t *)((uintptr_t)a + g_mem_base_u) = v;
}
#endif
#define GMEM_PROLOGUE
#define LD32(a) gm_nx_ld((uint32_t)(a))
#define ST32(a, v) gm_nx_st((uint32_t)(a), (uint32_t)(v))

#elif GMEM_STRATEGY == GMEM_PLAIN_GLOBAL
#define GMEM_PROLOGUE
#define LD32(a) (*(uint32_t *)(g_mem_base + (uint32_t)(a)))
#define ST32(a, v) (*(uint32_t *)(g_mem_base + (uint32_t)(a)) = (uint32_t)(v))

#elif GMEM_STRATEGY == GMEM_PLAIN_CHECKED
#ifndef GMEM_PC_HELPERS
#define GMEM_PC_HELPERS
static ALWAYS_INLINE uint32_t gm_pc_ld(uint8_t *b, uint32_t a) {
  if (UNLIKELY(a >= GUEST_RAM_SIZE)) return guest_mmio_slow_read(a);
  return *(uint32_t *)(b + a);
}
static ALWAYS_INLINE void gm_pc_st(uint8_t *b, uint32_t a, uint32_t v) {
  if (UNLIKELY(a >= GUEST_RAM_SIZE)) { guest_mmio_slow_write(a, v); return; }
  *(uint32_t *)(b + a) = v;
}
#endif
#define GMEM_PROLOGUE uint8_t *const gm_base = g_mem_base;
#define LD32(a) gm_pc_ld(gm_base, (uint32_t)(a))
#define ST32(a, v) gm_pc_st(gm_base, (uint32_t)(a), (uint32_t)(v))

#elif GMEM_STRATEGY == GMEM_PLAIN_MASK
#define GMEM_PROLOGUE uint8_t *const gm_base = g_mem_base;
#define LD32(a) (*(uint32_t *)(gm_base + ((uint32_t)(a) & GUEST_RAM_MASK)))
#define ST32(a, v) (*(uint32_t *)(gm_base + ((uint32_t)(a) & GUEST_RAM_MASK)) = (uint32_t)(v))

#elif GMEM_STRATEGY == GMEM_PLAIN_WINDOW
#define GMEM_PROLOGUE uint8_t *const gm_base = g_mem_base;
#define LD32(a) (*(uint32_t *)(gm_base + (uint64_t)(uint32_t)(a)))
#define ST32(a, v) (*(uint32_t *)(gm_base + (uint64_t)(uint32_t)(a)) = (uint32_t)(v))

#else
#error "GMEM_STRATEGY not set"
#endif

#define LDF(a) u2f(LD32(a))
#define STF(a, v) ST32((a), f2u(v))
