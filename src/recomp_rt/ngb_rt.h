/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runtime that lifted code links against (RECOMP_PIPELINE.md stage 10, ADR 0022).
 *
 * The toolkit's lifter (tools.recomp of the pinned ngbrecomp/xboxrecomp, deps/recompiler.lock) emits C that expects
 * a small set of runtime symbols: the per-thread register block, the guest memory offset, the indirect-call tiers
 * (manual, generated dispatch, kernel), debug/port/timestamp services and a few logging hooks. The toolkit
 * implements them in its Win32-hosted kernel library; we implement them here, from the interface the generated
 * headers declare, and route kernel calls to our own kernel shim (src/kshim, ADR 0015). No toolkit code is copied.
 *
 * Two halves:
 *   rt_gen_bridge.c  C, compiled against the generated headers (NGB_GEN_TYPES_H, default "recomp_types.h"), so the
 *                    register block has exactly the lifter's layout: g_regs, the kernel trampoline,
 *                    recomp_lookup_kernel, recomp_lookup_manual (the apply-annotations hook table).
 *   rt_runtime.cpp   C++, no generated headers: everything else, plus the bridge into the kernel shim.
 *
 * Kernel import binding (ADR 0015 section "Decision", last bullet, adapted in ADR 0022): kshim gives function slots
 * the call token 0xE000 + 4*ordinal. The lifter's indirect-call macros only let a target through when it is inside
 * the title's code range or at or above 0xFE000000 (its synthetic kernel range), so the runtime writes each callable
 * slot as NGB_RT_KERNEL_VA_BASE | token = 0xFE00E000 + 4*ordinal. recomp_lookup_kernel() maps it back to the ordinal
 * and the trampoline calls Kernel::call() with the guest eax/ecx/edx/esp.
 */
#ifndef NGB_RECOMP_RT_H
#define NGB_RECOMP_RT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NGB_RT_KERNEL_VA_BASE 0xFE000000u

/* Registers a kernel call reads and writes: in = guest state at the call (esp at the pushed return address),
 * out = state after the callee popped its frame. */
typedef struct ngb_rt_kregs {
    uint32_t eax, ecx, edx, esp;
} ngb_rt_kregs;

/* Guest VA a callable kernel slot holds for `ordinal` (0 if the ordinal is outside the export table). */
uint32_t ngb_rt_kernel_va(uint32_t ordinal);
/* Inverse: nonzero and *ordinal set if va is a kernel call VA. */
int ngb_rt_kernel_ordinal(uint32_t va, uint32_t *ordinal);
/* Performs the kernel call (rt_runtime.cpp). With no kernel attached, logs once per ordinal, returns
 * STATUS_NOT_IMPLEMENTED in eax and pops the frame the export table describes, so a test can keep going. */
void ngb_rt_kernel_call(uint32_t ordinal, ngb_rt_kregs *r);
/* Fast path for exports that cannot block or call back (uncontended RtlEnter/LeaveCriticalSection): 1 when done,
 * 0 when the caller must take ngb_rt_kernel_call (nothing changed). */
int ngb_rt_kernel_fast(uint32_t ordinal, ngb_rt_kregs *r);

/* Called after every kernel call with the ordinal and the register state before (in) and after (out); the boot
 * harness uses it for its progress report (first call of each export, files opened). Default: none. */
extern void (*ngb_rt_kernel_hook)(uint32_t ordinal, const ngb_rt_kregs *in, const ngb_rt_kregs *out);
/* Optional: where the calling guest thread's esp is recorded for the duration of each kernel call (the runtime
 * points it at the glue's per-thread ngb_guest_ctx.esp), so a kernel service that calls back into guest code (driver
 * dispatch, completion routines) can put that frame below the caller's arguments. Restored after the call. */
extern uint32_t *(*ngb_rt_esp_slot)(void);

/* Number of calls made to `ordinal` so far. */
uint64_t ngb_rt_kernel_hits(uint32_t ordinal);

/* Title code range for the lifter's indirect-call check (g_xbox_code_lo/hi; from the XBE's executable sections). */
void ngb_rt_set_code_range(uint32_t lo, uint32_t hi);

/* The lifter's register block (rt_gen_bridge.c): its size, and copies out of and into the calling host thread's
 * block. Used around preemption points other than kernel calls (ADR 0023). */
size_t ngb_rt_regs_size(void);
void ngb_rt_regs_save(void *dst);
void ngb_rt_regs_load(const void *src);

/* General registers of the calling host thread's block, order eax ecx edx esp ebx esi edi ebp; and its fs: base. */
void ngb_rt_gpr_get(uint32_t out[8]);
void ngb_rt_gpr_set(const uint32_t in[8]);
uint32_t ngb_rt_fs_base(void);
/* The eight general registers in place (same order), or 0 when the block does not hold them that way; *stable = 1
 * when the block is a plain global, so the pointer stays valid (rt_gen_bridge.c). */
uint32_t *ngb_rt_gpr_block(int *stable);
/* The calling thread's x87 control word (rounding and precision control; 0x037F when the block has none). */
uint32_t ngb_rt_fp_control_word(void);
/* The x87 register stack (eight doubles, the toolkit's model), its top index, the control word and the SEH frame
 * slot of the register block, in place. 0 when the generated register block has no such fields. */
typedef struct ngb_rt_x87 {
    double *stack;
    int *top;
    uint16_t *control;
    uint32_t *seh_ebp;
} ngb_rt_x87;
int ngb_rt_x87_view(ngb_rt_x87 *v);
/* Continues guest code at `routine` as a jump (or a `ret` into it) would: fresh state, the given general registers
 * (nothing pushed), fs: base. Returns if the routine returns, with the caller's registers restored. */
void ngb_rt_jump(uint32_t routine, const uint32_t gpr[8], uint32_t fs_base);

/* Runs guest `routine` (stdcall, nargs arguments) on a fresh register state with esp/fs_base given, through the
 * manual then the generated dispatch tier, and restores the caller's registers. Returns eax (0 and a log line if
 * no translated function exists at routine). rt_gen_bridge.c. */
uint32_t ngb_rt_enter(uint32_t routine, uint32_t esp, uint32_t fs_base, const uint32_t *args, uint32_t nargs);

/* Log `msg` once per (kind, key) pair; returns nonzero the first time. Thread-safe, bounded (after 4096 distinct
 * pairs further ones are counted but not logged). */
int ngb_rt_log_once(const char *kind, uint32_t key, const char *msg);
/* Missed indirect calls (recomp_icall_fail_log: no translated function; recomp_icall_not_code_log: target outside
 * the title's code range). Default: the call is skipped with eax = 0, logged once per target and counted
 * (icall_fail, icall_not_code). With NGB_ICALL_STRICT=1 in the environment (opt-in; CI's synthetic-lift jobs and
 * harness runs set it) the first miss aborts with the target, the recent-target ring and a host backtrace, so a
 * miss cannot pass silently. ngb_rt_icall_strict() reads the variable once; ngb_rt_set_icall_strict() overrides it
 * (0 off, 1 on, -1 re-read the environment), for tests that exercise the miss path on purpose. */
int ngb_rt_icall_strict(void);
void ngb_rt_set_icall_strict(int mode);
/* Indirect-call target sets (ADR 0030 item d). Lifted code that went through the devirtualise stage
 * (tools/ngbtool/devirt.py) reports every indirect call and indirect tail jump through NGB_ICALL_SITE
 * (ngb_gen_prelude.h), which calls ngb_rt_icall_record() while ngb_rt_icall_recording is nonzero. The runtime turns
 * recording on when NGB_ICALL_SITES_OUT names a file outside any git work tree, and writes the table there at the end
 * of the run (ngb_rt_icall_sites_flush, also at exit): one "site tag target count flags" row per pair, under a
 * "# ngb-icall-sites 1" header. The file names game code addresses: local only (`ngb icall-sites`, the guard blocks
 * it). ngb_rt_icall_sites_reset() restarts recording into `path` (NULL stops it), for tests. Flush returns the number
 * of rows written, or -1. */
extern int ngb_rt_icall_recording;
void ngb_rt_icall_record(uint32_t site, uint32_t tag, uint32_t target);
int ngb_rt_icall_sites_flush(void);
void ngb_rt_icall_sites_reset(const char *path);
/* Counters for diagnostics and tests. */
typedef struct ngb_rt_stats {
    uint64_t kernel_calls, kernel_unattached, icall_fail, icall_not_code, unimpl, port_in, port_out, spin_pauses,
        debug_prints, entry_checkpoints;
} ngb_rt_stats;
void ngb_rt_get_stats(ngb_rt_stats *out);

/* Optional hook the scheduler glue installs: called on a busy-wait back edge (RECOMP_SPIN). Default: nothing. */
extern void (*ngb_rt_spin_hook)(uint32_t loop_va);
/* Function-entry checkpoints (TIMING_AND_THREADS.md option A, as ngbrecomp-nx's ngb_checkpoint at function entries):
 * every lifted function starts with RECOMP_ENTRY, which ngb_gen_prelude.h turns into an inline countdown of
 * ngb_rt_entry_left (one decrement and a not-taken branch); every `every` entries it calls ngb_rt_entry_slow(), which
 * runs the hook with the caller's registers saved around it (it may switch guest threads, as the spin hook). A lift
 * compiled without the prelude keeps the toolkit's macro, which calls recomp_capture_entry() on every entry while
 * g_recomp_capture_va is nonzero; that path shares the countdown. The glue charges guest time in the hook and lets
 * the scheduler deliver timers, interrupts and preemption, so guest code that computes or polls without kernel calls
 * still advances the guest clock. nullptr disarms (the countdown then starts at INT32_MAX). */
void ngb_rt_set_entry_hook(void (*hook)(uint32_t va), uint32_t every);
extern int32_t ngb_rt_entry_left;
void ngb_rt_entry_slow(uint32_t va);
/* Entries passed so far while armed (for differences only; rt_runtime.cpp). */
uint64_t ngb_rt_entry_count(void);
/* Optional log sink (default: stderr). */
extern void (*ngb_rt_log_sink)(const char *line);

/* Hook table written by apply-annotations (gen/hooks_table.c, tools/ngbtool/hooksplit.py). */
typedef struct {
    uint32_t va;
    const char *symbol;
    void (*fn)(void);
} ngb_hook_entry;
extern const ngb_hook_entry ngb_hook_table[];
extern const unsigned ngb_hook_count;
/* data.json names (the same file, tools/ngbtool/hooksplit.py VERSION 3): game variables and objects our code refers
 * to by name. The runtime has an empty weak default, for lifts made before VERSION 3 and for test fixtures. */
typedef struct {
    uint32_t va;
    const char *name;
} ngb_data_entry;
extern const ngb_data_entry ngb_data_table[];
extern const unsigned ngb_data_count;
/* The VA data.json gives `name`: nonzero and *va set when the local annotation set names it. */
int ngb_rt_data_va(const char *name, uint32_t *va);

/* MMIO accesses classified after the lift (tools/ngbtool/mmioclassify.py, ADR 0021 PERF-11): the rewritten sites
 * call ngb_mmio_rd/ngb_mmio_wr (through the inline accessors in ngb_gen_prelude.h) instead of loading or storing
 * through the guest window, so they reach the device bus without the ADR 0018 fault. Both return 1 when a device
 * served the access and 0 otherwise (no bus attached, no device at that address, or the device refused it); the
 * caller then performs the plain guest access, which takes the fault path exactly as an unclassified site does.
 * The runtime attaches the bus with ngb_rt_set_mmio() (rt_boot.cpp) and marks every device window in
 * ngb_mmio_page (one byte per 4 KiB guest page, nonzero = device page) with ngb_rt_mmio_map(). Not thread-safe to
 * set up: attach and map before guest code runs. ngb_rt_mmio_direct counts the accesses served here. */
typedef int (*ngb_rt_mmio_read_fn)(void *user, uint32_t addr, unsigned size, uint64_t *value);
typedef int (*ngb_rt_mmio_write_fn)(void *user, uint32_t addr, unsigned size, uint64_t value);
void ngb_rt_set_mmio(ngb_rt_mmio_read_fn rd, ngb_rt_mmio_write_fn wr, void *user);
void ngb_rt_mmio_map(uint32_t base, uint32_t size);
void ngb_rt_mmio_unmap_all(void);
int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t *value);
int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value);
extern uint8_t ngb_mmio_page[1u << 20];
extern uint64_t ngb_rt_mmio_direct;

/* Console memory layout (NGB_CONSOLE_MEM in ngb_gen_prelude.h; on by default under __SWITCH__): the out-of-window
 * path of every lifted guest access. Returns the host address for va: the kernel PE header page (its own buffer,
 * ngb_rt_console_kernel_image(), filled by rt_boot), the 0x80000000 alias of RAM, or a scratch page for anything
 * else (counted in ngb_rt_console_stray and logged once per 64 KiB). ngb_rt_console_alias counts the alias accesses
 * served here (the alias above the kernel header page is folded inline by the prelude and not counted). */
uint8_t *ngb_xslow(uint32_t va);
uint8_t *ngb_rt_console_kernel_image(void);
extern uint64_t ngb_rt_console_alias, ngb_rt_console_stray;
#if !defined(NGB_CONSOLE_MEM) && defined(__SWITCH__)
#define NGB_CONSOLE_MEM 1
#endif

/* Register promotion guard (ADR 0030 item 5, "MMIO and the register block"): the guarded MMIO accessors are not sync
 * points of tools/ngbtool/regpromote.py, so a device access must never read or write the guest register block. While
 * a bus callback runs, ngb_rt_mmio_depth is nonzero; every runtime entry that touches the block (ngb_rt_regs_*,
 * ngb_rt_gpr_*, ngb_rt_enter, ngb_rt_jump, the kernel trampoline) then calls ngb_rt_mmio_reg_use(), which counts the use in
 * ngb_rt_mmio_reg_uses and aborts unless ngb_rt_mmio_reg_use_fatal is 0 (tests only). */
extern unsigned ngb_rt_mmio_depth;
extern uint64_t ngb_rt_mmio_reg_uses;
extern int ngb_rt_mmio_reg_use_fatal;
void ngb_rt_mmio_reg_use(const char *who);

#ifdef __cplusplus
}

namespace ngb::kshim {
class Kernel;
}
// Attach the kernel shim instance kernel calls go to (nullptr detaches). Sets the guest memory offset the lifted
// code uses (g_xbox_mem_offset) to the kernel's guest window.
void ngb_rt_attach_kernel(ngb::kshim::Kernel *k);
ngb::kshim::Kernel *ngb_rt_kernel();
// Bind the XBE's kernel thunk table at thunk_va in the attached kernel's guest memory: data slots get the data
// export's address, callable function slots ngb_rt_kernel_va(ordinal), unimplemented ones too (they fail loudly
// when called, ADR 0015). Returns the number of slots written, or -1 if the table is not ok().
int ngb_rt_bind_kernel_imports(uint32_t thunk_va);
#endif

#endif
