# ADR 0022: M3 link: our own lifted-code runtime on the fetched toolkit's lift

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer

## Context
M3's exit criterion is that `ngb build` compiles and links `ngb-switch.nro` from the lifted C, the fetched toolkit
(ngbrecomp's `xboxrecomp/` at `7f884229`, `deps/recompiler.lock`) and our `src/`. ADR 0001 left a checkpoint here:
keep ngbrecomp as the pinned base, or switch to ngbrecomp-nx's standalone runtime if that is the only practical
path to boot.

What the lift actually needs was measured on the founder's disc (counts only; logs stay in `~/ngb-local`): every
lifted chunk compiles on its own, and after the generated dispatch resolves all direct calls, the generated code
refers to 19 runtime symbols outside the C library: the per-thread register block, the guest memory offset and code
range, the indirect-call ring and counters, the three indirect-call tiers (`recomp_lookup_manual`,
`recomp_lookup_kernel`; `recomp_lookup` is generated), INT 2D debug output, x86 port I/O, RDTSC, the busy-wait
back edge, the untranslated-instruction report and two logging hooks. Kernel imports are not direct symbols: the
lifter emits every `call [thunk]` as an indirect call that reaches `recomp_lookup_kernel`, and its macro only lets
a target through when it lies in the title's code range or at or above `0xFE000000`.

The toolkit implements those symbols in its kernel library (`src/kernel/`, Win32-hosted, see ADR 0015 context).
ngbrecomp compiles the generated code with `-O2 -fno-strict-aliasing -fwrapv` (its `CMakeLists.txt`, target
`ngb_gen`); ngbrecomp-nx builds it with CMake and Ninja inside the devkitPro image (`packaging/switch/build-runtime.sh`
at `eb138ef5`, `-j2`). Both read for facts only.

## Options considered
1. **Link the toolkit's runtime libraries** (kernel, d3d8, dsound, ...). Win32 API throughout, duplicates our kernel
   shim, and would need a port before it builds for Horizon.
2. **Switch the base to ngbrecomp-nx's runtime.** Its Horizon runtime exists, but its tree mixes in files that
   transliterate game routines (ATTRIBUTION.md row), so it can only be read, not fetched whole.
3. **Our own small runtime for the generated interface** (`src/recomp_rt/`), routing kernel calls to `src/kshim`,
   with the toolkit used only for the lifter and its generated headers.

## Decision
Option 3; the base stays ngbrecomp's toolkit for lifting (ADR 0001 unchanged, no switch to ngbrecomp-nx).
- `src/recomp_rt/rt_gen_bridge.c` is compiled against the generated headers (`NGB_GEN_TYPES_H`, default
  `recomp_types.h`), so `g_regs` has the lifter's layout; `rt_runtime.cpp` implements the rest in our own code.
- **Import binding (amends ADR 0015's token rule for recompiled code):** a callable thunk slot holds
  `0xFE000000 | (0xE000 + 4*ordinal)`. The low 24 bits are kshim's call token, unchanged; the high byte puts it in
  the lifter's always-allowed kernel range. `ngb_rt_bind_kernel_imports()` writes the table from kshim's
  `bind_imports()`; `recomp_lookup_kernel()` maps the VA back and calls `Kernel::call()` with eax/ecx/edx/esp.
  Unimplemented exports stay fail-loud in the shim (ADR 0015).
- Stubs (ports other than the ACPI timer, unknown indirect targets, untranslated instructions, debug services
  other than print) log once per site and continue; they never fail the link.
- Build: `make APP=ngb-switch NGB_GEN_DIR=... NGB_TOOLKIT_DIR=...` compiles the lifted files with
  `-O2 -fno-strict-aliasing -fwrapv -w`, no `-g`, in parallel, and links them with recomp_rt, kshim, sched, glue,
  devices, platform/mem, platform, the Switch backends, gfx core and overlay. CI runs the same rules on a
  hand-written fixture (`tests/fixtures/synthetic_lift`, workflow `recomp-rt`).

## Consequences
- Good: M3 links with nothing from the toolkit but its lifter output; every runtime symbol is ours, GPL-3.0-or-later,
  host-tested on synthetic data.
- Bad: the register block is per host thread (`__thread`), as the lifter emits it; ADR 0017's single global
  `ngb_guest_cur` needs the generated code moved onto it, or the glue to copy registers at each fiber switch (M4).
- Follow-ups (M4): load the XBE image into the guest window and set `g_xbox_code_lo/hi`; call
  `ngb_rt_bind_kernel_imports`; reserve the 4 GiB guest range so kernel-alias and MMIO accesses reach the ADR 0018
  fault path; an SD-card `IVfs`; the 24 TRACE exports the title imports (interrupts, IRP, crypto, `RtlUnwind`).
