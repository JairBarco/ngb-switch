# docker/

`Dockerfile` builds the **ngb-switch toolchain image**. It starts from the digest-pinned official
`devkitpro/devkita64:20260219@sha256:1fc388c3…c00282` image (ADR 0006) and adds NXVK, Mesa's NVK Vulkan driver ported
to Horizon. NXVK is built at the pinned commit `c3abea1e` (ROADMAP M1, ADR 0024) and installed into
`/opt/devkitpro/portlibs/switch`. The plain image stays the default everywhere (`build.yml`, `scripts/switch-build-local.sh`,
the `switch-build` stage) until this image becomes the CI default. Use it by overriding the image.

- NXVK sources are fetched during the build and checked against the pinned commit and tree hash. They are never
  vendored (licences: docs/ATTRIBUTION.md). `requirements-nxvk.txt` pins the Python build tools by hash. rustup-init
  is pinned by version and SHA-256, and the Rust nightly by date. Debian packages still resolve from the archive, so
  the image is pinned but not byte-reproducible.
- The image is built in two stages. The final image is the base image plus what NXVK installs:
  - `libnvk.a`, `libnvk_support.a` and `libnxvk_compat.a`;
  - `lib/pkgconfig/nxvk.pc`;
  - `include/vulkan` and `include/vk_video`;
  - `licenses/nxvk/`;
  - `share/nxvk/REVISION`;
  - `/usr/local/bin/glslangValidator` (glslang 16.7.0, tag and commit pinned, built in its own stage with
    `ENABLE_OPT=OFF`; licence in `licenses/glslang/`). `ngb build` and the `nxvk` workflow compile the renderer's
    shaders with it so the SPIR-V does not depend on a host package (R-05/R-07, DECISIONS_LOG GN-6). Bump
    `GLSLANG_TAG`/`GLSLANG_COMMIT` here and `PINNED_GLSLANG` in `tools/ngbtool/switchbuild.py` together.
- There is no Vulkan loader on Horizon. The ICD is linked statically and apps resolve entry points through
  `vk_icdGetInstanceProcAddr`. See `src/switch/vkprobe/vkprobe.c` and the `ngb-vkprobe` target in the top `Makefile`.
- The default user is `ngb` (uid 1000). The base image runs as root. When you bind-mount a tree owned by another uid,
  pass `--user "$(id -u):$(id -g)"`, as the `nxvk` workflow does. `scripts/switch-build-local.sh` streams the tree
  in, so it works as `ngb`. The `ngb build` stage switch-build bind-mounts its tree and passes the caller's
  `--user` (`tools/ngbtool/switchbuild.py`).

```sh
# Apple Silicon: colima with Rosetta (colima start --vm-type vz --vz-rosetta). The legacy builder fails on the
# cross-platform COPY, so use buildx (brew install docker-buildx).
docker buildx build --platform linux/amd64 --load -t ngb-switch-toolchain:nxvk-c3abea1e docker/
NGB_DEVKIT_DOCKER_IMAGE=ngb-switch-toolchain:nxvk-c3abea1e scripts/switch-build-local.sh ngb-vkprobe
# The hello NRO with the Vulkan presenter backend (src/switch/present_vk, ADR 0024):
NGB_DEVKIT_DOCKER_IMAGE=ngb-switch-toolchain:nxvk-c3abea1e scripts/switch-build-local.sh APP=ngb-switch NGB_VULKAN=1
```

CI: `.github/workflows/nxvk.yml` builds the image with a GitHub Actions layer cache and links `ngb-vkprobe.nro` and the
Vulkan `ngb-switch.nro` (`NGB_VULKAN=1`). It compiles and links only. Nothing is pushed or uploaded.

Docker VM shares: colima (and Docker Desktop) share only some host folders (colima: `$HOME`). `ngb build` bind-mounts only
the build tree, the lift and the toolkit cache into the image, so keep `--out` and `--cache` under your home folder; the
repo itself may live elsewhere (the shader script is staged into the tree). A Vulkan build whose shaders fail now stops
with glslang's own output instead of silently using the CPU renderer (`NGB_ALLOW_CPU_RENDERER=1` builds it on purpose).
