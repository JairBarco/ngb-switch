/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef NGB_K2_REGS_H
#define NGB_K2_REGS_H
#include <stdint.h>

typedef struct GuestRegs {
  uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
  uint32_t eflags, eip;
} GuestRegs;

/* A large CPU context where the hot registers sit on separate cache lines, interleaved with
 * cold state (x87 stack, XMM file, segment and debug state). */
typedef struct GuestRegsScattered {
  uint32_t eax; uint8_t cold0[60];
  uint32_t ecx; uint8_t cold1[60];
  uint32_t edx; uint8_t cold2[60];
  uint32_t ebx; uint8_t cold3[60];
  uint32_t ebp; uint8_t cold4[60];
  uint32_t esi; uint8_t cold5[60];
  uint32_t edi; uint8_t cold6[60];
  uint32_t esp, eflags, eip; uint8_t cold7[52];
} GuestRegsScattered;

/* Pinned host registers need GCC global register variables (clang does not support them). */
#if defined(__aarch64__) && defined(__GNUC__) && !defined(__clang__)
#define K2_HAVE_PINNED 1
uint64_t k2_pinned_call(uint32_t iters, uint32_t seed);
#else
#define K2_HAVE_PINNED 0
#endif

#endif
