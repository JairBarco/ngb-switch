# ADR 0024: Switch presenter: a backend seam, libnx framebuffer first, Vulkan on NXVK when it is in the toolchain

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by gpu-renderer-engineer
- Related: [ADR 0003](0003-renderer-backend-switch.md) (Vulkan on NVK, RHI seam), [ADR 0016](0016-overlay-menu.md) (overlay draw
  list), [ADR 0006](0006-toolchain-build-ci.md) (pinned devkitA64 image), [PRESENTER.md](../architecture/PRESENTER.md)

## Context
Nothing presented on the Switch: the overlay menu exists as a draw list with goldens (ADR 0016), and ROADMAP M6 said "Switch
presenter backend not built". ROADMAP M1 asks for an NRO that opens a Vulkan device on NXVK, clears the screen, reads a button
and exits, plus a Vulkan capability probe.

What the pinned toolchain contains (checked 2026-12-15 inside `devkitpro/devkita64@sha256:1fc388c3…c00282`, the image CI and
`scripts/switch-build-local.sh` use):
- no Vulkan headers or loader (`find /opt/devkitpro -iname '*vulkan*'` lists only SDL2, libplacebo and libavutil wrappers);
- `switch-mesa 20.1.0-5` (OpenGL, not NVK), `deko3d 0.5.0-1`, `libnx 4.12.0-1`.

So NXVK is **not** in the pinned toolchain. Building it (Mesa NVK at `c3abea1e`, ADR3-R2 "build from source in CI") is a
separate toolchain task of its own size (a Dockerfile under `docker/`, see `docker/README.md`).

## Options considered
1. **Wait for NXVK, write only a Vulkan presenter.** Nothing shows on the console until the toolchain task lands; M6 stays blocked.
2. **deko3d presenter now.** In the image, fast. But ADR 0003 limits deko3d to a measured spike in the synthetic harness, and a
   second GPU API in the presenter is code we would delete if the spike does not pass its gates.
3. **A presenter interface with a libnx framebuffer backend first** (`framebufferCreate` on the default `NWindow`, two RGBA8888
   buffers, linear shadow buffer). The frame is composed by our software rasteriser (the same code as the overlay goldens), so
   the console shows exactly the reviewed pixels. A Vulkan backend on NXVK replaces it behind the same interface later.

## Decision
Option 3. `src/present` holds the portable `Presenter` (owns the output extent: 1280x720 handheld, 1920x1080 docked; composes
a frame; recreates the swapchain on a mode change, deferred to the end of a frame in flight), the `Backend` interface and a host
`NullBackend` with goldens. `src/switch/present/fb_backend.*` is the libnx framebuffer backend. The hello NRO (`ngb-switch`) uses
it and logs `VK_DEVICE_SKIPPED reason=nxvk-not-in-pinned-toolchain` instead of `VK_DEVICE_OK`. The capability probe's evaluation
half (`src/present/vk_caps.*`) is written and host-tested now without Vulkan headers; its query half is written with the NXVK
backend.

## Consequences
- Good: something presents on Switch now (emulator-verified, console unconfirmed); the overlay menu runs on top of a frame; the
  mode-change path and clean exit are exercised; the seam is the one ADR 0003 asks for, so NXVK (or a deko3d backend if its gates
  pass) only adds a backend.
- Bad: CPU composition. Clearing and copying 1920x1080x4 bytes per frame, plus the linear-to-block-linear copy in
  `framebufferEnd`, costs CPU time the game will need. Fine for the hello NRO and menus; **not** the path for the game renderer.
  Cost is unmeasured.
- M1's "opens a Vulkan device on NXVK" criterion stays open until NXVK is built in the toolchain image. Follow-up: a
  `docker/` image that builds NXVK at `c3abea1e` from source (ADR3-R2), then `VkBackend` with an `NWindow` WSI swapchain, the
  probe's query half and `VK_DEVICE_OK`.
- Open question PRES-1 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md) (decided by standing policy).
