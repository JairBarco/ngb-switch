# ADR 0031: Frame pacing, the 30 fps lock and input latency

- Status: Accepted (2026-12-16, standing policy)
- Date: 2026-12-16
- Deciders: founder (standing policy, AGENTS.md); proposed by switch-platform-engineer with perf-engineer scope
- Implements: [ADR 0030](0030-performance-strategy-v2.md) queue item 9 (frame pacer); closes the "not honoured yet" note
  on `fps_mode` and on the work time in [ADR 0029](0029-controls-layouts-and-quality-presets.md)

## Context

Before this ADR the game NRO presented once per main-loop pass on FIFO with swap interval 1, whatever `fps_mode` said;
the guest's 60 Hz vblank (the device timer of #46) ran on the scheduler's simulated clock, so a guest faster than the
console would have run faster than real time; the pad was read once per presented frame; and the frame-time readout got
frame times but no work time, so the Enhanced gate could never open on a console. Horizon offers FIFO and IMMEDIATE only,
three NXVK swapchain images (RENDERER.md section 12, TIMING_AND_THREADS.md section 7).

Facts used, with sources:
- NXVK's `vkCreateSwapchainKHR` calls `nwindowSetSwapInterval` itself, with 1 for FIFO and 0 for IMMEDIATE
  (`wsi_switch_surface_create_swapchain` in the pinned image's `libnvk.a`, read with `objdump -d -r`; nxvk c3abea1e).
  An interval set before a swapchain recreation (dock/undock, OUT_OF_DATE) is lost.
- libnx: `nwindowSetSwapInterval(NWindow*, u32)` sets the number of vblanks each queued image is held for
  (`switch/display/native_window.h`); `viGetDisplayVsyncEvent` (`switch/services/vi.h`); `svcGetInfo` with
  `InfoType_ThreadTickCount` (13.0.0+, `switch/kernel/svc.h`).
- The game's own 2-tick mode is a game variable (TIMING_AND_THREADS.md section 1, "Frame clock"); forcing it needs a hook at
  a game-specific location that only the founder's copy can confirm, and the runtime that would own it is the recompiler
  side (ADR 0030 item ownership).

## Options for the 30 fps lock

1. **Run the game's own 30 mode** (2 logic ticks per frame, the game draws once per 2 ticks). Saves CPU. Needs the
   game-side hook (not located; needs the dump) and changes which frames the game renders. Not available in this build.
2. **Slow the guest's vblank to 30 Hz.** Rejected: the game's logic is timed in 1/60 s vblanks; it would run at half speed.
3. **Present at 30, guest at 60 (chosen):** hold each presented frame for two display vblanks with FIFO swap interval 2;
   the guest's vblank stays 60 Hz; each present shows the newest guest frame. Saves GPU present work and display
   bandwidth only, no CPU (RENDERER.md section 12, mode (a)). Deterministic cadence: the display does the holding.

## Decision

1. **30 lock = option 3.** `fps_mode = "30_present"` and `"30_2tick"` both give swap interval 2 with the guest at 60;
   `"30_2tick"` is logged as `30-lock (2-tick unavailable)` until a build can force the game's mode (PACE-Q1). ADR 0030's
   pacing bullet ("the game's own 2-tick mode ... never a present cap") stays the target for the CPU-saving mode; this
   ADR is the 30 lock available now. Guest time is never slowed or scaled.
2. **FIFO swap interval on every presenter.** `Backend::set_swap_interval` (presenter.hpp): NXVK applies it to the default
   NWindow after every swapchain creation (NXVK resets it), the framebuffer presenter applies the same call to its
   NWindow (also after an R-06 fallback). A backend that cannot set it gets a software hold (`PresentPacer`: never earlier
   than the previous present plus N vblanks minus 1.5 ms). IMMEDIATE plus our own pacer is not adopted: it needs the S15
   console histogram (PACE-Q2). `vsync = false` is not honoured (FIFO always).
3. **The guest's vblank is real time.** `glue::VblankHooks::realtime` (set by the game NRO only; the host harness and every
   replay test keep the pure simulated clock): before each vblank is raised, the guest thread waits until the wall clock
   reaches that vblank's guest time (`glue::RealtimeAnchor`). A guest that falls more than two vblanks behind (load,
   pause) is re-anchored: it runs late from there, never in a burst of catch-up vblanks (TIMING_AND_THREADS.md 7.2).
4. **Input is sampled at the guest's vblank.** `glue::VblankHooks::before` runs right before the vblank is raised;
   `platform::InputPump` reads the pad there and publishes it through the overlay's verdict (menu block, chord strip,
   swallowed buttons). The presenter reads the pad itself only when the newest sample is older than 20 ms (guest parked
   by the menu, not started). The guest side never blocks (try-lock).
5. **Queue depth: vsync lock.** With the display's vsync event the presenter starts each frame right after a vsync, on
   every Nth one (`PresentPacer::on_vsync`), so at most one frame waits in the FIFO queue. Without the event it blocks on
   the swapchain acquire as before: two frames queued (the "never over 2" bound). Frames in flight stay at 2 (VkBackend).
6. **CPU and GPU work per frame** for the frame-time readout (`WorkMeter`, `OverlayController::push_frame_split`): CPU =
   the largest per-thread CPU-time delta among the guest, render and presenter threads (kernel thread tick counts); GPU =
   the GPU's PMU load over the frame (`/dev/nvhost-ctrl-gpu`), which includes other GPU users and so can only overstate
   our time. Work = the busier of the two, only when both are measured; the Enhanced gate (ADR 0029) is unchanged and can
   now open on a console. The readout shows "CPU x GPU y ms".

## Host measurements (labelled host; console numbers come from CONSOLE_TEST_CHECKLIST section 12)

Method and table: [docs/perf/FRAME_PACING.md](../perf/FRAME_PACING.md). In short (host pacing harness, synthetic 6 ms guest +
5 ms render + 1 ms compose, FIFO model with 3 images, loaded M1): input-to-present falls from 5.35 to 3.16 display frames
(mean) at 60 and from 9.05 to 4.88 at the 30 lock; present-interval standard deviation 3.68 ms at 60 and 3.32 ms at the 30
lock, set by the host's timer wake-ups, not by the pacer (with FIFO the display still shows whole-vblank multiples).

## Consequences

- Good: the fps setting is honoured on the console; a 30 lock cannot judder (the display holds each frame); the guest
  cannot run fast; one display frame less latency with the vsync lock, plus up to one guest frame from late sampling.
- Good: the Enhanced gate can open on the console once both counters read (checklist 12).
- Bad: the 30 lock saves no CPU (the game still runs and draws at 60); the CPU-saving 2-tick mode stays open (PACE-Q1).
- Bad: three console unknowns, each with a fallback that keeps the old behaviour: the vsync event for an application,
  the thread tick SVC on another thread's handle, the GPU load ioctl (checklist 12 reads the milestones that say which).
- Open: PACE-Q1 (2-tick force), PACE-Q2 (IMMEDIATE + own pacer vs FIFO), PACE-Q3 (phase-align the guest vblank to the
  display vsync to remove the beat between the two 60 Hz clocks).
