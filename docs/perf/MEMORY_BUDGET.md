# Memory budget (ADR 0030 item n)

> Host numbers (H), estimates (E) and documented figures with a source. **Nothing here is a Switch measurement**;
> the console checks are in [CONSOLE_TEST_CHECKLIST.md §11](../CONSOLE_TEST_CHECKLIST.md). Only aggregates are
> published: runs, logs, the lift and the binaries stay in `~/ngb-local` (AGENTS.md).

Owner: `switch-platform-engineer`. Code: [`src/platform/mem/mem_budget.hpp`](../../src/platform/mem/mem_budget.hpp)
(ledger and planner), [`src/kshim/guest_mem.hpp`](../../src/kshim/guest_mem.hpp) (lazy commit), the game NRO's
start-up ([`src/switch/boot/main.cpp`](../../src/switch/boot/main.cpp)) and the host harness
(`tools/host-boot`, `--mem-sample-ms`).

## 1. What the process gets

| Launch | Process memory | Source |
|---|---|---|
| Application (homebrew menu started from a game's title: "title takeover") | about 3.2 GB; hbloader gives the NRO all of it but 2 MiB, rounded down to 2 MiB (minus 96 MiB if the title records gameplay) | hbloader `calculateMaxHeapSize` (switchbrew/nx-hbloader `source/main.c`, read 2026-12-16); [RENDERER.md §11](../architecture/RENDERER.md) (3,185 of 3,189 MB in use at start, `nfs:docs/platform-notes.md`) |
| Library applet (homebrew menu from the album) | about 400 MB, also capped by hbloader's `applet_heap_size` / `applet_heap_reservation_size` settings | [RENDERER.md §2, §11](../architecture/RENDERER.md) (`nfs:sdk/src/ui/runtime_switch.cpp:66-71`); hbloader `setupHbHeap` |

The NRO's own segments are carved out of that heap (hbloader), so code counts against the same pool. At run time
the game NRO asks the console instead of trusting these figures: `svcGetInfo(InfoType_TotalMemorySize)` ("total
memory available, free + used", switchbrew wiki SVC) and `appletGetAppletType()` (Application or
SystemApplication = application mode, anything else = applet). `InfoType_UsedMemorySize` ("codebin + main-thread
stack + allocated heap") is sampled once a second for the `MEM_STATS` peak.

## 2. Budget table (whole process, Switch build)

Measured columns: Chapter 1 gameplay on the host harness (§4), renderer on from boot. "Cap" is the planner's
application-mode default ([`default_budget`](../../src/platform/mem/mem_budget.hpp)).

| Item | Cap (application) | Applet floor | Host peak 1x (H) | Host peak 2.25x + 4x MSAA (H) | Basis / status |
|---|---|---|---|---|---|
| Guest window (`KernelConfig::window`) | 128 MiB | 128 MiB | committed 61.6 MiB, resident 60.8 MiB | same | the memory manager never commits more than `ram` = 64 MiB (`MemoryManager::budget_pages`); the window's upper half is only reachable through raw lifted accesses |
| 4 GiB reserved virtual window | 0 (address space only) | 0 | 4 GiB VA, unbacked | same | BENCH-1, emulator-verified (code-memory object in the ASLR region); not used by the game NRO on Horizon yet |
| Lifted code + runtime (NRO image) | measured at start | same | — | — | **.text 22.34 MiB**, rodata 0.10, data 0.02, bss 1.19 MiB = **23.6 MiB** (local game ELF, 2026-12-16 build, PERF-9 flat table gone) |
| Heap (malloc/new: kernel objects, Kelvin state, CPU-side texture decode, I/O staging) | 128 MiB | 128 MiB | 121.0 MiB | 122.0 MiB | macOS malloc zones in use; includes the host renderer's CPU-side buffers |
| Renderer rings (2 contexts) | 304 MiB (caps 64/16/8/64 x 2) | 20 MiB | 95.0 (8 grows) MiB | 95.0 (8 grows) MiB | amendment 10: start at 10 MiB per context, grow on demand |
| Render targets (colour, MSAA, zeta) | 192 MiB soft (`set_target_budget`) | 48 MiB | 10.0 MiB | 225.2 (settles at 160.3; 285 evictions) MiB | applied by the planner; working set may exceed it (amendment 10) |
| Texture cache | 256 MiB | 64 MiB | no byte counter; the host's Metal graphics footprint (textures, targets, rings, driver) reached **≈ 3.5 GiB** in 2,324 allocations (2,500 textures live at the end; count cap 4,096) | same pattern (2,678 textures live at the end) | RENDERER.md §11 estimate; advisory until the renderer has a byte cap (§6) |
| zpack decoded-block cache | 1 MiB (8 x 128 KiB) | 0.25 MiB | 0 (not in the boot path yet) | 0 | `ZpackVfs` `cache_blocks` knob, read only |
| Audio (APU mixer ring, audout buffers) | 2 MiB | 2 MiB | < 0.1 MiB (E, from sizes) | same | 4,800-frame stereo s16 ring + 3 x 1,024-frame buffers |
| Stacks: boot thread, guest threads, guest fibers | 128 MiB | 128 MiB | 96 MiB reserved: 6 guest threads + 16 fibers live x 4 MiB + 8 MiB boot thread | same | 8 MiB boot thread; 4 MiB per guest thread and per guest fiber (`rt_boot`, `rt_fibers`); lazy on POSIX, committed on Horizon (`memalign` + `svcMapMemory`) |
| Overlay (frame image, draw list, font) | 16 MiB | 16 MiB | **unmeasured** (E: one 1080p RGBA8 image = 7.9 MiB on the readback path) | — | — |
| libnx + NXVK/Mesa (BO cache), swapchain, transfer memory | 160 MiB | 160 MiB | **unmeasured** (console only) | — | Mesa `NOUVEAU_HORIZON_BO_CACHE_MB` default 128; 3 x 1080p RGBA8 swapchain 25 MB (RENDERER.md §11) |
| Headroom (planner) | 64 MiB | 64 MiB | — | — | never planned into a cap |
| **Planned total** | **1,403 MiB** | **782 MiB** | process footprint 3,849 (3,584 of it graphics) MiB | 4,081 MiB | host footprint includes MoltenVK and macOS frameworks |
| **Against the limit** | **fits in ≈ 3,200 MiB** (≈ 44 %, before the texture finding below) | **does not fit in ≈ 400 MiB** | — | — | applet mode: clear error on the boot screen, game starts at the floors |

## 3. Planner, caps and fallback

`plan_budget(want, limit, mode)` adds the caps and a 64 MiB headroom. Over the limit, the reducible caps halve in a
fixed order until each reaches its floor: texture cache (256 → 64 MiB), rings (304 → 20 MiB), render targets (192 →
48 MiB), zpack cache (1 → 0.25 MiB). If even the floors do not fit, the plan carries a message, e.g. in applet mode:
"memory budget: needs N MiB with every cache at its minimum, 400 MiB available as applet (fixed part F MiB). Start the
homebrew menu from a game (application mode, about 3.2 GB) instead of the album (applet mode)." The game NRO logs
`MEM_BUDGET` (mode, limit, caps, fallbacks) and `MEM_BUDGET_OVER` (the message) in `boot-ui.log`, shows the message on
the boot screen, and starts anyway at the floors: the fixed figures are estimates, and the console check decides
whether applet mode can ever work (standing policy, MEM-6).

Applied today: the render-target budget (`GameFrames::Options::target_budget` → `VkNvRenderer::set_target_budget`).
Advisory until their owners add a knob (ADR 0028 agent; out of scope here): texture-cache bytes and ring caps
(`kVtxCap` and friends are constants in `vk_renderer.cpp`), and the zpack cache (not constructed by the boot path yet).

Tests (synthetic): `tests/platform/mem/test_mem_budget.cpp` (ledger peaks, thread safety, application defaults fit,
fallback order and floors, the applet error text) and `tests/kshim/test_mm.cpp` `guest_window_lazy_commit_granules`.

## 4. Host measurement (2026-12-16)

Method: a private copy of the gameplay lift (`~/ngb-local/build-mem`, from `build-fx2`, toolkit `7f884229`),
`tools/host-boot` at `GEN_OPT=-O2` with the renderer (MoltenVK) on from boot, fresh roots, the PERF-7..13 input
script, deterministic guest clock, `--time-limit-ms 320000 --perf-window-ms 240000 --mem-sample-ms 250` (Chapter 1
gameplay in 240-320 s), Apple M1. Run A: `NGB_PGRAPH_SCALE=1`; run B: `NGB_PGRAPH_SCALE=2.25 NGB_PGRAPH_MSAA=4`.

| Peak (H) | A: 1x | B: 2.25x + 4x MSAA |
|---|---|---|
| Guest window committed (memory manager granules) / resident (`mincore`) | 61.6 / 60.8 MiB | 61.6 / 58.6 MiB |
| malloc heap in use | 121.0 MiB | 122.0 MiB |
| Rings (both contexts) | 95.0 MiB, 8 grows | 95.0 MiB, 8 grows |
| Render targets | 10.0 MiB | **225.2 MiB** (over the 192 MiB soft budget; settles at 160.3) |
| Ledger total peak (window + heap + rings + targets) | 287.6 MiB | 496.1 MiB |
| Process footprint (`phys_footprint`) | 3,849 MiB | 4,081 MiB |
| of which Metal/MoltenVK graphics memory (`footprint`, run B at 118 s) | — | 3,584 MiB in 2,324 allocations |
| `operator new` calls per gameplay frame (whole process) | 672 | 823 |
| Guest fibers started / freed / live (320 s); guest threads created / exited | 121 / 105 / 16; 51 / 45 | same |

Findings:
1. **The guest window needs 64 MiB, not 128.** The memory manager caps commits at `ram` (64 MiB) and the gameplay
   peak is 61.6 MiB committed, 60.8 resident: with lazy backing the upper 64 MiB of the window never needs memory.
   On the Switch today it is one eager heap block (MEM-4).
2. **Graphics memory is the risk, not the CPU side.** Everything the ledger sees stays under 0.5 GiB even at 2.25x
   with 4x MSAA, but the host's Metal footprint reached about 3.5 GiB: texture images (up to 4,096 by count, no byte
   cap), targets and rings, each a separate driver allocation. MoltenVK's per-allocation behaviour is not NXVK's, so
   this is not a console figure, but nothing in the renderer bounds texture bytes today, and the same working set
   on the Switch would not fit in 3.2 GB. A byte-budgeted texture cache wired to this plan (MEM-7) is the most
   important follow-up for the ADR 0028 owner.
3. **Render targets exceed the soft budget** at 2.25x + 4x MSAA (225 vs 192 MiB peak), as amendment 10 described;
   the planner's applet floor (48 MiB) would force evictions every frame at that scale.
4. Host CPU-side memory is flat across scales (heap 121-122 MiB), so the heap cap does not depend on the preset.

## 5. Cheap wins

- **Lazy commit of the guest window (implemented, portable part).** The memory manager reports each committed page;
  `GuestMemory` counts 64 KiB granules and calls a commit hook once per new granule (the runtime feeds the ledger).
  On POSIX the owned backing is an anonymous mapping (pages appear on first touch, no 128 MiB memset); the harness's
  4 GiB space was already lazy (shared memory). **Horizon:** libnx has no demand paging. What it allows is what
  BENCH-1 used: reserve the window (`virtmemFindCodeMemory` + `virtmemAddReservation`) and back it with code-memory
  objects made from heap blocks (`svcCreateCodeMemory`, `svcControlCodeMemory` MapOwner, needs the loader's syscall
  hints). Backing it granule by granule from the commit hook (one object per 2 MiB) is the follow-up once the
  Horizon 4 GiB window replaces the owned buffer (BENCH-1, MEM-1 console runs); until then the Switch backing is one
  heap block, so the saving there is the measured gap between 128 MiB and the committed peak (MEM-4).
  `svcMapPhysicalMemory` is the other route; it needs a nonzero NPDM SystemResourceSize (switchbrew SVC 0x2C), which
  an NRO under hbloader does not control (unverified), so it is not used.
- **Big pages (documented, alignment only).** libnx exposes no page-size or huge-page API. Horizon's page tables use
  larger blocks when virtual and physical ranges are aligned (unverified for the 4.x+ kernel, no public source in
  libnx); the owned Switch backing is now 2 MiB aligned (`aligned_alloc(2 MiB)`) so that is possible. Console A/B in
  §11 of the checklist (MEM-5).
- **Pool allocators (measured, not added. Guest fibers do not churn (121 started in 320 s, 105 freed, 16 live; one 4 MiB stack each, already freed through `MmDeleteKernelStack`); kernel objects and IRPs live in the guest's own pool (`kshim::Pool`, 64 KiB arenas in guest memory), not the host heap; the whole process makes 672 `operator new` calls per gameplay frame (renderer included), about 34 µs per frame on the M1 at 50 ns each (E), ≈ 0.3 ms stock (E, x10). Below the other items; the renderer's per-frame allocations belong to the ADR 0028 owner (item 12, GPU hygiene)).**
- **Caps and fallback** (§3).

## 6. Follow-ups

- Renderer knobs for texture-cache bytes and ring caps, wired to the plan (ADR 0028 agent).
- Horizon lazy backing on the reserved window (after BENCH-1 / MEM-1 on the console).
- Console: `MEM_BUDGET` and `MEM_STATS` lines in applet and application mode (CONSOLE_TEST_CHECKLIST §11).
