# ADR 0035: Guest CPU writes and reads of GPU-resident memory

- Status: Accepted (2026-12-17, standing policy). Design only. **Both items are parked**: the measured title never
  needs them. Phase A (an opt-in diagnostic) may land; phase B lands only on the evidence trigger below.
- Date: 2026-12-17
- Deciders: founder (standing policy, AGENTS.md); proposed by `gpu-renderer-engineer` with the `perf-engineer` and
  guest-memory perspectives
- Board: Q-06 items 3 (detect guest CPU writes to texture and surface memory) and 4 (write back render targets the
  GPU wrote when the guest CPU reads them). Related: [ADR 0018](0018-mmio-fault-path.md) (fault path),
  [ADR 0023](0023-m4-boot-sequence.md) (guest space), [ADR 0025](0025-pgraph-method-renderer.md) amendment 8 (render
  to texture, GFX-14), [ADR 0028](0028-gpu-transform-and-cheaper-combiner.md),
  [ADR 0033](0033-push-buffer-parse-off-guest-thread.md) (pusher thread, device lock, memory ordering),
  MEM-1/MEM-4/MEM-5/MEM-7 and GFX-9 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).

Labels as in ADR 0021: (H) measured on the macOS host harness (Apple M1), (E) estimate, (U) unverified. No number here
is a Switch measurement.

## Context

### How it works now (paths in `src/`)

- **Textures** (`gfx/kelvin.cpp` `Kelvin::texture_stage`, render thread): a decoded-texture cache keyed by DMA,
  offset, format, pitch, rect and palette. An entry validated in the current frame is reused as is; on the first use
  in a later frame the whole source (and palette) is hashed again (`hash64_fast`) and decoded only if the hash
  changed. No write tracking, no page protection. The GPU texture cache (MEM-7, `pgraph/vk_renderer.cpp`) keys on
  that content hash.
- **Surfaces** (`Kelvin::note_render_target`, `rt_stage`): every surface drawn or cleared is remembered by the host
  address of its first byte with a sparse hash (32 bytes per KiB) of its guest bytes. A texture over it samples the
  renderer's image (render to texture). The renderer's pixels never go back to guest memory; a CPU write is noticed
  by the sparse hash once per frame and drops the entry (`rtt_cpu_writes`). `RtEntry::guest_dirty` exists but nothing
  consumes it ("a write-back needs a read fault ... the runtime does not offer yet").
- **The race.** The render thread decodes methods from the tap ring and reads guest memory then, up to one frame
  after the guest pushed them (ADR 0025: "data read from guest RAM is at most one frame old", enforced by the flip
  wait). In `sync` mode the pusher has already parsed the kick, so GET/REF fences tell the guest the GPU is done
  before the render thread has read a byte; in `async` mode (ADR 0033) the same holds one chunk later. A guest that
  recycles texture memory after such a fence (XDK resource tracking waits on exactly those fences) could overwrite
  bytes the render thread has not read yet; a guest that reads a render target after such a fence gets stale bytes.
- **Guest memory.** Host (`platform/mem/guest_space.cpp`): one anonymous shared-memory object mapped at
  `base + [64 KiB, window)` and again at `base + 0x80000000` (the alias), inside a 4 GiB PROT_NONE reservation; the
  ADR 0018 SIGSEGV/SIGBUS handler serves MMIO. Devices read RAM through `RamView` (`kshim::GuestMemory::phys_ptr`,
  the same two views). Console (`switch/boot/boot_runtime.cpp`): **no reserved guest space and no fault entry yet**;
  guest RAM is kshim's owned window (`aligned_alloc`, one 2 MiB-aligned heap block, MEM-4/MEM-5); the libnx exception
  handler is only exercised by `ngb-diag` (MEM-1 open: resume works by restoring the context by hand and clobbers
  x16/x17, `switch/diag/diag_guestmem.cpp`).

### What the title does: measurement

Method (local, not committed): a probe in `rt_boot` wrapping the NV2A `MethodSink` (guest thread, `sync` pusher)
tracked the Kelvin texture and surface state. At every draw it hashed each enabled stage's texture bytes (first use in
the frame and every later use), write-protected those pages on both guest views, and marked the colour and zeta
surface pages GPU-written and no-access; device reads went through a third, never-protected mapping of the same
shared memory. A fault in a tracked page recorded read or write (ESR WnR), the thread and the host pc, and
unprotected that host page. At the flip it re-hashed every texture range used in the frame. Host harness, Apple M1,
`main` `bfbbecd` lift of 2026-12-16, renderer on, `sync`, fresh root, the local gameplay input script, 320 s of guest
time; the "window" is guest time >= 240 s (Chapter 1 gameplay). Two runs gave identical counts (H).

| Quantity | Whole run (19,173 flips) | Window (4,797 flips) |
|---|---|---|
| Texture binds at draws | 3,602,872 | 1,065,596 |
| Distinct texture ranges per flip (avg) | 26.5 | 41.9 (max 120) |
| Distinct texture bytes per flip = today's re-hash volume | 2.97 MiB | **3.69 MiB** (max 7.2) |
| **Item 3:** texture pages CPU-written after their first GPU use in the same frame | **0** | **0** |
| Texture ranges whose bytes changed between first use and the flip (the race) | **0** | **0** |
| Same-frame reuse that saw different bytes (stale under `rehash`) | **0** | **0** |
| Texture ranges changed between frames (caught by today's re-hash) | 2,831 (max 1 per flip) | 0 |
| Render-to-texture samples (`rtt_hits`); CPU writes to drawn surfaces | 106,321; **0** | 57,147; 0 |
| Surface 4 KiB pages GPU-written (per flip) | 835 (3.3 MiB) | 899 (3.5 MiB) |
| **Item 4:** CPU reads of GPU-written surface pages, raw | 2,388 (in 2,384 flips) | 529 |
| ... of which genuine | **0** | **0** |
| Faults from a non-guest thread; neighbour faults (16 KiB host page) | 0; 12 | 0; 4 |

All 2,388 raw reads were one guest function reading one 4 KiB page at physical 0: the "colour target" of a
depth-only pass at colour offset 0 (256x128 R5G6B5). All 46,272 draws there had colour mask 0, so the GPU never wrote
that page; the probe marked it because it did not check the mask. The design below does (a measured false positive).

Limits: one script (boot, menus, Chapter 1 to 320 s); later chapters, cutscenes and the save/photo screens are not
covered. CPU accesses are counted at first touch per page per GPU-write cycle; host code writing guest memory on the
guest thread (kshim services) is included. On this host a protection unit is 16 KiB (4 guest pages).

Costs (H, micro-benchmarks on the same M1): `hash64_fast` 12.8 GB/s, so today's re-hash of 3.69 MiB per flip is
≈ 0.30 ms of render-thread time, ≈ 3 ms at stock clock with FRAME_BUDGET.md's ×10 proxy (E). A protect + write
fault + unprotect round trip is 4.2 µs, a protect + unprotect pair 0.77 µs (16 KiB page, macOS).

**Conclusion: the title, in the measured scenes, needs neither item.** Today's per-frame re-hash already catches
every texture change it makes, the race never happens, and it never reads a surface the GPU wrote. The re-hash cost
(above) is a separate performance question, recorded as PERF-17.

## Options considered

| | Correct within a frame | Closes the race | Steady cost (this title) | Console | `sync` determinism |
|---|---|---|---|---|---|
| **3a. Per-frame re-hash (now)** | no (next frame) | no | 3.69 MiB hashed per flip, render thread (≈ 0.3 ms H, ≈ 3 ms E) | works today | yes |
| **3b. Snapshot texture bytes into the ring at bind time** | yes | yes | a copy (or hash) of every bound texture on the **guest thread**, core 0, the bottleneck (≥ 0.3 ms H per flip, E ≈ 3 ms) | works | yes |
| **3c. Page-protection write tracking, dirty bits, fence on fault** | yes | yes (a write to a page whose last use the render thread has not decoded waits for it) | ≈ 0: protect once per texture, a fault only on a real write (0 measured); removes the re-hash | blocked: no Horizon guest space, MEM-1 unverified, x16/x17 rule for faults at any RAM store, permission change on a heap block (U) | yes: faults happen at the same guest instruction; waits are host time only |
| **3d. Explicit sync points on lock/unlock-style calls** | yes, for D3D-mediated writes only | yes (drain the ring at the sync point) | ≈ 0 | works (no faults) | yes |
| **4a. No write-back (now)** | n/a | n/a | 0 | works | yes |
| **4b. Write-back on read via fault** | yes | yes (the fault drains and reads back before resuming) | 0 unless a read happens; one readback (ms) per occurrence | blocked as 3c, plus a device-side alias that stays readable while the guest views are no-access (U on Horizon) | yes on one host and GPU; bytes depend on the GPU's output |
| **4c. Eager readback at the end of every frame** | no (a read before the copy lands is stale unless the guest waits at the flip) | no | ≈ 3.5 MiB per flip GPU to CPU at 1x, a fence wait per frame (kills the render-thread overlap), a downsample when scaled | works | no, unless the guest blocks at the flip |

3d needs the XDK functions (texture lock and unlock, resource blocking) identified in the lifted code: a
game-derived local annotation, outside the generic runtime, and it misses writes that bypass them. It is the console
fallback if MEM-1 fails (recorded, not chosen).

### Console feasibility of page protection (3c, 4b)

| Need | Host (POSIX) | Horizon |
|---|---|---|
| Change permissions of guest pages | `mprotect`, 16 KiB on Apple Silicon, 4 KiB on Linux | `svcSetMemoryPermission` on heap memory (R, RW, none) per switchbrew (U); 4 KiB pages; splitting a 2 MiB block mapping (MEM-5) costs TLB reach (U) |
| Deliver and resume the fault | ADR 0018 handler (tested in CI) | MEM-1 (U): libnx handler on one exception stack, manual resume clobbering x16/x17. Faults at **any** guest RAM access need lifted code built with x16/x17 reserved (`-ffixed-x16 -ffixed-x17`) or a full-restore resume (U) |
| Device view that never faults | a third mapping of the shared-memory object (the probe used one) | no guest space yet; an alias needs code-memory owner/slave mappings or `svcMapMemory`, whose effect on the source permissions is unverified (U) |
| Per-fault cost | 4.2 µs round trip (H) | unknown (MEM-1) |

## Decision

1. **Item 3: parked.** Flag `NGB_GPU_MEM_TRACK` = `rehash` (default everywhere) | `pages`. `rehash` is today's
   code path, unchanged. If unparked, `pages` (option 3c) is the design: generic, exact, closes the race, removes the
   re-hash, deterministic in `sync`; host first, console after the conditions below.
2. **Item 4: parked.** Flag `NGB_GPU_WRITEBACK` = `off` (default everywhere) | `fault`. If unparked, `fault`
   (option 4b) is the design. Eager readback (4c) is rejected: it costs every frame and is still racy.
3. **Phase A, optional now (host only):** `NGB_GPU_MEM_CHECK=1` productises the probe as a diagnostic that counts the
   table's quantities (default off; no permission change, no handler, no cost when off). It is how a new scene, a
   later chapter or another title shows whether phase B is needed.
4. **Evidence trigger for phase B:** a `NGB_GPU_MEM_CHECK=1` run (any scene) with genuine counts > 0 for the
   item (`tex_pages_cpu_w`, `tex_ranges_changed_flip` or `tex_reuse_stale` for item 3; `rt_cpu_r` after the colour
   mask fix for item 4), or a visible artefact traced to it. For the console, additionally: MEM-1 answered yes, the
   Horizon guest space with a device view, and an `ngb-diag` probe of `svcSetMemoryPermission` on the guest window
   with its cost per fault.
5. **`async` pusher (ADR 0033):** no change. The race is the same in both modes and phase B's fence covers both
   (it waits on the render thread's decoded position, which follows the pusher's).

### Phase B design, for the record (`pages` and `fault`)

- **Tracker** (`platform/mem/page_track.{hpp,cpp}`): a byte per 4 KiB guest page (`clean`, `tex_ro`, `rt_none`,
  dirty bit, last-use ring sequence), host-page aware (a 16 KiB unit is protected and unprotected as one; a fault
  marks the faulting guest page dirty and the rest of the unit "untracked", which forces a re-hash of textures
  there). It changes both guest views together. A hook in the ADR 0018 handler runs first for tracked pages, on guest
  threads only (ADR 0033 section 8); everything else keeps the MMIO path.
- **Device view**: `GuestSpace` maps the backing a third time; `RamView` (pusher, render thread, APU, USB) uses it,
  so device reads and device writes (semaphores) never fault and never set dirty bits.
- **Item 3**: Kelvin asks the tracker to write-protect a texture's pages when it caches it and records the ring
  sequence of each use; a cached entry is revalidated (hash, decode) only if a page is dirty or untracked, then
  re-protected. A guest write fault on a page whose last-use sequence the render thread has not decoded waits
  (bounded, `NGB_GPU_MEM_FENCE_MS`, default 50 ms like the flip wait, timeouts counted) until it has, then
  unprotects and sets dirty. Eviction unprotects.
- **Item 4**: a draw or clear that writes colour (mask non-zero) or depth marks the surface pages GPU-written and
  makes them no-access on the guest views. A guest read or write fault there sends a readback request (surface,
  format, pitch, swizzle, 1x size) to the render thread and waits: the render thread decodes up to the current ring
  position, submits, waits for the fence, copies the image (downsampled to guest size, converted to the guest format,
  swizzled when the surface is) into guest memory through the device view, refreshes the `RtEntry` hash so render to
  texture keeps hitting, and releases the guest, which unprotects and resumes. A write fault after the write-back
  drops the entry as today.
- **Determinism (`sync`)**: faults occur at the same guest instruction in every run; the handler blocks in host time
  and never advances the simulated clock; the bytes a guest sees depend only on the stream (and, for item 4, on the
  renderer's output: identical on one host and GPU, the CPU reference in tests). Replay checks run with both flags
  at their defaults.

## Acceptance (the implementer must make these pass)

`tests/gfx/test_gpu_mem.cpp` (in `make -C src/gfx test`; compiled now, pending until `kelvin.hpp` defines
`NGB_HAVE_GPU_MEM_TRACK`, `NGB_HAVE_GPU_MEM_PAGES` or `NGB_HAVE_GPU_WRITEBACK`; names fixed, checks may be tightened,
never weakened):

| Test | Phase | Proves |
|---|---|---|
| `rehash_default_sees_a_write_on_the_next_frame_only` (**active now**) | today | `rehash` keeps GFX-9's contract bit for bit |
| `gpu_mem_flag_parsing_defaults` | A | flags, defaults `rehash` / `off` / check off |
| `check_counts_a_write_after_use_within_a_frame` | A | the diagnostic's item 3 counters |
| `check_counts_a_read_of_a_gpu_written_surface` | A | the diagnostic's item 4 counters |
| `check_ignores_a_colour_masked_pass` | A | the measured false positive is excluded |
| `check_off_changes_nothing` | A | no cost and no behaviour change when off |
| `pages_sees_a_same_frame_write` | B3 | item 3 within a frame |
| `pages_skips_the_rehash_of_clean_textures` | B3 | the re-hash disappears for clean textures |
| `pages_fence_on_fault_waits_for_the_render_thread` | B3 | the race is closed, bounded wait |
| `pages_equals_rehash_when_nothing_is_written` | B3 | identical output to `rehash` on every golden stream |
| `pages_unprotects_on_eviction_and_retracks_on_reuse` | B3 | cache eviction and protection stay in step |
| `writeback_off_leaves_guest_bytes` | B4 | today's behaviour under `off` |
| `writeback_fault_read_returns_the_rendered_pixels` | B4 | formats, pitch, linear and swizzled |
| `writeback_of_a_scaled_target_downsamples_to_guest_size` | B4 | render scale 2 |
| `writeback_depth_surface_in_guest_format` | B4 | Z16, Z24S8 |
| `writeback_then_cpu_write_drops_the_render_target_entry` | B4 | interplay with render to texture |
| `writeback_masked_colour_pass_never_faults` | B4 | no readback for a mask-0 pass |

`tests/platform/mem/test_page_track.cpp` (in `make -C src/platform/mem test`; real CPU faults on arm64 Linux/macOS,
skip elsewhere; pending until `page_track.hpp` exists): `write_fault_sets_dirty_and_resumes`,
`window_and_alias_views_tracked_together`, `device_view_never_faults`, `host_page_larger_than_guest_page`,
`read_fault_hook_fills_then_resumes`, `non_guest_thread_fault_is_not_absorbed`,
`mmio_faults_unchanged_with_tracking_on`, `tracking_off_changes_nothing`.

Also required for phase B: every existing test unchanged and green with the defaults (`test_kelvin`,
`test_vk_renderer`, `test_posix_fault`, `make -C src/sched replay-check`); a `NGB_GPU_MEM_CHECK=1` gameplay run and a
`NGB_GPU_MEM_TRACK=pages` run reaching the 240-320 s window with flip counts within 1 % of the default run and the
render-thread ms per flip recorded in FRAME_BUDGET.md.

## Implementation plan (for the implementer)

Phase A (may land now; host only, default off):

1. **`src/gfx/kelvin.hpp/.cpp`**: `GpuMemMode {Rehash, Pages}`, `WritebackMode {Off, Fault}`,
   `parse_gpu_mem_mode(const char*)`, `parse_writeback_mode(const char*)` (exact strings, else the default and one
   log line); `#define NGB_HAVE_GPU_MEM_TRACK 1`. Note GPU writes only when the colour mask is non-zero (colour) or
   depth/stencil writes are on (zeta).
2. **`src/recomp_rt/gpu_mem_check.{hpp,cpp}`** (new, host only): the diagnostic as a `MethodSink` wrapper on the
   guest thread, `sync` only (refuse `async` with a log line): Kelvin texture and surface state, per-draw texture
   hashes, flip re-hash, and with `NGB_GPU_MEM_CHECK=2` the protection probe (needs `GuestSpace::fd()` and a third
   device mapping used by `RamView`). Counters as in the table, printed as one `gpu_mem:` report line and in
   `--perf-window-ms` snapshots. Add it to `tools/host-boot/build.sh`.
3. **`src/recomp_rt/rt_boot.cpp`, `tools/host-boot/main.cpp`**: read `NGB_GPU_MEM_CHECK`, `NGB_GPU_MEM_TRACK`,
   `NGB_GPU_WRITEBACK`; install the check; print the modes in the report's pgraph line.
4. **Tests**: turn the five phase A skeletons into real tests (a synthetic `MethodSink` stream and RAM; the probe
   mode on arm64 hosts only). Keep the active test green.
5. **Docs**: FRAME_BUDGET.md or RENDERER.md §7 (how to run the check), PERF-17 measurement on a console when one is
   available.

Phase B (only after the evidence trigger; one PR per item, item 3 first since item 4 reuses its tracker):

6. **`src/platform/mem/guest_space.*`**: `fd()`, `device_view()` (third mapping); `RamView` in `rt_boot` uses it.
7. **`src/platform/mem/page_track.{hpp,cpp}`** and the hook in `posix_fault_host.cpp` (tracked pages first, guest
   threads only, then the MMIO path); `test_page_track.cpp` real.
8. **Item 3 in Kelvin**: protect on cache insert, dirty or untracked revalidation, use sequences, fence on fault via a
   render-thread "decoded up to" atomic published by `PgraphTap`; eviction unprotects; `pages` tests real.
9. **Item 4**: readback request queue on the render thread (`VkNvRenderer::readback_surface`, CPU reference
   `NvCpuRenderer::read`), format conversion and swizzle (`gfx/nv_texture` inverse), `RtEntry` refresh;
   `writeback` tests real.
10. **Console** (only after MEM-1 and the Horizon guest space): `svcSetMemoryPermission` backend, x16/x17 rule for
    lifted code or a full-restore resume, an `ngb-diag` probe for the cost per fault, CONSOLE_TEST_CHECKLIST row.
    Defaults stay `rehash`/`off` until a console run passes.

## Consequences

- Good: no code and no cost now for two items the title does not exercise; a recorded way to re-measure (phase A)
  and a design ready if a scene needs it; the false positive (colour-masked passes) is known before anyone builds a
  write-back.
- Bad: the within-frame staleness and the race stay possible in principle (measured 0); today's re-hash keeps costing
  ≈ 3.7 MiB of hashing per flip (PERF-17).
- Update 2026-12-17 (PERF-17): the re-hash now uses `hash64_wide` and one hash per guest range per frame, ≈ 3.6x
  cheaper on the M1 with every between-frame change still detected (FRAME_BUDGET.md "PERF-17"); the 3.69 MiB figure
  above did not reproduce (0.95 MiB per flip with the counters).
- Follow-ups: PERF-17 (console profile of the re-hash; if it matters, `pages` becomes a performance feature, or a
  cheaper revalidation); re-run the check on later chapters once input scripts reach them.
