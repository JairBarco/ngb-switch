# Technical overview (RC14)

How the RC13 and RC14 pieces fit together, with the file that owns each. Companion to the player-facing [USER_GUIDE.md](USER_GUIDE.md)
and to [architecture/OVERVIEW.md](architecture/OVERVIEW.md). Nothing here contains game data, addresses or keys.

Evidence words: **host-tested** means unit tests or the Mac harness; **untested** means never run on a console. Nothing in
the deko3d renderer has run on a console. Where a status is quoted from
`docs/research/DEKO3D_PARITY.md` it is as of that file's date; read the file for the PR numbers.

## 1. The deko3d renderer

### The seam
`pgraph::GpuBackend` ([src/pgraph/gpu_backend.hpp](../src/pgraph/gpu_backend.hpp)) sits above `gfx::NvRenderer`. Everything
above it (PGRAPH tap, Kelvin state and draw decoding, the combiner and vertex-program semantics) is backend-independent.
What was Vulkan-only (pipeline cache and prewarm, budgets, counters, per-pass timing, the presented frame kept on the GPU) is
behind the seam, and no graphics-API type crosses it: frames cross as integers (`GpuFrameHandle`). Two implementations:
`VkNvRenderer` (NXVK on the console, MoltenVK or lavapipe on a host; the one that ships) and `sw::DkNvRenderer`
([src/switch/gfx_dk/](../src/switch/gfx_dk/)). `choose_gpu_backend()` is the one place that reads `NGB_GFX_BACKEND`.
Background and the original gap list: [research/DEKO3D.md](research/DEKO3D.md).

### dk-on-Vulkan stand-in (the shim)
`src/pgraph/dkshim/` ([research/DEKO3D-SHIM.md](research/DEKO3D-SHIM.md)) implements the roughly 70 deko3d calls that
`dk_renderer.cpp` uses on top of Vulkan 1.3, so the console's `DkNvRenderer` compiles unchanged and runs on the Mac. It checks
GPU addresses, object lifetime, descriptor and image hazards, alignment, and keeps GPU state across command lists. The harness
selects it with `tools/host-boot --renderer dk-shim`; frames are compared with `scripts/frame_diff.py`. It is host-only: the
header refuses `__SWITCH__` and no Switch Makefile names it. A pass means the backend logic is right on Vulkan, not on a
console: no DKSH runs, no real driver, no Maxwell scratch, zcull or tiling behaviour.

### DKSH shaders
deko3d takes DKSH (Maxwell code plus a control block), not SPIR-V. Our GLSL goes through `scripts/glsl_vk_to_dk.py` and
devkitPro's `uam` to DKSH; `scripts/gen-pgraph-dksh.sh` writes them as headers for the build. Specialised combiners are built
as a pack by `scripts/gen-combiner-dksh-pack.py` and installed by `ngb install`; without a pack every draw uses the uber
combiner. The **DKSH gate** (`scripts/dksh_gate.py`, run in [.github/workflows/build.yml](../.github/workflows/build.yml))
pushes every renderer shader and permutation through `uam` and fails on a rejection. It proves the compiler accepts them, not
that the Maxwell code is right.

### Zero-copy present
With deko3d, the presenter that records on the renderer's own device replaces the framebuffer presenter, so a frame is not
read back to the CPU each flip. The interface is [src/switch/gfx_dk/dk_present.hpp](../src/switch/gfx_dk/dk_present.hpp):
`make_dk_backend` (swapchain on the game's `nwindow`), `make_dk_compositor` (scale, linear or FSR1, then the overlay draw
list) and `set_dk_consumer_active`, which turns the renderer's `snapshot_frame()` on and, when turned off, waits until no
presented image is still being read. If either factory returns null the framebuffer presenter stays and nothing else
changes ([src/switch/boot/main.cpp](../src/switch/boot/main.cpp), search `open_deko3d`).

### Parity status
See `docs/research/DEKO3D_PARITY.md` (open PR #491, not on main yet) (it lands as its own change; the numbers below are its summary).
Every row is at most host-tested. Summary: device, queue, draws, blend and depth state, textures, render-to-texture, GPU
transform and vertex programs, specialised combiners and the stand-in are done; native BC textures, movie ring and FSR,
shadow maps, bump-env, resolution scale, MSAA, anisotropy, zero-copy present, compositor, frames in flight, eviction and
counters are in open PRs; index generation on the GPU side and the Ryujinx evaluation are gaps. The default flip to deko3d
(draft #490) needs the founder's go after a console checklist. **Vulkan remains the shipped default.**

## 2. The Lex layers (ADR 0048)

[adr/0048-lex-project-layering-and-boundaries.md](adr/0048-lex-project-layering-and-boundaries.md) (status: Proposed) names four
layers as a target for directory ownership and include direction:

| Layer | What it holds | Must not know |
|---|---|---|
| lex-core | scheduler, kernel shim core, device bus, diagnostics, settings engine, pure pacing logic | libnx, Vulkan, deko3d, any title, Xbox register layouts |
| lex-platform-switch | `src/switch`, `src/present`, `src/overlay`, libnx wrappers, presenters, audio out, overclock backends | Xbox semantics, title data |
| lex-xbox-hw | NV2A, `pgraph`, `gfx`, `GpuBackend`, APU, pusher, Xbox kernel exports | Switch APIs, a specific title |
| game-ngb | title policy: annotation set (local), game speed, intro skip, presets, menu content, packaging profile | nothing below may include it |

Rules: game-ngb may depend on everything and nothing depends on it; platform-switch is the only layer that includes libnx,
deko3d or Vulkan headers; xbox-hw talks to GPU, audio and presentation through interfaces it owns (`GpuBackend`, `AudioSink`,
`IPresenter`); core depends on nothing else in the repo. A wrong-way dependency becomes an interface in the lower layer. Game
data stays local-only. The staged extraction (steps 0 to 12) starts after RC13 ships and each step is gated on identity runs;
the audit status is in [research/LEX_AUDIT.md](research/LEX_AUDIT.md).

**Include-direction checker:** `scripts/check_include_direction.py` maps each file under `src/` to a layer by longest path
prefix and reports any include that points the wrong way, plus libnx/deko3d and Vulkan headers outside platform-switch. Report
mode prints a summary and exits 0; `--enforce` fails on an edge not in `scripts/include_direction_baseline.txt`;
`--write-baseline` rewrites it. The baseline holds today's known violations and only ever shrinks. CI runs it in
[.github/workflows/guard.yml](../.github/workflows/guard.yml) (report mode there).

## 3. Cheats architecture

Mechanism only; the repo holds no address, byte pattern or game data. Details in [architecture/CHEATS.md](architecture/CHEATS.md).

- **Table and parser.** User-local `cheats.toml`, rows keyed by the disc image hash; `src/settings/cheats.{hpp,cpp}`
  (`cheats::parse`, `load_file`). Format: [examples/cheats.example.toml](examples/cheats.example.toml). Limits: 12 rows per
  disc, 16 patches of at most 64 bytes per row.
- **Engine.** `cheats::Engine` applies and reverts patches through an `IGuestPatcher`. The master is off at construction; the
  original bytes are read just before a patch is written, so turning off restores them exactly (overlaps are unwound newest
  first). A row whose patches do not all apply stays off with no byte changed. `tainted()` turns true at the first applied
  patch and never clears in the session. `kill()` reverts everything and turns the master off.
- **Guest memory and disc hash.** The front end wires the patcher over guest memory and the detected disc hash
  ([src/switch/boot/main.cpp](../src/switch/boot/main.cpp), `cheat_engine`, `cheat_sync`).
- **Save gate.** `save_blocked(block_saves)` is `block_saves && tainted`. The front end sets `kshim::Kernel::saves_blocked`
  (`set_saves_blocked` in [src/recomp_rt/rt_boot.hpp](../src/recomp_rt/rt_boot.hpp)); in
  [src/kshim/file_io.cpp](../src/kshim/file_io.cpp) a drive under `saves/` then resolves as not writable, which returns the
  status the game already handles for a read-only drive. Reads stay allowed. The game's own wording of the error is not
  controlled by the port.
- **Badge and kill chord.** `overlay::Session` ([src/overlay/session.cpp](../src/overlay/session.cpp)) draws "CHEAT ON" while
  the engine has an active patch and detects ZL+ZR+Minus (`kCheatKillChord`,
  [src/platform/input_map.hpp](../src/platform/input_map.hpp)) held `kCheatKillHoldMs` = 1000 ms, armed only while the master
  is on. Armed and held, the chord is masked from the game and the menu. On completion main calls `kill()`.
- **Preferences.** `[cheats]` in `settings.toml`: `block_saves` (default true) and `rows`. The master has no key.
- Host-tested (`src/settings/tests/cheats_test.cpp`); untested on a console.

## 4. Renderer row and fallback flow

Setting: `general.renderer` (`RendererBackend::Vulkan` default, `Deko3d`) in
[src/settings/settings.hpp](../src/settings/settings.hpp); Settings > Graphics row in
[src/overlay/menu.cpp](../src/overlay/menu.cpp) (applies "later": a restart, with a Restart action when it differs from the
launch value). The decision is the pure function `platform::decide_renderer(env, settings_deko3d, marker)` in
[src/platform/renderer_guard.hpp](../src/platform/renderer_guard.hpp), applied in `main.cpp`:

1. deko3d is wanted when `NGB_GFX_BACKEND=deko3d`, or the variable is unset and the setting says deko3d. Any other value of
   the variable means Vulkan.
2. Not wanted: a stale marker is consumed; nothing else runs or logs.
3. Wanted and the marker `settings.toml.renderer-active` exists: Vulkan this launch (`fell_back`). If the setting asked, the
   marker is consumed and `settings::fall_back_to_vulkan` rewrites the setting (previous file kept as `.bak`) and the menu
   shows a notice. If the env override asked, the marker stays so every launch keeps ignoring the override until the line is
   removed.
4. Wanted, no marker: the marker is armed, then `open_native_backend` tries deko3d alone. If it is not built in or `open()`
   fails, it is closed, the marker is disarmed, the setting falls back to Vulkan, and the display opens on NXVK as if it had
   not been asked for. `NGB_GFX_DEKO3D_FAIL=1` forces this path for tests.
5. The marker is removed at the first game frame or a planned exit (`RendererGuard::disarm`). Every outcome is a
   `GFX_BACKEND` diagnostics line.
6. After a successful open, a runtime deko3d error makes the renderer fatal and `GameFrames` switches to the CPU reference
   renderer (the existing R-06 path; shared code, deko3d error callback untested).

Host-tested: the decision table, the marker and the fallback with a fake backend. The self-test chain
(`src/platform/selftest_session.hpp`, `NGB_SELFTEST=1`, modes M0 to M5) is the console proof plan; **untested on hardware**.

## 5. Identity gates and the RC13 fast gate (concept)

Hot-path changes (pusher, scheduler, `pgraph`, APU) must not change behaviour. The **identity gate** runs the same short
recorded routes (a card route, a fight route, a movie route) on the Mac harness with the deterministic sync pusher, before
and after a change, and requires frames and the audio output to be identical, along with `ctest` and, where the change
touches threads, ThreadSanitizer. Flags are default-off until they pass, scalar reference paths are kept, and anything that
cannot be proven identical waits (ADR 0048 "Staged extraction order"; the pusher background is
[adr/0033-push-buffer-parse-off-guest-thread.md](adr/0033-push-buffer-parse-off-guest-thread.md)).
Perf claims use the A/B kit and definitions in [perf/CPU_METRICS.md](perf/CPU_METRICS.md).

The **RC13 fast gate** (testing policy in [research/RC13_PLAN.md](research/RC13_PLAN.md)) is one batch script run before a
build goes to the console: the candidate build, a few short identity routes, a TSan subset, a shader (SPIR-V) pin check, a
short stall run and a short soak, ending in a table. It targets about an hour; the full gate (all routes, a long soak, full
TSan) is for a final release candidate only. The script and its numbers live outside the repo.

## 6. RC14: the load caches (on by default)

What loading costs: the guest opens thousands of files at a scene change, and on the console each open walks the folder through the
host file system. RC14 turns three caches on by default (evidence: **host-tested** and the Mac slow-storage model; **untested** on a
console; Mac model: card-route load 193 s to about 112 s, worst file open 1.9 s to 0.2 s). All of them are in
[src/kshim/file_io.cpp](../src/kshim/file_io.cpp) and the VFS layer under it, and are reported at start.

| Switch | Default | What it does | Where |
|--------|---------|--------------|-------|
| `NGB_IO_WR_CACHE` | on | the writable-folder cache: names learned on the cache drives (X: Y: Z: C:) are kept until the next name-changing call | `IoState::wr_cache`, `kernel.hpp` `io_wr_cache` |
| `NGB_IO_FAST_LIST` | on | name resolution lists folders by name only (`IVfs::list_names`: no stat per entry, no container probe) | `names_only`, `vfs.hpp` |
| `NGB_IO_HDR_KEEP=N` | 32 | the N most recent zpack containers stay open after their last close (parsed header and block table), so a reopen reads no header | `zpack_vfs.cpp`, `kernel.hpp` `io_hdr_keep` |
| `NGB_IO_OPEN_PREFETCH=1` | off (opt-in) | warms the next files of a learned open sequence on the I/O worker | `open_prefetch.hpp` |

- **Kill switches:** `NGB_IO_WR_CACHE=0`, `NGB_IO_FAST_LIST=0`, `NGB_IO_HDR_KEEP=0` in `ngb-env.txt`, or the Lab row **Load caches
  (test)** (Default / Off; Off writes the three zeros, Default removes the lines; restart needed). The row reads Off only when all
  three are 0.
- **Boot line:** `IO_CACHES wr_cache=1(config) fast_list=1(config) hdr_keep=32(config) open_prefetch=0(config)` in the diag log; the
  parenthesis says whether the value came from the build's default (`config`) or from `ngb-env.txt` (`env`).
- **Log lines for the load work** (log only, no behaviour change): `LOAD_IO` (per-scene open and read cost) and `DEV_WAIT` (the
  device wait split by pusher phase). Export logs bundles the diag file that carries them.
- **An open that runs out of host file descriptors** drops the kept containers and retries, so `HDR_KEEP` cannot cause an open to
  fail for want of an fd.

## 7. Lab test rows (opt-in, restart needed)

Settings > Lab has rows that write `ngb-env.txt` lines so a console visit needs no file editing: Renderer (test override), Ryu A/B,
Run self-test chain, deko3d forced fallback test, Shadow PCF test, Device hold cap (test), Dyn-res cadence (test), Load caches
(test), plus the actions Replay check, Probe check, Capture next frame and Export logs. Rows that group several variables are
declared with `grouped_sets()` in [src/overlay/menu.cpp](../src/overlay/menu.cpp); a row shows its launch value from the
environment, so a hand edit that only half matches shows Default / Off.

## 8. Still console-gated

Everything below is **untested** until a console visit; the Mac cannot answer it.

- **deko3d performance:** GPU milliseconds, frame pacing and heat; whether it beats Vulkan at all (combat is GPU-bound and a new
  API may not change that). Run-through of every effect against NXVK is the go/no-go in
  [research/RC13_PLAN.md](research/RC13_PLAN.md).
- **Fallback on hardware:** the start failure path, the crash-loop marker and the mid-run CPU-renderer fallback on a real
  console, including `NGB_GFX_DEKO3D_FAIL=1`.
- **Low-level checks** (parity doc, "Console-only checks"): front-face winding and origin, depth sampling of zeta buffers,
  zero vertex-buffer binds on raw draws, the GPU timestamp unit, Maxwell 2D-engine linear sampling, MSAA resolve; plus any
  DKSH miscompile, register pressure and scratch needs.
- **Cheats:** the save block and the kill chord with real input, and the game's reaction to a refused save.
- **The load caches:** the console load time with and without them (Lab > Load caches (test)), and fd pressure on the SD card.
- **NGB_PUSHER_FAST CPU gain** and the effect of clocks, PGO and bounds checks on the A57.
- **The Ryu guard-band hypothesis:** the working hypothesis is that the broken Ryu look comes from large in-front triangles
  (beyond the guard band) reaching the GPU unclipped, which a CPU clip or CPU transform would avoid. It is a hypothesis: the
  opt-in switches `NGB_PGRAPH_GUARD_CLIP`, `NGB_PGRAPH_CPU_SKIN` and `NGB_PGRAPH_W_MIN` exist only to test it. On a local
  capture, the clip changed no pixel on the Mac model; the console effect is untested, and the A/B needs the CPU-transform
  control run described in the parity doc.
