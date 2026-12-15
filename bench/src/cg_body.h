/* Body of one synthetic lifted "guest function" for the call-graph kernels (K3, K4, K7).
 * SPDX-License-Identifier: GPL-3.0-or-later
 * The instance is chosen at expansion time by these macros (see cg_instance.inc):
 *   CG_PFX         symbol prefix, e.g. k3d_
 *   CG_ATTR        storage/attributes (empty, or weak)
 *   CG_CALL(i, x)  how a call to guest function i with argument x is emitted
 *   CG_ENTRY_HOOK  statement at function entry (scheduler checkpoint, K7)
 *   CG_LOOP_HOOK   statement at loop back-edges (K7)
 * Function i calls children 2i+1 and 2i+2 (a binary tree of 2048 nodes) on data-dependent
 * conditions, like a game's update/visit code. Guest memory uses the plain-window path. */
#ifndef NGB_CG_BODY_H
#define NGB_CG_BODY_H
#include "cg_gen.h"

#define CG_NAME(n) CAT(CG_PFX, n)
#define CG_PROTO(n) CG_ATTR uint32_t CG_NAME(n)(uint32_t a);
#define CG_ADDR(n) CG_NAME(n),

#define CG_DEF(n)                                                                              \
  CG_ATTR uint32_t CG_NAME(n)(uint32_t a) {                                                    \
    enum { I = CAT(0x, n) };                                                                   \
    uint8_t *const gm_base = g_mem_base;                                                       \
    CG_ENTRY_HOOK                                                                              \
    uint32_t eax = a, edx;                                                                     \
    uint32_t ecx = *(uint32_t *)(gm_base + ((I * 64u + (a & 0x3Cu)) & 0xFFFFCu) + GA_WORK_IN); \
    switch (I & 3) {                                                                           \
      case 0: eax = eax * 0x9E3779B1u + ecx; edx = eax >> 7; eax ^= edx; break;               \
      case 1: edx = eax - ecx; eax = ((int32_t)edx < 0) ? ecx - eax : edx; eax += I; break;   \
      case 2:                                                                                  \
        for (int k = 0; k < 4; ++k) {                                                          \
          CG_LOOP_HOOK                                                                         \
          eax = ((eax << 5) | (eax >> 27)) ^                                                   \
                *(uint32_t *)(gm_base + GA_WORK_IN + ((eax & 0x3FFFu) << 2));                  \
        }                                                                                      \
        break;                                                                                 \
      default:                                                                                 \
        *(uint32_t *)(gm_base + GA_CG_OUT + (I & 0x3FFu) * 4u) = eax;                          \
        eax += ecx ^ (uint32_t)I;                                                              \
        break;                                                                                 \
    }                                                                                          \
    if (2u * I + 1u < CG_N && (eax & 3u) != 0) eax += CG_CALL((2u * I + 1u) & (CG_N - 1u), eax); \
    if (2u * I + 2u < CG_N && (eax & 12u) != 0)                                                \
      eax ^= CG_CALL((2u * I + 2u) & (CG_N - 1u), eax ^ ecx);                                  \
    return eax;                                                                                \
  }

/* Leaf variant (K4 indirect-call targets): same shapes, no children. */
#define CG_LEAF(n)                                                                             \
  uint32_t CG_NAME(n)(uint32_t a) {                                                            \
    enum { I = CAT(0x, n) };                                                                   \
    uint8_t *const gm_base = g_mem_base;                                                       \
    uint32_t eax = a, edx;                                                                     \
    uint32_t ecx = *(uint32_t *)(gm_base + ((I * 64u + (a & 0x3Cu)) & 0xFFFFCu) + GA_WORK_IN); \
    switch (I & 3) {                                                                           \
      case 0: eax = eax * 0x9E3779B1u + ecx; edx = eax >> 7; eax ^= edx; break;               \
      case 1: edx = eax - ecx; eax = ((int32_t)edx < 0) ? ecx - eax : edx; eax += I; break;   \
      case 2: eax = ((eax << 5) | (eax >> 27)) ^ ecx; eax += I * 3u; break;                    \
      default:                                                                                 \
        *(uint32_t *)(gm_base + GA_CG_OUT + 0x1000u + (I & 0x3FFu) * 4u) = eax;                \
        eax += ecx ^ (uint32_t)I;                                                              \
        break;                                                                                 \
    }                                                                                          \
    return eax;                                                                                \
  }

typedef uint32_t (*cg_fn)(uint32_t);

/* xboxrecomp-style dispatch: sorted {guest address, host function} array, binary search.
 * Padded to 22528 entries to match the depth of a ~22k-function game (PERFORMANCE.md row
 * "Indirect calls"). */
typedef struct XrEntry { uint32_t addr; uint32_t pad; cg_fn fn; } XrEntry;
#define XR_ENTRIES 22528u
cg_fn xr_lookup(const XrEntry *tab, uint32_t addr);
#endif
