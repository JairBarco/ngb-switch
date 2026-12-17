# ADR 0036: Console memory layout: every guest access bounds-checked, no fault path

- Status: Accepted (2026-12-17, standing policy)
- Date: 2026-12-17
- Deciders: founder (standing policy, AGENTS.md); proposed by the console-hang investigation
- Related: [ADR 0018](0018-mmio-fault-path.md) (fault path, host only), [ADR 0021](0021-gate-g0-proxy.md) PERF-11
  (MMIO classifier), [ADR 0023](0023-m4-boot-sequence.md) (reserved 4 GiB guest space),
  [ADR 0030](0030-performance-strategy-v2.md) item 5 (register promotion and MMIO)

Labels as in ADR 0021: (H) measured on the macOS host harness (Apple M1), (E) estimate, (U) unverified. No number here
is a Switch measurement.

## Context

Lifted code addresses guest memory as `g_xbox_mem_offset + va` for any 32-bit `va` (the generated `XBOX_PTR`). On the
host the runtime reserves 4 GiB behind that base (`platform/mem/guest_space`), maps RAM at 0 and its kernel alias at
0x80000000, and installs the ADR 0018 fault handler, so a device register access that the classifier did not rewrite
faults into the device bus. On Horizon `GuestSpace::supported()` is false and there is no fault handler: the guest
window is kshim's own 128 MiB allocation. Every access outside it touches an arbitrary host address.

The console hang (founder's diag-002: abort 0.1 s into the boot; diag-003: stuck at "Booting...") was first blamed on
the 74 accesses the classifier left to the fault path. A console-faithful host run (`host-boot --console-memory`: no
reserved space, no fault handler, kshim's window only) showed otherwise (H):

- The run aborts at boot in XAPI's kernel-section scan, a plain read of the kernel PE header at `0x8001003C`. Constant
  non-device addresses are never rewritten, and guarded accesses send every non-device address to `base + va`, so on the
  console **every access to the 0x80000000 alias** (contiguous memory: push buffer, textures; about 14 million per
  guest second in gameplay) and to the kernel header page lands 2 GiB past the window.
- The 74 skipped sites were not MMIO: they were `x & MEM32(a)` loads (x86 `and reg, [mem]`) that the classifier read as
  the unary address-of `&` (fixed: `_address_of`).
- The lifter's block string operations (`rep movs` via memcpy, `rep stosb` via memset; 1,488 sites) take raw
  `XBOX_PTR` host pointers outside the MEMn macros. One of them copies from APU memory (0xFE83xxxx): on the host those
  reads were served by the fault handler (48 faults per 120 s run), on the console they would read unrelated memory.
- "0 of 0 fault-site functions found" only means no site list was given (`NGB_MMIO_CLASSIFY=auto` is then `all`).

## Decision

1. **Console layout in the prelude** (`NGB_CONSOLE_MEM`, on under `__SWITCH__`; `-DNGB_CONSOLE_MEM=1` for the host
   harness through `NGB_CONSOLE_MEM=1 tools/host-boot/build.sh`). `XBOX_PTR` becomes `ngb_xptr`: one compare against
   the window (`NGB_CONSOLE_WINDOW`, 128 MiB); the alias above the kernel header page is folded inline with one more
   compare; everything else calls `ngb_xslow` (rt_runtime.cpp), which serves the alias's first 64 KiB, the kernel header
   page (its own buffer, filled by rt_boot as the reserved space's page is), the alias tail, and otherwise a scratch
   page with a `console-mem` log line and the `console_stray` count in the boot report. No access reaches host memory
   outside the window. The guarded accessors test the window first (one compare, as before), then the alias, then the
   device range. Stack accesses stay unchecked: guest stacks come from `MemoryManager::create_stack` (window VAs), so
   `PUSH32`/`POP32` and esp-relative accesses (renamed `NGB_STK_*` by the classifier) use the plain base. The
   generated header's two inline MMX helpers are rebound to the checked pointer.
2. **Classifier** (`mmioclassify.py` VERSION 4): the binary-`&` fix; in `mode="all"` esp-relative accesses are renamed
   `NGB_STK_*` and block string operations go through `NGB_BLOCK_PTR` / `NGB_BLOCK_PLAIN` / `ngb_memset8`, so a block
   that is not plain window memory takes the lifter's own guarded element loop. On host builds all of these are the
   original code. Any raw `XBOX_PTR` use left (other than locked read-modify-writes) counts as skipped. The new prelude
   helpers are register-free for register promotion (`regpromote.py` VERSION 3).
3. **Build guard**: `switch-build` refuses a lift unless `NGB_MMIO_CLASSIFY` resolves to `all` and no access was left
   to the fault path (`build.py _guard_console_mmio`).
4. **Smoke run**: `ngb package --verify --smoke` and `ngb install` build the harness with `NGB_CONSOLE_MEM=1` and run it
   with `--console-memory` by default (`NGB_SMOKE_MEMORY=host` for the host layout), and fail on `console_stray > 0`.
   The Mac smoke run can no longer pass on a lift the console cannot run.

## Measurements (H, rc2 lift, 120 s no-input runs, CPU of the guest thread over guest seconds 30 to 120)

| Build | Result | CPU s / 90 guest s | Instructions |
|---|---|---|---|
| Host layout (unchanged) | pass: 7,182 flips, 7,200 vblanks, 61,421 file opens, 48 MMIO faults | 12.73 / 12.75 | 197.4 G |
| Console layout | pass: same counts, 0 faults, `console_stray=0` | 13.44 / 13.47 | 209.4 G |
| Host build run with `--console-memory` (old shape) | SIGBUS at boot (the console abort) | - | - |

The checks cost about 5.6 % of guest-thread CPU on the host proxy (E: similar on the A57, unverified). Earlier
variants measured +27 % (alias served out of line) and +12 % (alias folded with a separate kernel-page compare,
stack accesses checked), so the alias fold and the unchecked stack carry most of the saving.

## Not done (follow-ups)

- **A console fault handler** (libnx exception handler, emulate the access and resume) as defence in depth: not built.
  Resuming needs the faulting context written back, which libnx's `__libnx_exception_handler` path does not do for a
  retail homebrew process (U); with no access left to a fault path it would only catch bugs. Recorded as CMEM-1 in
  OPEN_QUESTIONS.md.
- Locked read-modify-writes (`RECOMP_ATOMIC_*` on `XBOX_PTR`, 31 sites) use the checked pointer but never reach the bus;
  a device address there would land on the scratch page and be reported (`console_stray`). None was seen.
- A reserved guest space on Horizon (code memory or `svcMapMemory` into the alias region, probed by the diag NRO)
  would make the checks unnecessary; not attempted here.
