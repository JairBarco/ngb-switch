# Emulator runs on the Mac (ADR 0019 option a)

Every result on this page is **emulator-verified, console unconfirmed**. An emulator implements Horizon at a high level
(HLE) and runs ARM code on the Mac's own CPU, so it can show that our NROs start, which system calls succeed and what
our code computes. It cannot show Switch timing, Tegra or NVK behaviour, or Horizon's limits. Timings below are
relative comparisons inside one emulator run. They are not Switch numbers, there are no fps claims, and no gate is
decided by them (ADR 0019 decision 3 and 4, [ADR 0004](../adr/0004-performance-strategy.md)).

## 1. Setup

| Item | Value |
|---|---|
| Emulator | Ryubing **1.4.0** (`Ryujinx 1.4.0+a2b8127`), macOS universal build. The asset was found through the project's update endpoint `update.ryujinx.app/latest/query?os=mac&arch=arm64&rc=stable`, which points to its own release page at `git.ryujinx.app/projects/Ryubing/releases/tag/1.4.0`. Archive SHA-256 `93d324e8…6e94`. Source: <https://git.ryujinx.app/ryubing/ryujinx> |
| Host | Apple M1, 16 GB, macOS 27.0.1. CPU backend: Apple Hypervisor (default). GPU: MoltenVK 1.4.2 (Vulkan 1.2 instance) |
| Location | Outside the repository, at `~/ngb-local/emu/` (app, `data/` as `--root-data-dir`, `logs/`). Nothing from the emulator is committed |
| Keys / firmware | **None** were obtained, generated or used. The emulator only logs `Keys not found` and `Loading as Homebrew`, then runs the NRO. With no firmware, libnx reads HOS version 3.0.0 |
| Runner | [`scripts/emu-run.sh`](../../scripts/emu-run.sh). The emulator path comes from `NGB_EMU`. The script runs `--no-gui --graphics-backend Vulkan` with a timeout, and logs go to `~/ngb-local/emu/logs/` |
| NROs | CI artefacts only. `ngb-diag`, `ngb-sched` and `ngb-switch` come from `build` run 49629472032 (`main` at `033b855`). The `ngb-diag` with the new probes comes from `build` run 49631312960 (PR #39, `e4ec712`), and the ngb-bench NROs from `bench` run 49631313095 (PR #39) |

The ngb NROs need one emulator option: `--ignore-missing-services`. Without firmware, libnx's version check sends
`ngb-diag` down the pre-8.0.0 `pcv` path to read clocks (`probe_clocks`). Ryubing does not implement `IPcvService`
command 3, so it throws `ServiceNotImplementedException` and the emulator quits. With the option, that call returns 0
Hz. Clock readings from an emulator mean nothing anyway.

## 2. Results

| Question | Run | Result (emulator-verified, console unconfirmed) |
|---|---|---|
| Boot | `ngb-diag` (main and PR builds), `ngb-sched` | **Boots.** libnx init, applet (application mode), HID with Pro Controller as player 1, console output, SD writes of `diag.json`, `logs/diag.log` and the `ngb-sched` CSVs all work. 3 cores (mask 0x7), priorities 28..59, main thread at 44 |
| **PC-6** executable memory | `ngb-diag` `probe_jit` | **Available.** All five JIT syscalls (0x4B, 0x4C, 0x73, 0x77, 0x78) are hinted. `jitCreate` picks `code_memory`, RW and RX views are separate, and the generated `mov x0,#0x2a; ret` runs and returns 0x2a. Console caveat: the emulator hints every syscall. On a console, the loader decides. libnx `jit.c` notes that on 5.0.0+ a same-process code memory mapping needs a kernel patch, so the console answer can differ |
| **BENCH-1** 4 GB guest window | `ngb-diag` `probe_guest_window` (new) | **Yes.** A free 4 GB range was found and reserved in the code-memory (ASLR) region. The emulator reports these regions: ASLR 64 GB, heap 6 GB, alias 6 GB, stack 2 GB. `svcQueryMemory` shows the whole range unmapped. The probe maps 64 MB at its base, as a code memory object with an RW owner view (`svcCreateCodeMemory` and `svcControlCodeMemory(MapOwner)` both return 0). The other 4 GB − 64 MB stays unmapped. The first and last words read back correctly, and the B2 form `ldr w, [xbase, wN, uxtw]` returns the expected value. Console caveat: the backing uses the same code-memory syscalls as PC-6, so it is subject to the same loader and kernel limit. Unverified: `svcMapMemory` (no code memory needed) can only map into the 2 GB stack region, which is too small for a 4 GB window |
| **MEM-1** fault entry, resume and cost | `ngb-diag` `probe_mmio_fault` (new) | **Not answerable in this emulator.** The deliberate load at window+0xFD000010 reached the right address (`Invalid memory access at virtual address 0x658587010`, which is base + 0xFD000010). The emulator's Hypervisor backend never passes the guest data abort to the guest: `HvExecutionContext.DataAbort` throws `InvalidMemoryRegionException`, and the whole emulator aborts (exit 134). `__libnx_exception_handler` is never entered. diag.json stops at the documented checkpoint. Neither resume nor cost can be measured, so MEM-1 stays console-only. One run with `--use-hypervisor false` (JIT backend) stalled before the GPU came up; see §3 |
| Fault-entry probe | the same | The Switch-side probe now exists and is ready for the console. It uses the ADR 0018 core (`handle_mmio_fault`, `MmioBus`, `FaultLog`) through `__libnx_exception_handler`, a 16 KB `__nx_exception_stack`, and an own resume trampoline. **Design finding:** libnx ends the process with `svcBreak` if the handler returns, so resuming means restoring the context ourselves and branching to the new pc. That needs one scratch register: the trampoline clobbers **x16/x17** (IP0/IP1). Lifted code must treat x16/x17 as clobbered at any guest memory access that may fault (follow-up for the recompiler, ADR 0018) |
| Scheduler replay | `ngb-sched` | All five scenario trace hashes (`inversion`, `inversion_cs`, `mixed`, `frame_loop`, `prodcons`) **match the host golden hashes**. The fiber scheduler behaves the same under libnx as on the host |
| Perf gate G0 | ngb-bench NROs (`autostart=1`) | **Blocked, no numbers.** See §3. G0 stays open and stays a hardware gate |

### Relative timings from `ngb-sched` (emulator, one run)

Compared with the native M1 + clang host bench (BENCH_RESULTS §10), on the same machine. These figures are a sanity
check of the emulator, not Switch estimates.

| Measure | Emulator (ns) | Native M1 (ns) | Reading |
|---|---|---|---|
| B1 fiber round trip, asm | 19.7 | 30.9 | Same order: the guest code runs natively under the hypervisor |
| B2 event ping-pong per switch | 51.1 | 60.2 | Same order |
| B3 yield per switch | 25.9 | 23.5 | Same order |
| B4 checkpoint, host clock, poll 1 (per iteration) | 1361 | 14.1 overhead | **About 100x.** Reading the system tick costs about 1.35 µs in the emulator, so tick-heavy code looks far slower there than it is. Poll 64: 37 ns; poll ≥ 256: about 13 ns, the same as without the clock |

The ratios that ADR 0014 relies on hold here too (fibers in tens of ns; poll 64 amortises the clock). Any emulator
timing that reads the clock often is distorted by this tick cost.

## 3. Blocked

- **M1 emulator proof, second attempt (17:25 local, 2026-12-15, `origin/main` at `a55ecb4`).** Fresh NROs were built
  locally with `scripts/switch-build-local.sh`: `ngb-switch` (hello NRO with the presenter, #45), `ngb-diag` and
  `ngb-sched` on the pinned devkitA64 image, and `ngb-vkprobe` on the NXVK image
  `ngb-switch-toolchain:nxvk-c3abea1e-bb0b2996b15b` (#49). All four builds succeeded and the outputs stay in
  `~/ngb-local/build/`. Two emulator runs were tried: `ngb-switch` (60 s), then `ngb-diag --autoexit --no-fault-probe`
  (45 s) after waking the display with `caffeinate -u`. Both stalled the same way as below: 0 % CPU after
  `Hid SetupNpad`, no GPU initialisation, and no START, DISPLAY_OK or BOOT_OK line. At that time the system reported
  `Display Asleep: Yes`, `UserIsActive 0` and `CGSSessionScreenIsLocked true`, even though the display-sleep assertions
  held (caffeinate, Amphetamine). The attempt stopped after 2 tries (orchestrator rule). `ngb-vkprobe`, `ngb-sched` and
  ngb-bench were therefore not run. **Needed:** a user who is logged in at the Mac with the screen unlocked and the
  display on while the runs execute. The commands are below.
- **ngb-bench (G0) and later runs.** From 13:49 local time on 2026-12-15, every emulator start stalls at 0 % CPU
  right after `Hid SetupNpad` and before the GPU and window come up. This included the `ngb-diag` build that had run
  fine minutes earlier, a fresh data directory and a woken display. The macOS session was locked. The cause is not
  confirmed (unverified: a window or Metal swapchain cannot be created in a locked session). By the stop-loss rule no
  further workaround was tried. `scripts/emu-run.sh` now warns when a run never initialised the GPU. To resume, unlock
  the Mac and run:

  ```
  export NGB_EMU=~/ngb-local/emu/app-1.4.0/Ryujinx.app
  printf 'autostart=1\nreps=8\nwarmup=2\n' > ~/ngb-local/emu/data/sdcard/switch/ngb-bench/config.txt
  for fs in nxref recipe_v1 recipe_v1 nxref; do scripts/emu-run.sh -t 900 <dir>/ngb-bench-$fs.nro --ignore-missing-services; done
  scripts/emu-run.sh -t 120 --autoexit --no-fault-probe <dir>/ngb-diag.nro --ignore-missing-services
  scripts/emu-run.sh -t 60 <dir>/ngb-switch.nro --ignore-missing-services     # hello NRO: START .. EXIT_OK
  scripts/emu-run.sh -t 60 <dir>/ngb-vkprobe.nro --ignore-missing-services    # built on the NXVK image
  ```

  The emulator marks every bench row `clock_ok = 0` (pcv returns 0 Hz). The analysis therefore needs a copy with that
  column forced, made outside the repo. Report the result as an emulator ratio only.
- **MEM-1**: console-only (see §2).

## 4. ROADMAP M1 exit criteria

| M1 criterion ([ROADMAP](../ROADMAP.md#m1-toolchain--hello-world-nro)) | Status |
|---|---|
| Toolchain image from a digest-pinned `devkitpro/devkita64` | host/CI (`build.yml` pins the digest; local build in PR #42) |
| NXVK built at a pinned commit | host/CI (owner: build-ci-engineer, not part of this PR) |
| Image builds the hello NRO with `-Wall -Wextra -Werror` | host/CI |
| NRO boots | **emulator-verified, console unconfirmed** (`ngb-diag`, `ngb-sched`, §2) |
| Opens a Vulkan device on NXVK (`VK_DEVICE_OK`) | console-only for NXVK. Emulator check pending: the presenter NRO (`feat/switch-presenter`) logs it, and `ngb-diag` has no Vulkan path |
| Clears the screen (`CLEAR_OK`) | pending, as above. In the emulator, `ngb-diag`'s console framebuffer presents (`SurfaceFlinger` layer created) |
| Reads a button (`BUTTON_READ`) | **emulator-verified, console unconfirmed** for the HID path: the HID session, style set and npad configuration came up under `ngb-diag`. The explicit `BUTTON_READ` log line was added in this PR, and its emulator run is pending (§3) |
| Exits cleanly to hbmenu (`EXIT_OK`) | `--autoexit` path added in this PR, emulator run pending (§3). Return to hbmenu is console-only |
| Vulkan capability probe (dynamic rendering, sync2, push descriptors, anisotropy) | console-only (NXVK). The emulator would report MoltenVK's features, not NXVK's |
| `tools/fetch-upstream.sh` + `third_party/upstream.lock` | host/CI |
| Patch lint and no-lifted-code lint | host/CI |
