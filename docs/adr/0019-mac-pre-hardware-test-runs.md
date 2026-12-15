# ADR 0019: Pre-hardware test runs on macOS

- Status: Proposed
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by ngb-investigator. Legal parts are a **working assumption, not legal
  advice; lawyer review owed** (see "Legal" below and [MAC-1](../OPEN_QUESTIONS.md#pre-hardware-testing-adr-0019)).

## Context
The founder wants to see the port boot and run on their Mac (Apple Silicon, macOS) before the Switch install. Three
routes exist: (a) run our NROs in a Switch emulator, (b) build the runtime natively for macOS, (c) use what already
runs on a Mac: host tests, the bench proxy, and the diagnostics NROs.

Facts from this repository (2026-12-15, `origin/main` at `0bfc140`):
- The portable code already builds and passes on this Mac (arm64, macOS 27, Apple clang). These suites ran under
  ASan+UBSan: `make -C src/sched test` (asm and threads backends, "traces match"), `make -C src/kshim test` (366
  exports covered) and `make -C src/glue test` ("glue_game: 2 tests, 4548 checks, 0 failed").
  `src/sched/fiber.cpp` has an `__APPLE__` path for the arm64 fiber switch.
- `scripts/build-host.sh` documents macOS. `bench/results/macos-arm64-m1/` holds an M1 proxy campaign, labelled
  "proxy-measured … not Switch numbers" ([BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md)).
- The platform layer is already split: portable logic in `src/platform/`, libnx glue only in `src/switch/backend/`
  ([PLATFORM_CODE.md](../architecture/PLATFORM_CODE.md)). [PLATFORM_LAYER.md §9](../architecture/PLATFORM_LAYER.md)
  plans host stubs.
- The renderer targets Vulkan on NVK ([ADR 0003](0003-renderer-backend-switch.md)). CI renders synthetic scenes on
  lavapipe (`.github/workflows/gfx.yml`). `tests/gfx/vk/vk_scene_runner.cpp` requests Vulkan 1.0 and does not enable
  portability enumeration, so it would not list a MoltenVK device without a small change.
- All CI runs on Ubuntu (x86_64 and `ubuntu-24.04-arm`). No macOS job exists.
- `GuestMemory` (`src/kshim/guest_mem.hpp`) is a window with a host base, not an identity map. This matters because
  macOS arm64 processes reserve the low 4 GB as `__PAGEZERO`, so guest addresses cannot be mapped 1:1 on a Mac.
  That macOS fact is from general knowledge and **unverified** here.

## Options considered

### (a) A Switch emulator on macOS, local only

**Upstream status.** The original Ryujinx stopped on 2024-10-01 after Nintendo contacted its lead developer
([Wikipedia](https://en.wikipedia.org/wiki/Ryujinx)). yuzu stopped earlier, in 2024 (**unverified** here, not
re-read).

**Maintained forks that ship macOS builds:**
- **Ryubing**, a Ryujinx fork under MIT.
  - Source: <https://git.ryujinx.app/ryubing/ryujinx>.
  - Website source: <https://github.com/Ryubing/Website> at `8286c57`. Its `src/lib/consts.ts` links a macOS arm64
    stable download, and its download page says "Only Apple Silicon Macs are properly supported".
- **Eden**, under GPL-3.0-or-later.
  - Source: <https://git.eden-emu.dev/eden-emu/eden>.
  - Its README lists macOS builds (read on the mirror <https://codeberg.org/Lost-Saint/eden>).
  - Third-party coverage calls the macOS build experimental (**unverified**).

**Recommended emulator: Ryubing.** It is the maintained fork with a first-class Apple Silicon build, and its source
states the homebrew behaviour. The canonical Forgejo host blocks automated reads (an Anubis challenge), so the code
below was read on a GitHub copy, `Leuconoe/Ryubing` at `69f2c09` (2026-11-05). That copy is **unverified** against
canonical. The current release number is **unverified** for the same reason.

**Homebrew NROs without firmware.** `src/Ryujinx/Utilities/SetupValidator.cs`, `CanStartApplication` reads:
"We don't force homebrew developers to install a system firmware". `.nro`/`.nso` return success before the firmware
check.

**Without prod.keys:**
- **Headless mode** (`--no-gui`, `src/Ryujinx/Program.cs:167`): a missing key file only logs "Keys not found"
  (`src/Ryujinx/Headless/HeadlessRyujinx.cs:159-165`) and then loads the input.
- **GUI**: a missing key file sets `ShowKeyErrorOnLoad`. A launch path given on the command line is then **not**
  auto-loaded; a NoKeys dialog is shown instead (`MainWindow.axaml.cs:368-411`). After that dialog, opening the NRO
  from the menu should take the NRO path above. That part is not tested.

So libnx homebrew should start with **no firmware and no keys at all**, by source reading; **not run** by us.

**Launch from the command line** (by source; flags in `src/Ryujinx/Headless/Options.cs`):

```
/Applications/Ryujinx.app/Contents/MacOS/Ryujinx --no-gui --graphics-backend Vulkan /path/to/ngb-diag.nro
```

- The input is a positional argument (`Value(0, "input")`).
- `--disable-docked-mode` selects handheld.
- `--root-data-dir` keeps the emulator's data in a separate folder.
- The executable path inside the bundle is **unverified**.

**Caveats (all unverified until tried):**
- Our NROs use NXVK (Mesa NVK over `nvdrv`). Emulators are tuned for NVN titles, so Mesa's command streams may or may
  not work in their GPU emulation. ngb-diag's text console is the most likely to run; Vulkan NROs are the least.
- Emulators do not enforce Horizon limits: memory mapping counts (nfsmw-nx's 2001-0103), the 3.2 GB application cap,
  core and priority rules ([PLATFORM_LAYER.md §6-7](../architecture/PLATFORM_LAYER.md)).
- System fonts need firmware. Our NROs do not use `pl` fonts.

**Summary of (a):**
- **Legal:** run only by the founder, locally. Nothing from or about the emulator enters the repo or CI: no binaries,
  configs, firmware, keys or game data. No docs that explain how to get firmware or keys.
- **Effort:** none in the repo. About 1 hour for the founder.
- **Fidelity:**
  - It proves: NRO packaging, the libnx init order, and our service-call sequence under HLE.
  - It cannot prove: fps or frame time (the Mac CPU runs ARM code at host speed through the hypervisor, and the GPU is
    emulated), NVK or Tegra behaviour, Horizon limits, or Joy-Con and dock events.
- **CI:** none; it must never be in CI.

### (b) A host (macOS) build of the runtime
A host "shell" behind the existing `platform/` interfaces:
- **Window and swapchain:** SDL2 (zlib licence) or GLFW (zlib) creates a window and a `VkSurfaceKHR`.
- **Vulkan:** the Khronos Vulkan loader plus MoltenVK. MoltenVK is Apache-2.0
  ([KhronosGroup/MoltenVK](https://github.com/KhronosGroup/MoltenVK)) and maps Vulkan to Metal as a "portability"
  implementation, so the instance must enable `VK_KHR_portability_enumeration`, and the device enables
  `VK_KHR_portability_subset`.
- **Install, never vendor:** Homebrew `molten-vk`/`vulkan-loader` or the LunarG SDK. MoltenVK support for
  dynamic rendering and synchronization2, which the upstream renderer uses
  ([RENDERER.md §3](../architecture/RENDERER.md)), is **unverified** and has to be probed at device creation.
- **Input:** SDL GameController and keyboard map to `SwitchPadState`, then to the existing `map_pad`.
- **Audio:** an SDL audio sink pulls from `AudioRing`.
- **Applet lifecycle:** window focus, minimise and a "dock" hotkey feed `applet_state`.
- **Paths:** the root is a local folder (the `--root` argument; default `~/ngb-local/run/`).
- **Runtime:** the `sched`, `kshim` and `glue` code that already passes on this Mac, the `gfx` and `overlay`
  libraries, and the RHI seam from ADR 0003.

**Stages and effort** (estimates, one engineer-agent):

| Stage | What | Effort |
|---|---|---|
| B0 | Shell: SDL2 window, MoltenVK swapchain, present `src/gfx` synthetic scenes and the overlay; portability flags in the scene runner | 3-5 days |
| B1 | Input, audio sink, focus and dock simulation, path root, logging to a file; a host `ngb-diag`-style report | 3-4 days |
| B2 | Synthetic game (`src/glue`) driven by the shell with a frame loop and overlay; `macos-14` CI job builds it and runs the sanitizer suites headless | 1-2 days |
| B3 | Local only: the founder's own lifted build linked into the shell (the recompiler pipeline plus the upstream renderer through our RHI on MoltenVK) | 2-4 weeks after the recompiler lands; mostly shared with the Switch bring-up |

So B0-B2 take about 1.5-2.5 weeks. B3 depends on the recompiler work, not on the Mac.

**Summary of (b):**
- **Legal:** our code plus dependencies installed by the user, under Apache-2.0 and zlib. Both are
  GPL-3.0-compatible as far as we know, and none are vendored. A B3 binary contains lifted game code, so it stays
  on the founder's machine like the NRO ([BUILD_MODEL.md](../architecture/BUILD_MODEL.md), Q1).
- **Fidelity:**
  - It proves: boot order, kernel-shim and scheduler semantics with real threads, file paths, settings and overlay,
    and renderer correctness on a third driver (MoltenVK, next to lavapipe and NVK). With B3, it shows the game
    reaching menus and gameplay.
  - It cannot prove: anything Horizon-specific (services, memory caps, mapping counts, applet messages),
    NVK/Tegra bugs or performance, or Switch fps. The M-series CPU is several times faster than an A57 at
    1020 MHz (ratio **unverified**), so host fps is not evidence for the ADR 0004 gate.
- **CI:** adds one `macos-14` (arm64) job that builds the shell and runs the sanitizer suites. Runner minutes are
  free for public repositories ([GitHub docs](https://docs.github.com/en/billing/managing-billing-for-your-products/managing-billing-for-github-actions/about-billing-for-github-actions)).
  Whether a hosted macOS runner exposes a Metal device for MoltenVK is **unverified**, so lavapipe on Linux stays
  the render gate and the Mac window run stays local. CI never sees game data, so B3 is never in CI.

### (c) The existing harness, plus ngb-diag and ngb-bench as proxies

**On the Mac today:**
- `scripts/build-host.sh` and the `make -C src/<area> test` suites (verified above for sched, kshim and glue).
- The bench proxy (`bench/`), which already has an M1 campaign.
- One wrapper script, `scripts/mac-check.sh`, would run them all in sequence. Effort: about half a day.

**On the console later:** `ngb-diag.nro`, `ngb-sched.nro` and the ngb-bench NROs are the first hardware runs
(BENCH-2, S4).

**On the Mac:** those NROs can run only through (a).

**Summary of (c):**
- **Legal:** no change; synthetic data only.
- **Fidelity:**
  - It proves: logic correctness, sanitizer cleanliness on arm64 macOS, and relative code-generation effects.
  - It cannot prove: anything end-to-end; proxy numbers are relative only (ADR 0009 caveat).
- **CI:** optional; can share the macOS job from (b).

## Decision
1. **Adopt (c) now.** Add `scripts/mac-check.sh`, so the founder can run every host suite plus a bench smoke on
   the Mac with one command.
2. **Build (b) stages B0-B2** as the main pre-hardware test run. This gives a native macOS window that boots the
   runtime, renders through MoltenVK and drives the synthetic game. Then do B3 locally once the recompiler can lift
   the founder's dump.
3. **(a) is an optional local check, chosen by the founder.** Use **Ryubing** (Apple Silicon build; source
   <https://git.ryujinx.app/ryubing/ryujinx>) with `--no-gui` to start the CI-built `ngb-diag.nro`,
   `ngb-sched.nro` and ngb-bench NROs, and later the founder's own local game NRO.
   - The test needs no firmware and no keys, and none are ever obtained for it.
   - Results are recorded as "emulator, not hardware". Performance seen in an emulator is never used for any gate.
4. **The performance gate stays on hardware.** The ADR 0004 go/no-go gate is measured only on a stock-clock Switch;
   no Mac route can replace it.

## Legal
Working assumption, not legal advice, lawyer review owed.

**Emulator path:** decided under the founder's instruction, relayed by the orchestrator on 2026-12-15 and recorded in
MAC-1. The emulator is used locally by the founder for testing only. Nothing emulator-related, no firmware, keys or
game data is committed or vendored. No releases.

**Items cleared by legal-steward (non-emulator), 2026-12-15:**
1. **Licences: compatible.** The repository is GPL-3.0-or-later (`LICENSE`, README). The host shell links
   dynamically against MoltenVK (Apache-2.0), the Khronos Vulkan loader (Apache-2.0) and SDL2 or GLFW (zlib).
   Apache-2.0 is compatible with GPL-3.0 (one way, into GPL-3.0 works) and zlib is GPL-compatible, per the FSF
   licence list (<https://www.gnu.org/licenses/license-list.html>). The libraries are installed by the user (Homebrew
   or the LunarG SDK), never vendored, and no host binary is distributed, so no NOTICE file is needed now. They are
   recorded as planned dependencies in [ATTRIBUTION.md](../ATTRIBUTION.md). If a host binary or bundle is ever
   distributed (not planned; a release needs the founder), Apache-2.0 §4 applies: ship the licence texts and
   MoltenVK's and the loader's NOTICE content with it.
2. **B3 stays local.** A B3 host binary from the founder's dump is a local-only derivative, as the NRO is (Q1,
   RECOMP-8). It is built only on the founder's machine, never in CI, and never uploaded, attached to issues or
   released.
3. **Docs: names and source links only.** Repository docs may name the emulator and link its source. They contain no
   firmware or key guidance, and no instructions for obtaining, dumping or decrypting anything (Q11 style). This ADR
   was checked against that rule: it states only that our homebrew test needs neither.

## Consequences
**Good:**
- The founder gets a native Mac run that exercises the real runtime code within about two weeks, and every
  stage except B3 is testable in CI.
- MoltenVK adds a third Vulkan driver to the correctness net.

**Bad:**
- Fidelity gaps: neither (a) nor (b) says anything about Switch fps, Horizon limits or NVK. A "boots on the Mac"
  result can still fail on hardware, so the first console runs (BENCH-2, S4, ngb-diag) stay mandatory.
- Maintenance: a second platform backend to keep working, and a macOS CI job.

**Follow-ups:**
- `switch-platform-engineer`: B0-B2 and the host shell, under `src/host/` (proposed).
- `build-ci-engineer`: `scripts/mac-check.sh` and the `macos-14` job.
- `gpu-renderer-engineer`: portability flags and a MoltenVK feature probe in the scene runner.
- `legal-steward`: the three items above (cleared 2026-12-15); recheck if a host binary is ever distributed.
- Open question MAC-1 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md#pre-hardware-testing-adr-0019).
