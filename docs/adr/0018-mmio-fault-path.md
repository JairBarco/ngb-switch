# ADR 0018: MMIO access path: one device bus, lift-time slow path first, fault-and-decode fallback

- Status: Proposed
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer

## Context
Recompiled Xbox code reaches GPU (NV2A, `0xFD000000`) and audio registers through ordinary loads and stores. ADR 0009
B1 decides that the lifter classifies MMIO at lift time and emits `volatile` plus a slow path only there, while
ordinary RAM gets plain `ldr w, [xbase, wN, uxtw]` (B2). Classification will miss some sites (pointers that come from
data, aliases through the `0x80000000` window). Without a fallback, a missed site reads or writes whatever is behind
the guest window and fails silently.

The desktop precedent handles every MMIO access by a page fault and an arm64 load/store decoder
(`ngb:xboxrecomp/src/platform/mmio_decode_a64.h`, MIT, named in [OVERVIEW.md](../architecture/OVERVIEW.md) and
[REUSE_MAP.md](../architecture/REUSE_MAP.md); not read for this ADR, so its coverage is unverified). On Horizon,
faults are expensive and libnx has one exception stack per process (nfsmw-nx platform notes, cited in
[PLATFORM_LAYER.md](../architecture/PLATFORM_LAYER.md) section 6; single source (1)). ROADMAP M2 asks for "the MMIO
fault path ... with an exception-stack pool, tested with synthetic loads and stores".

## Options considered
1. **Faults only** (desktop precedent): every MMIO access traps. Simple lifter; each register access costs a fault
   round trip, too slow for the push-buffer and audio paths on Horizon (E).
2. **Lift-time classification only** (ADR 0009 B1 as written): fastest; a missed site is silent memory corruption.
3. **Both, sharing one device bus** (this ADR): classified sites call the bus directly; MMIO pages of the guest
   window stay unmapped so a missed site faults, is decoded, served by the same bus, logged with its pc, and resumes.
   The log tells the lifter which sites to classify next. Costs: a decoder, a fault handler per platform.

For the decoder: (a) reuse xboxrecomp's `mmio_decode_a64.h` (MIT, allowed with attribution) or (b) write our own
from the Arm ARM. (b) is chosen: the B2 register-offset form, pairs, Q registers and acquire/release must be covered
and proven by tests anyway, the decoder is about 200 lines, and no attribution or licence tracking is needed.

## Decision
Option 3, implemented in `src/platform/mem/` ([GUEST_MEMORY_MMIO.md](../architecture/GUEST_MEMORY_MMIO.md)):
- `MmioBus`: fixed table of devices with plain-function callbacks; lock-free and allocation-free on the access path,
  so both the slow path and a signal/exception handler can call it.
- `decode_ldst()`: our own AArch64 load/store decoder (Arm ARM DDI 0487, C4.1). Exclusives, atomics, literal loads,
  PRFM and unpredictable writeback forms are refused, so the fault stays fatal.
- `handle_mmio_fault()`: platform-neutral core on a `FaultContext` (x0-x30, sp, pc, v0-v31). Loads change registers
  only after every device read succeeded; writeback and `pc += 4` only on success. Every fault goes to a `FaultLog`
  ring (pc, guest address, instruction, size, result) for diagnostics and lifter feedback.
- `ExceptionSlotPool`: preallocated slots (context + 16-byte-aligned stack), lock-free acquire/release, exhaustion
  counted; default 8 slots of 16 KB (E).
- Entry points: POSIX `SIGSEGV`/`SIGBUS` on arm64 Linux/macOS now (tested on real faults in CI); the Horizon entry
  (libnx exception handler) when a console is available (open question MEM-1). A fault the core does not handle is
  never swallowed: the previous handler runs and the process dies with the original signal.

## Consequences
- Good: a missed MMIO site is loud and self-reporting instead of silent; device behaviour cannot differ between the
  two paths; the decoder is proven against assembler output and on real CPUs before any game code exists.
- Bad: relies on the MMIO pages of the guest window being unmapped, which assumes the reserved-window layout
  (ADR 0009 B2, open question BENCH-1). With the bounds-checked fallback layout the slow path must route out-of-range
  addresses to the bus instead (same bus, no fault).
- Follow-ups: Horizon entry point and its cost per fault (needs hardware); wiring the backends that register NV2A/APU
  with both `MmioBus` and kshim's `MemoryManager::register_device` (K5); lifter use of `FaultLog` records (done:
  per-pc fault sites feed the post-lift classification, [ADR 0021 PERF-11](0021-gate-g0-proxy.md)).
- Open questions MEM-1..MEM-3 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).
