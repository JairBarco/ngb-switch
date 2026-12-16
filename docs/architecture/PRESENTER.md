# Presenter

Implementation: `src/present/` (portable C++17), `src/switch/present/` (libnx backend), hello NRO `src/switch/main.cpp`.
Tests: `tests/present/` (`make -C src/present test`). Decision record: [ADR 0024](../adr/0024-switch-presenter-backend.md).
Status: host-tested with goldens; the NRO builds in the pinned image and, with the Vulkan backend (`NGB_VULKAN=1`), in the
NXVK image (CI-equivalent local builds, CI compile and link). Emulator run attempted but blocked by the emulator itself
(section 6); **console unconfirmed** for both backends.

## 1. Pieces

| File | Role |
|---|---|
| `src/present/presenter.*` | `Presenter` (extent per mode, frame composition, swapchain recreation, stats), `Backend` interface, host `NullBackend` |
| `src/present/hello_scene.*` | the hello screen as a draw list, milestone names and line format |
| `src/present/vk_caps.*` | Vulkan capability probe, evaluation half (no Vulkan headers; ADR 0024) |
| `src/present/vk_wsi.*` | swapchain policy for the Vulkan backend: surface format, extent, image count, acquire/present results (no Vulkan headers, host-tested) |
| `src/switch/present/fb_backend.*` | libnx framebuffer on the default `NWindow`, 2 x RGBA8888, linear shadow buffer |
| `src/switch/present_vk/vk_backend.*` | Vulkan on NXVK: device, `VK_NN_vi_surface` swapchain on the default `NWindow`, GPU clear, frame upload (`NGB_VULKAN=1` only) |
| `src/switch/main.cpp` | hello NRO: presenter, pad, overlay menu, dock changes, exit |

## 2. Interface
`Backend`: `open(extent)`, `resize(extent)`, `submit(rgba frame)`, `clear_present(colour)` (optional GPU clear; default
returns false), `close()`. `Presenter`:
- `open(mode)`: extent from the mode, 1280x720 handheld, 1920x1080 docked (ADR 0002 §4 "Output resolution").
- `begin_frame(clear)` returns the frame image cleared (alpha forced opaque); `end_frame()` submits it. `present(draw list, clear)`
  is both plus the software rasteriser from `src/overlay`, so the console shows the same pixels as the overlay goldens (a test
  checks all 15 overlay scenes through the presenter against `tests/overlay/golden`).
- `set_mode(mode)` between frames recreates the swapchain when the extent changes; inside a frame it waits for `end_frame()`.
  A repeated mode event is a no-op. A failed recreation puts the presenter in `Failed`; later frames return false.
- A failed submit drops that frame and counts it; it does not close the swapchain.
- `clear(colour)` presents a frame that is only the clear colour: the backend's GPU clear when it has one (counted in
  `stats().gpu_clears`), else a composed cleared frame through `submit`.

## 3. Framebuffer backend (Switch)
`framebufferCreate(&fb, nwindowGetDefault(), w, h, PIXEL_FORMAT_RGBA_8888, 2)` then `framebufferMakeLinear`. `submit` copies
rows into the linear buffer from `framebufferBegin` (which blocks until a buffer is free: that is the vsync pacing) and calls
`framebufferEnd`, which converts to block-linear and queues. `resize` closes and creates again on the same window. Unverified on
hardware: whether a stale frame shows during recreation, and the per-frame CPU cost (two full-frame copies at 1080p).

## 3b. Vulkan backend on NXVK (Switch, `make APP=ngb-switch NGB_VULKAN=1`)
Built only in the NXVK toolchain image (`docker/`). `open`: `vk_icdGetInstanceProcAddr` (no loader) creates the instance
with `VK_KHR_surface` and `VK_NN_vi_surface` (after setting `NVK_I_WANT_A_BROKEN_VULKAN_DRIVER=1`, which NXVK requires),
takes the one physical device and fills `VkDeviceInfo` for the capability probe, sets the default `NWindow` to the
presenter's extent, creates the surface (`vkCreateViSurfaceNN`), a device with `VK_KHR_swapchain` on a graphics queue that
can present, a command pool, two frame slots (command buffer, fence, acquire semaphore, staging buffer) and the swapchain:
R8G8B8A8_UNORM (our bytes are already display-encoded), FIFO, 3 images, `TRANSFER_DST` usage.
Per frame: wait the slot's fence (1 s limit), acquire (1 s), transition UNDEFINED to TRANSFER_DST, then either
`vkCmdClearColorImage` (`clear_present`) or `vkCmdCopyBufferToImage` from the staging copy of the frame (`submit`),
transition to PRESENT_SRC, submit, present. `OUT_OF_DATE` on acquire recreates and retries once; `SUBOPTIMAL` or
`OUT_OF_DATE` on present recreates before the next frame; a timeout drops the frame. `resize` waits for idle and recreates
with `oldSwapchain` (NXVK releases the window's buffers and sets its new size). `close` waits for idle and destroys
everything in reverse order; destroying the swapchain releases the `NWindow` buffers, so the framebuffer fallback can use
the same window. Sources: Vulkan specification WSI chapter and NXVK `c3abea1e` (`switch/README.md`,
`src/vulkan/wsi/wsi_switch.c`), read only. Unverified on hardware: everything at run time, including whether 1080p
recreation shows a stale frame and the upload cost (one 8 MB copy per docked frame).

## 4. Hello NRO flow
1. nxlink stdio if launched through nxlink; open `sdmc:/switch/ngb-switch/logs/hello.log`.
2. Vulkan build: open the Vulkan presenter at the current operation mode, `VK_DEVICE_OK` (device name, API, queue
   family, swapchain size, image count) and `VK_CAPS` (probe summary), or `VK_DEVICE_FAIL step=... vkresult=...` and the
   framebuffer presenter instead. Plain build: `VK_DEVICE_SKIPPED reason=built-without-nxvk` and the framebuffer.
   `DISPLAY_OK backend=<nxvk|nwindow-fb>`, then one clear-only frame: `CLEAR_OK ... path=gpu-clear` on Vulkan,
   `path=cpu-compose` on the framebuffer.
3. Each frame: follow `appletGetOperationMode()` (`MODE_CHANGE` on dock or undock), read the pad (`BUTTON_READ` once, with the
   bits read), run the `OverlayController` (Minus+R opens the settings menu), draw hello screen plus overlay, present
   through the active backend.
4. + (with the menu closed) or 30 s without input: `EXIT_REQUESTED`, close the presenter, `EXIT_OK` with frame and recreation
   counts, return from `main` to hbmenu.

## 5. Milestones
Lines `NGB_HELLO <NAME> <detail>` on stdout (nxlink), `svcOutputDebugString` and the SD log:
`START`, `VK_DEVICE_OK` + `VK_CAPS` (Vulkan build), `VK_DEVICE_FAIL` (Vulkan build, fallback) or `VK_DEVICE_SKIPPED` (plain
build), `DISPLAY_OK`, `CLEAR_OK`, `BUTTON_READ`, `MODE_CHANGE`, `EXIT_REQUESTED`, `EXIT_OK`, or `FAIL` with the failing step. M6 adds `SETTINGS_LOADED` (path, ok,
warnings, whether a corrupt file was kept as `.bad`), `SETTINGS_APPLIED` (mode and resolved sizes, after an edit or a dock change),
`SETTINGS_SAVED`, `OVERLAY_OPEN`/`OVERLAY_CLOSE` and, in the game NRO only, `GAME_PAUSE` and `BOOT_DONE`. The game NRO writes the
same lines to `<root>/boot-ui.log` and uses `src/switch/present/display_stack.*` (the backend choice above) like the hello NRO.
Both Vulkan and framebuffer backends take the finished RGBA frame through `Backend::submit`, so the overlay is composited over the
game frame on the CPU (`Presenter::present_over`) before either backend sees it; a GPU-side composite is follow-up F3.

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
A console run of the Vulkan hello NRO (founder, application mode), a font atlas and quads for the overlay on the GPU path
(removes the CPU composition and the per-frame upload), the IMMEDIATE present mode as a frame-pacing option, and wiring `gfx::FramePacer` into the present call (GFX_IMPLEMENTATION_PLAN step 6).
