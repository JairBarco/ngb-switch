# Guest memory: MMIO bus and fault path

Status: host-tested implementation (ADR [0018](../adr/0018-mmio-fault-path.md), Proposed). Owner: `recomp-engineer`
(decoder, fault core), `switch-platform-engineer` (Horizon entry point). Code: [`src/platform/mem/`](../../src/platform/mem/),
tests: [`tests/platform/mem/`](../../tests/platform/mem/). Labels: **(1)** one source, **(U)** unverified, **(E)** our
estimate or choice. Nothing here was measured on a Switch; nothing uses game data.

## 1. Where it sits

```
recompiled code
  ├─ RAM access:   ldr w, [xbase, wN, uxtw]           plain memory (ADR 0009 B1/B2)
  ├─ classified MMIO (lift time):  MmioBus::read/write   ──┐
  └─ unclassified MMIO: plain ldr/str on an unmapped page  │
        → CPU fault → platform entry (POSIX signal / libnx exception, MEM-1)
        → ExceptionSlotPool::acquire → copy context into the slot
        → handle_mmio_fault: decode_ldst → effective address → guest = EA - window base
        → MmioBus::read/write  ←───────────────────────────┘
        → registers, writeback, pc += 4 → copy context back → resume
        → FaultLog record (pc, guest address, instruction, size, result)
```

The guest window is `host_base + [0, 4 GB)` (ADR 0009 B2). RAM pages are mapped; MMIO ranges (NV2A `0xFD000000`,
APU, ...) are left without access so any plain access faults.

## 2. Pieces

| Piece | File | Notes |
|---|---|---|
| Decoder | `a64_ldst.*` | LDR/STR all widths and sign extensions; imm12, imm9 (unscaled, pre, post, LDTR/STTR), register offset (UXTW/LSL/SXTW/SXTX, scaled); LDP/STP/LDNP/LDPSW; SIMD&FP B/H/S/D/Q and S/D/Q pairs; LDAR/STLR/LDAPR. Refused: exclusives, atomics, literal, PRFM, LD1-LD4, unpredictable writeback |
| Bus | `mmio_bus.*` | up to 16 devices, overlap/wrap rejected, 1/2/4/8-byte accesses, per-device read/write/reject counters, unmapped counter. Register devices before guest code runs |
| Fault core | `mmio_fault.*` | `handle_mmio_fault`, `FaultContext`, `FaultLog` (64 entries), `ExceptionSlotPool` (up to 64 slots) |
| POSIX entry | `posix_fault_host.*` | `SIGSEGV`/`SIGBUS` handler for arm64 Linux (`regs`, `sp`, `pc`, FPSIMD record in `__reserved`) and macOS (`__ss`, `__ns`); stub on other hosts |

Results: `Handled`, `Undecodable`, `OutsideWindow` (host bug), `AddressMismatch` (reported fault address outside the
decoded access), `NotMmio` (guest fault on a page with no device), `DeviceRejected`. Only `Handled` resumes.

Semantics (E): a load changes registers only after all its device reads succeeded; a 16-byte access is two 8-byte
device accesses, low half first; a pair is two element accesses in address order; if the second store of a pair is
rejected, the first has already reached the device (registers are not changed). Acquire/release accesses need no
extra barrier here: the handler runs between the faulting instruction and the next one, on the same thread.

## 3. Horizon entry point (not written)

Plan, all (U) until checked against libnx source and on hardware: libnx calls a user exception handler on its single
exception stack with a dump of the thread context; the handler acquires a pool slot, copies the dump into the slot's
`FaultContext`, runs the core, copies the context back and returns to the faulting thread. Whether libnx supports
resuming with a modified context from that handler, and what one fault costs, is open question MEM-1. Until it is
answered, classified sites (lift time) are the only MMIO path that is known to work on the console, and the fault
path is diagnostics: record and stop.

## 4. Tests

`make -C src/platform/mem test` (ASan + UBSan) and CTest (`mem_*`); CI workflow `mem.yml` runs gcc and clang on
x86_64 and arm64.

| Suite | Tests | Checks | Covers |
|---|---:|---:|---|
| `test_a64_ldst` | 5 | 126 | 53 accepted encodings produced by the LLVM assembler from our own source lines, 10 refused encodings (7 assembled, 3 hand-built), text formatting |
| `test_mmio_fault` | 13 | 187 | synthetic contexts: widths, sign extension, writeback, the B2 `[xbase, wN, uxtw]` form, pairs, Q, acquire/release, every failure result leaves the context unchanged, log ring, bus rules, slot pool (also 4 threads) |
| `test_posix_fault` | 7 | 23 | arm64 only: real faults from inline-asm loads/stores on a reserved 4 GB window (word, sign-extending, B2, post-index, pre-index pair, store pair, S and Q registers, LDAR/STLR), 20 000 faults on 4 threads, and a forked child that must die on an unhandled fault |

Counts are from macOS arm64 (Apple clang); x86_64 runs report the real-fault suite as a skip.

## 5. Devices on the bus

The NV2A, APU and AC97 models and their windows (`src/devices/`) are described in
[RENDERER.md](RENDERER.md) section 18; their tests drive them through this fault path.

## 6. Open questions

MEM-1..MEM-3 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).
