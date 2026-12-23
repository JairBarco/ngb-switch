# ADR 0042: PGO of the lifted C from a matching host profile

- Status: Accepted (2026-12-19). On by default when `<out>/pgo` holds a matching profile (amendment 1, after the
  gates); `--no-pgo` / `NGB_PGO=off` builds without
- Date: 2026-12-19
- Deciders: orchestrator for the founder (rc6 track); implemented by the perf agent
- Implements: [ADR 0041](0041-path-to-stable-30-60-fps.md) item 4 and [ADR 0030](0030-performance-strategy-v2.md) (c)
  (PGO half; the order-file half shipped in #106). Related: [ADR 0026](0026-game-build-optimisation-profile.md)
  (LTO, the PGO make hooks), [ADR 0036](0036-console-memory-layout.md) (console layout)

Labels as in ADR 0021: **(H)** measured on the host, **(E)** estimate, **(U)** unverified.

## Context

The game NRO's `.text` is about 24 MB; 80 % of lifted time sits in about 100 functions (ADR 0030 (c)). On the A57
(48 KiB L1I, 48-entry L1 iTLB, 2 MB shared L2) instruction fetch is an estimated 10-15 % of lifted time (ADR 0041,
Context). PGO lets GCC split hot and cold code, place hot functions together (`.text.hot`) and inline along real
paths. GCC needs a profile from GCC-instrumented code whose per-function checksums equal the Switch build's: the macOS
harness is built with clang (another format), and there is no console profile path.

## Decision

**Train on a Linux arm64 build of the console-layout host harness with devkitA64's own GCC version and the Switch
build's flags and paths, and feed its `.gcda` files to the Switch build.**

1. **Matching compiler.** `gcc:15.2.0` (Debian arm64) is devkitA64's GCC 15.2.0 (same `.gcda` version `B52*`). The
   lifted C is compiled with the Switch Makefile's `GEN_CFLAGS` (`-O2 -fno-strict-aliasing -fwrapv -ffp-contract=off
   -ffunction-sections -march=armv8-a+crc+crypto -mtune=cortex-a57 -fPIE -D__SWITCH__ -DNGB_GEN_HIDDEN=1`, the
   prelude), so the preprocessed code is the console's (`__SWITCH__` gives `NGB_CONSOLE_MEM=1` and
   `NGB_ICALL_RECORD=0`; the lift has no other platform test). The repository is mounted at `/work` and the lift at
   `/gen`, as in the Switch build's container, because GCC hashes source paths into function ids and line checksums.
   Checked: one lifted file compiled with both compilers gives identical `.gcno` graphs (83 of 83 functions, same
   ident, line and CFG checksums); over the whole lift the native profile-use compile reports **0 coverage
   mismatches** (13,139 lifted functions in the profile). The only functions without a record are 41 small static
   inline helpers of the prelude and the toolkit header, which are always inlined (their copies take the caller's
   counts).
2. **Training window.** The intro with no input (0-120 s, movies) and the Chapter 1 scripted gameplay (0-720 s of
   guest time, `gameplay-long`), console layout, sync pusher, deterministic guest clock. 5,674 of the 13,139 lifted
   functions run in it (43 %). Functions it never reaches are compiled as without a profile
   (`-fprofile-partial-training`), so later chapters are not optimised for size.
3. **Flags (`NGB_PGO_USE`).** `-fprofile-use -fprofile-prefix-path=<build dir> -fprofile-correction
   -fprofile-partial-training -freorder-blocks-and-partition` on the lifted C (`NGB_PGO_FLAGS` overrides the last
   two); `-Wcoverage-mismatch` stays an error. `-fprofile-prefix-path` makes the `.gcda` names flat
   (`recomp_0046.gcda`), independent of the build folder. The lifted objects now depend on a stamp of `GEN_CFLAGS` and
   on the profile's files, so switching PGO on or off rebuilds them (before, a flag change reused stale objects).
4. **Tooling.** `tools/host-boot/pgo-train.sh` (image in `tools/host-boot/pgo/`) builds, trains and writes the
   profile folder with `pgo.json` (GCC version, lift hash, prelude-headers hash, toolkit commit). `ngb build` /
   `ngb install --pgo <dir>` (or `NGB_PGO=<dir>`) passes it to switch-build after `pgo.problems` checks it against the
   lift; a mismatch stops the stage. `--no-pgo` / `NGB_PGO=off` is the off switch; `make NGB_PGO_USE=` builds without.
   A `func_order.ld` in the profile folder is passed as `NGB_FUNC_ORDER`.
5. **Profiles stay local** (AGENTS.md, RECOMP-3): execution counts of the player's game, in their `--out` folder.

## Gates (host, same lift, both arms built the same way: Linux arm64 GCC 15.2.0, Switch flags, LTO)

Arms: A = the lifted C with the Switch flags and `-flto` (no profile), B = A plus the `NGB_PGO_USE` flags and the
profile; same runtime, console layout (`NGB_CONSOLE_MEM=1`, `--console-memory`), sync pusher, deterministic guest
clock, fresh root per run, renderer on lavapipe (Mesa's CPU Vulkan) in the colima VM. Runs as in ADR 0041 §1:
(a) scripted gameplay to 320 s, perf window 240-320 s (4,800 frames), renderer off; (b) gameplay capture 0-300 s,
`--deterministic-capture --frames 60`, WAV; (c) intro movie 0-56 s, `--frames 6`, WAV.

| Gate | Result |
|---|---|
| Guest-visible counters | **identical**: (a) 264 of 264, (b) 167 of 167, (c) 166 of 166 (host render-thread counters excluded, as in ADR 0041) |
| WAV | **byte-identical** (b) and (c) |
| `console_stray` (console-layout smoke) | **0** in every run of both arms |
| Frames | (c) 557 frames: the first run of A, made while two other runs loaded the VM, differs from every later run in 2 fade frames (24, 2250), and so does a repeat of the **same A binary**; the later runs of A (2) and B (3) are all byte-identical. (b) 300 frames: the same first, loaded run of A differs from B in one frame (11100) and from a repeat of the same A
binary in that frame; the repeat of A and two runs of B are byte-identical over their common 200 frames (repeats
to 200 s, WAV identical too). So the differences are the renderer's timing under load in the VM (the host render thread), not the lifted code. |
| Indirect-call misses (`NGB_ICALL_STRICT=1`) | 0 |
| Cross-check | The Linux GCC harness reproduces the macOS clang harness's window: flips 14,376 → 19,173 (macOS: 14,377 → 19,173, FRAME_BUDGET.md). |

Higher inlining under the profile (hot paths inline more) produced no guest-visible difference; PGO changes no
semantics, and `-ffp-contract=off`, `-fwrapv` and `-fno-strict-aliasing` stay in force.

## Measured effect

- **Host time (H, colima VM on an M1, one run per arm, noisy):** guest-thread CPU in the 240-320 s window 0.939 →
  0.910 ms per frame (−3.1 %). The M1 hides I-cache effects (ADR 0030 (c)); this is not the console number.
- **Code size (H, harness, LTO):** `.text` 30.8 → 34.6 MB (+12 %): hot paths are inlined and unrolled more, cold
  blocks move to `.text.unlikely` parts; functions the window never ran keep their non-PGO code.
- **A57-like proxy (H, cachegrind, L1I 48 KiB 3-way, L2 2 MiB, window 240-270 s):** instructions −8.8 % (19.0 →
  17.4 M per frame), L1I misses −26 %, L2 instruction misses −8 % (FRAME_BUDGET.md, "ADR 0042 PGO").
- **Switch NRO (devkitA64, NXVK image, the training profile):** every lifted file compiled with `-fprofile-use` and no
  coverage mismatch (a mismatch is a compile error), LTO link and `elf2nro` fine; NRO 48,850,814 bytes (the rc5-era
  package NRO without PGO, same lift, older runtime: 45,286,321). Console A/B owed.

## Amendment 1 (2026-12-19): on by default when a matching profile is present

Approved by the orchestrator for the founder on the condition that the identical-counter gates and the console-layout
smoke pass; both did (Gates above). switch-build now uses `<out>/pgo` (where `pgo-train.sh` writes by default) when
nothing is asked, if it matches the lift; a stale profile there is left out with a `PGO off: ...` log line instead of
stopping the build. An explicit `--pgo <dir>` still must match. Off switches: `--no-pgo`, `NGB_PGO=off`, or no
profile in `<out>/pgo`; `make NGB_PGO_USE=` for a direct make.

## Consequences

- Good: a profile that provably matches the console build, without a console; no semantic change (compiler only).
- Bad: the profile must be retrained after every re-lift or prelude change (about 5 minutes); `ngb install` needs an
  arm64 Docker host to train (Apple silicon or arm64 Linux).
- The real gain is console-only: the host proxies cannot show I-cache or iTLB effects of a 24 MB `.text` on the A57.
  The console A/B is owed (CONSOLE_TEST_CHECKLIST.md §11).

## Amendment 2 (RC12 section 8): more training legs

`pgo-train.sh --extra <input script>:<ms>` (repeatable) adds training legs after the gameplay leg; all legs merge into
the same `.gcda` files and `pgo.json`'s window names every leg. RC12 adds combat and scene transitions,
`--extra fight.txt:420000`, because on the console-like model the combat route's lifted time is spread thin (the hottest
function is under 3 % of the critical path; RC12 section 8 profile), which is the case PGO's layout and inlining help.
The gates above apply unchanged to a profile trained this way: identical guest-visible counters and WAV, and
console-layout smoke at 0.
