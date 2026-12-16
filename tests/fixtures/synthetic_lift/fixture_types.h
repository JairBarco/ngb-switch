/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic stand-in for the generated headers, written by hand for CI (ADR 0022). It declares the same runtime
 * interface a real lift expects (register block, guest memory offset, indirect-call tiers, services) so the Switch
 * Makefile's game rules and src/recomp_rt can be compiled, linked and tested without game data. It is not toolkit
 * output and holds no lifted code: the functions in this folder are tiny programs we wrote to exercise each symbol.
 * Build: make APP=ngb-switch NGB_GEN_DIR=tests/fixtures/synthetic_lift NGB_GEN_TYPES_H=fixture_types.h */
#ifndef NGB_FIXTURE_TYPES_H
#define NGB_FIXTURE_TYPES_H

#include <stddef.h>
#include <stdint.h>

/* The generated header declares the register block __thread; ngb_gen_prelude.h and rt_gen_bridge.c make it a plain
 * global unless NGB_GLOBAL_REGS=0 (ADR 0009 B4). Test code includes this header directly, so it follows the same knob
 * here (the empty __thread of the prelude still applies when that is what includes it). */
#if !defined(NGB_GLOBAL_REGS) || NGB_GLOBAL_REGS
#define RECOMP_TLS
#elif defined(__GNUC__) || defined(__clang__)
#define RECOMP_TLS __thread
#else
#define RECOMP_TLS _Thread_local
#endif

typedef struct RecompRegs {
    uint32_t r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;
    uint32_t r_fs_base;
} RecompRegs;
extern RECOMP_TLS RecompRegs g_regs;
#define g_eax (g_regs.r_eax)
#define g_ecx (g_regs.r_ecx)
#define g_edx (g_regs.r_edx)
#define g_esp (g_regs.r_esp)
#define g_ebx (g_regs.r_ebx)
#define g_esi (g_regs.r_esi)
#define g_edi (g_regs.r_edi)
#define g_ebp (g_regs.r_ebp)
#define g_fs_base (g_regs.r_fs_base)

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va);
recomp_func_t recomp_lookup_manual(uint32_t va);
recomp_func_t recomp_lookup_kernel(uint32_t va);

extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;
extern uint32_t g_recomp_capture_va;

void recomp_debug_service(uint32_t service, uint32_t arg_va);
void recomp_icall_fail_log(uint32_t va);
void recomp_icall_not_code_log(uint32_t va);
void recomp_unimpl(const char *text, uint32_t va);
int recomp_capture_entry(uint32_t va);
void recomp_spin_pause(uint32_t loop_va);
uint64_t xbox_ReadTimeStampCounter(void);
uint32_t xbox_PortIn(uint32_t port, int size);
void xbox_PortOut(uint32_t port, uint32_t value, int size);

#define FX_PTR(va) ((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset)
#define FX_MEM32(va) (*(volatile uint32_t *)FX_PTR(va))
#define FX_PUSH32(v) do { g_esp -= 4; FX_MEM32(g_esp) = (uint32_t)(v); } while (0)
/* The generated header's guest-access macros, same shape (address masked to 32 bits, then the window offset); the
 * prelude's classified-MMIO accessors are built on them (ngb_gen_prelude.h). */
#define XBOX_PTR(addr) FX_PTR(addr)
#define MEM8(addr) (*(volatile uint8_t *)XBOX_PTR(addr))
#define MEM16(addr) (*(volatile uint16_t *)XBOX_PTR(addr))
#define MEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))

/* Same tier order and failure handling as the real indirect-call macro: code-range check, manual, dispatch,
 * kernel; a miss pops the pushed return address and zeroes eax. */
#define FX_ICALL(target) do { \
    uint32_t _va = (uint32_t)(target); \
    g_icall_trace[g_icall_trace_idx & 15u] = _va; g_icall_trace_idx++; g_icall_count++; \
    if (!(_va >= 0xFE000000u || g_xbox_code_hi == 0u || (_va >= g_xbox_code_lo && _va < g_xbox_code_hi))) { \
        recomp_icall_not_code_log(_va); g_esp += 4; g_eax = 0; break; } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) _fn(); else { recomp_icall_fail_log(_va); g_esp += 4; g_eax = 0; } \
} while (0)

/* The fixture's own "program" entry points (fixture_prog.c). */
void fx_add(void);                 /* eax = [esp+4] + [esp+8], stdcall-style ret 8 */
void fx_call_add(void);            /* pushes 2 + 3, calls fx_add through the dispatch tier */
void fx_kernel_call(void);         /* calls the kernel through the thunk slot whose guest VA is in ecx */
void fx_hooked(void);              /* reached through the manual tier only */
void fx_touch_services(void);      /* every runtime service once */
void fx_boot_entry(void);          /* boot test entry point: calls the kernel through thunk slots 0 and 1 */
#define FX_VA_ADD 0x00011000u
#define FX_VA_CALL_ADD 0x00011040u
#define FX_VA_HOOKED 0x00011080u
#define FX_VA_KERNEL_CALL 0x000110C0u
#define FX_VA_TOUCH 0x00011100u
#define FX_VA_BOOT 0x00011140u
void fx_switch_to_fiber(void);     /* a hooks_table.c-style wrapper: ngb_xapi_SwitchToFiber, else ret 4 */
void fx_fiber_start(void);         /* fiber start thunk for the fiber test (tests/recomp_rt/test_fibers.cpp) */
#define FX_VA_SWITCH_TO_FIBER 0x00011180u
#define FX_VA_FIBER_START 0x000111C0u
void fx_mmio_direct(void);         /* constant device addresses as mmioclassify.py rewrites them (fixture_mmio.c) */
void fx_mmio_guarded(void);        /* device base in esi plus offsets, guarded accessors */
int fx_mmio_is(uint32_t a);         /* NGB_MMIO_IS of the prelude (window edges) */
#define FX_VA_THUNKS 0x00012000u /* the boot test XBE's kernel thunk table (tests/recomp_rt/test_boot.cpp) */

#endif
