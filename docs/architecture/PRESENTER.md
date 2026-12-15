# Presenter

Implementation: `src/present/` (portable C++17), `src/switch/present/` (libnx backend), hello NRO `src/switch/main.cpp`.
Tests: `tests/present/` (`make -C src/present test`). Decision record: [ADR 0024](../adr/0024-switch-presenter-backend.md).
Status: host-tested with goldens; the NRO builds in the pinned image (CI-equivalent local build). Emulator run attempted but
blocked by the emulator itself (section 6); **console unconfirmed**.

## 1. Pieces

| File | Role |
|---|---|
| `src/present/presenter.*` | `Presenter` (extent per mode, frame composition, swapchain recreation, stats), `Backend` interface, host `NullBackend` |
| `src/present/hello_scene.*` | the hello screen as a draw list, milestone names and line format |
| `src/present/vk_caps.*` | Vulkan capability probe, evaluation half (no Vulkan headers; ADR 0024) |
| `src/switch/present/fb_backend.*` | libnx framebuffer on the default `NWindow`, 2 x RGBA8888, linear shadow buffer |
| `src/switch/main.cpp` | hello NRO: presenter, pad, overlay menu, dock changes, exit |

## 2. Interface
`Backend`: `open(extent)`, `resize(extent)`, `submit(rgba frame)`, `close()`. `Presenter`:
- `open(mode)`: extent from the mode, 1280x720 handheld, 1920x1080 docked (ADR 0002 §4 "Output resolution").
- `begin_frame(clear)` returns the frame image cleared (alpha forced opaque); `end_frame()` submits it. `present(draw list, clear)`
  is both plus the software rasteriser from `src/overlay`, so the console shows the same pixels as the overlay goldens (a test
  checks all 15 overlay scenes through the presenter against `tests/overlay/golden`).
- `set_mode(mode)` between frames recreates the swapchain when the extent changes; inside a frame it waits for `end_frame()`.
  A repeated mode event is a no-op. A failed recreation puts the presenter in `Failed`; later frames return false.
- A failed submit drops that frame and counts it; it does not close the swapchain.

## 3. Framebuffer backend (Switch)
`framebufferCreate(&fb, nwindowGetDefault(), w, h, PIXEL_FORMAT_RGBA_8888, 2)` then `framebufferMakeLinear`. `submit` copies
rows into the linear buffer from `framebufferBegin` (which blocks until a buffer is free: that is the vsync pacing) and calls
`framebufferEnd`, which converts to block-linear and queues. `resize` closes and creates again on the same window. Unverified on
hardware: whether a stale frame shows during recreation, and the per-frame CPU cost (two full-frame copies at 1080p).

## 4. Hello NRO flow
1. nxlink stdio if launched through nxlink; open `sdmc:/switch/ngb-switch/logs/hello.log`.
2. `VK_DEVICE_SKIPPED` (no NXVK in the toolchain), open the presenter at the current operation mode: `DISPLAY_OK`.
3. Each frame: follow `appletGetOperationMode()` (`MODE_CHANGE` on dock or undock), read the pad (`BUTTON_READ` once, with the
   bits read), run the `OverlayController` (Minus+R opens the settings menu), draw hello screen plus overlay, present
   (`CLEAR_OK` after the first frame).
4. + (with the menu closed) or 30 s without input: `EXIT_REQUESTED`, close the presenter, `EXIT_OK` with frame and recreation
   counts, return from `main` to hbmenu.

## 5. Milestones
Lines `NGB_HELLO <NAME> <detail>` on stdout (nxlink), `svcOutputDebugString` and the SD log:
`START`, `VK_DEVICE_SKIPPED` (later `VK_DEVICE_OK`), `DISPLAY_OK`, `CLEAR_OK`, `BUTTON_READ`, `MODE_CHANGE`, `EXIT_REQUESTED`,
`EXIT_OK`, or `FAIL` with the failing step.

## 6. Results
- Host: `make -C src/present test`, golden images `tests/present/golden/hello-{handheld,docked,overlay-open}.png` and the
  lifecycle log `tests/present/golden/lifecycle.txt` (open, submit, resize to 1080p, resize back, close).
- Emulator (2026-12-15, Ryubing 1.4.0 via `scripts/emu-run.sh` from PR #39, local only): **not verified**. Two runs of
  `ngb-switch.nro` and one control run of the already-verified `ngb-diag.nro` all stalled before the emulator created its GPU
  window (the script's "never initialised its GPU" warning), so no `NGB_HELLO` line was produced. The stall is in the emulator
  start-up, not in our NRO; rerun when the Mac session is unlocked and the display awake.
- Console: run `ngb-switch.nro` from hbmenu in application mode, dock and undock once, press +, attach `hello.log` and photos to
  a PR.

## 7. Next
`VkBackend` on NXVK once the toolchain image builds it (ADR 0024 follow-up), the probe's query half, a font atlas and quads
for the overlay on the GPU path, and wiring `gfx::FramePacer` into the present call (GFX_IMPLEMENTATION_PLAN step 6).
