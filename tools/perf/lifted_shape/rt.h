/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runtime interface in the lifter's shape (ADR 0026 microbenchmark): register block in TLS, guest memory through a
 * global offset, inline entry countdown as in src/recomp_rt/ngb_gen_prelude.h. */
#include <stdint.h>
#include <stddef.h>
typedef struct { uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi; } regs_t;
extern __thread regs_t g_regs;
extern uintptr_t g_xbox_mem_offset;
extern int32_t ngb_rt_entry_left;
void ngb_rt_entry_slow(uint32_t va);
#define MEM32(a) (*(volatile uint32_t*)(g_xbox_mem_offset + (uintptr_t)(uint32_t)(a)))
#define RECOMP_ENTRY(va) do { if (__builtin_expect(--ngb_rt_entry_left <= 0, 0)) ngb_rt_entry_slow(va); } while (0)
