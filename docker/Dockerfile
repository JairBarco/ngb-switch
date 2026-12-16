# SPDX-License-Identifier: GPL-3.0-or-later
# ngb-switch toolchain image: the digest-pinned devkitA64 image plus NXVK (NVK, Mesa's Vulkan driver, ported to
# Horizon) built at a pinned commit and installed into the devkitPro portlibs prefix. ROADMAP M1, ADR 0024.
#
# NXVK sources are fetched at build time and never vendored. The fetch is checked against the pinned commit and its
# tree hash. The build steps follow NXVK's own toolchain recipe (`switch/docker/Dockerfile` and `Makefile` at the pinned
# commit, GPL-2.0-or-later), rewritten here; see docs/ATTRIBUTION.md.
#
# Build (amd64 only, like the base image; Apple Silicon uses colima with Rosetta):
#   docker build --platform linux/amd64 -t ngb-switch-toolchain:nxvk-c3abea1e docker/
# The final image is the plain base image plus only what NXVK installs (two-stage build): the Rust, LLVM and Mesa build
# trees stay in the builder stage.
#
# Installed into /opt/devkitpro/portlibs/switch:
#   lib/libnvk.a, lib/libnvk_support.a   the static Vulkan ICD (NVK) and its Mesa support archives
#   lib/libnxvk_compat.a                 NXVK's newlib gap fills (`switch/smoke/nvk_compat.c`), needed by every app
#   lib/pkgconfig/nxvk.pc                link line; there is no separate Vulkan loader on Horizon: the app resolves
#                                        entry points through `vk_icdGetInstanceProcAddr` of the static ICD
#   include/vulkan, include/vk_video     the Vulkan headers NXVK ships (Mesa's vendored Khronos headers)
#   licenses/nxvk/                       NXVK's licence texts and Mesa's licence page
#   share/nxvk/REVISION                  the pinned commit, read by CI and scripts
#   /usr/local/bin/glslangValidator      glslang 16.7.0 (pinned tag and commit, built here); `ngb build` and CI compile the
#                                        renderer's shaders with it. licenses/glslang/LICENSE.txt

ARG BASE_IMAGE=devkitpro/devkita64:20260219@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282

FROM ${BASE_IMAGE} AS builder
ARG NXVK_REPO=https://github.com/PalindromicBreadLoaf/nxvk.git
ARG NXVK_COMMIT=c3abea1efde44027b7e3e20b48eb55beeecd5ab4
ARG NXVK_TREE=a01c3e22e1c40172cdd521823dcfd55d6982a38b
# Parallel jobs for Ninja and Cargo. 2 fits a 6 GiB colima VM; CI passes more.
ARG BUILD_JOBS=2
ENV DEBIAN_FRONTEND=noninteractive DEVKITPRO=/opt/devkitpro CARGO_BUILD_JOBS=${BUILD_JOBS}

RUN apt-get update && apt-get install -y --no-install-recommends \
        python3-pip bison flex curl ca-certificates pkg-config git \
    && rm -rf /var/lib/apt/lists/*
COPY requirements-nxvk.txt /tmp/requirements-nxvk.txt
RUN python3 -m pip install --break-system-packages --no-cache-dir --only-binary :all: --require-hashes \
        -r /tmp/requirements-nxvk.txt

# Rust nightly pinned by date, as NXVK's recipe does (NAK, the NVK shader compiler, is Rust; std is rebuilt for Horizon).
ENV RUSTUP_HOME=/opt/rust/rustup CARGO_HOME=/opt/rust/cargo PATH=/opt/rust/cargo/bin:${PATH}
ENV RUST_NIGHTLY=nightly-2026-07-02
# rustup-init pinned by version and SHA-256 (https://static.rust-lang.org/rustup/archive/<v>/<target>/rustup-init.sha256).
ARG RUSTUP_VERSION=1.29.3
ARG RUSTUP_SHA256=b1c8cb14e30889e7e2999e6b69e62d9e9b9ffc0f4df8180564d306d9680e6c55
RUN curl --proto '=https' --tlsv1.2 -sSfo /tmp/rustup-init \
        "https://static.rust-lang.org/rustup/archive/${RUSTUP_VERSION}/x86_64-unknown-linux-gnu/rustup-init" \
    && echo "${RUSTUP_SHA256}  /tmp/rustup-init" | sha256sum -c - \
    && chmod 755 /tmp/rustup-init \
    && /tmp/rustup-init -y --no-modify-path --default-toolchain "${RUST_NIGHTLY}" --profile minimal \
        --component rust-src --component rustfmt \
    && rm /tmp/rustup-init && rustc --version && cargo --version
# Versions pinned (crates.io checksums and each crate's Cargo.lock via --locked); bump them deliberately.
RUN cargo install --locked bindgen-cli@0.73.2 cbindgen@0.29.4 && bindgen --version && cbindgen --version

# Host OpenCL C / SPIR-V stack for mesa_clc (native tools only; nothing from it reaches the Switch archives).
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake llvm-15-dev clang-15 libclang-15-dev libclc-15-dev libclc-15 \
        llvm-spirv-15 libllvmspirvlib-15-dev libdrm-dev glslang-tools \
    && rm -rf /var/lib/apt/lists/*
ENV LLVM_CONFIG=/usr/bin/llvm-config-15 LIBCLANG_PATH=/usr/lib/llvm-15/lib
RUN echo "deb https://deb.debian.org/debian trixie main" > /etc/apt/sources.list.d/trixie.list \
    && printf 'Package: *\nPin: release n=trixie\nPin-Priority: 100\n' > /etc/apt/preferences.d/trixie-pin \
    && apt-get update && apt-get install -y --no-install-recommends -t trixie spirv-tools \
    && rm -rf /var/lib/apt/lists/*

# Fetch NXVK at the pinned commit and verify it. NXVK's scripts expect the checkout at /work.
RUN git init -q /work \
    && git -C /work remote add origin "${NXVK_REPO}" \
    && git -C /work fetch -q --depth 1 origin "${NXVK_COMMIT}" \
    && git -C /work checkout -q --detach FETCH_HEAD \
    && test "$(git -C /work rev-parse HEAD)" = "${NXVK_COMMIT}" \
    && test "$(git -C /work rev-parse 'HEAD^{tree}')" = "${NXVK_TREE}" \
    && git -C /work fsck --no-dangling >/dev/null \
    && echo "NXVK verified: commit ${NXVK_COMMIT} tree ${NXVK_TREE}"
WORKDIR /work

# Cross-build plumbing from NXVK's recipe: host libdrm headers and NXVK's cross-include stubs, the host CLC/SPIR-V .pc
# files in the cross pkg-config dir, and an empty libdl.a. All of this stays in the builder stage.
RUN mkdir -p /opt/switch-cross-include/libdrm \
    && cp /usr/include/xf86drm.h /usr/include/xf86drmMode.h /opt/switch-cross-include/ \
    && cp -r /usr/include/libdrm/. /opt/switch-cross-include/ \
    && cp -r /usr/include/libdrm/. /opt/switch-cross-include/libdrm/ \
    && cp -r switch/docker/cross-include/. /opt/switch-cross-include/ \
    && xdir=/opt/devkitpro/portlibs/switch/lib/pkgconfig && mkdir -p "$xdir" \
    && for name in libclc LLVMSPIRVLib SPIRV-Tools SPIRV-Tools-shared SPIRV-Headers; do \
         f=$(find /usr -name "$name.pc" 2>/dev/null | head -1); if [ -n "$f" ]; then cp "$f" "$xdir/"; fi; \
       done \
    && /opt/devkitpro/devkitA64/bin/aarch64-none-elf-ar rcs /opt/devkitpro/portlibs/switch/lib/libdl.a

# Ninja is invoked from several NXVK scripts; cap its jobs so the build fits the VM's memory.
RUN printf '#!/bin/sh\nexec /usr/bin/ninja -j%s "$@"\n' "${BUILD_JOBS}" > /usr/local/bin/ninja \
    && chmod 755 /usr/local/bin/ninja
# NXVK's Makefile runs Ninja through `bash -lc`, and Debian's /etc/profile resets PATH, so expose the Rust tools there.
RUN for t in /opt/rust/cargo/bin/*; do ln -sf "$t" "/usr/local/bin/$(basename "$t")"; done && command -v rustc bindgen

# Build the Vulkan driver and stage the portlib package (NXVK `make`, run without a container: CONTAINER=).
RUN make CONTAINER= \
    && test -f switch/build/pkg/lib/libnvk.a

# Install into a staging root that mirrors /opt/devkitpro. The .pc keeps prefix /opt/devkitpro/portlibs/switch.
ARG STAGE=/stage/opt/devkitpro/portlibs/switch
RUN make CONTAINER= install PORTLIB="${STAGE}" \
    && arch="-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -ffunction-sections -fdata-sections" \
    && /opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc -c switch/smoke/nvk_compat.c -o /tmp/nvk_compat.o -O2 -Wall \
         $arch -D__SWITCH__ -D_GNU_SOURCE -D_DEFAULT_SOURCE -I/opt/devkitpro/libnx/include \
    && /opt/devkitpro/devkitA64/bin/aarch64-none-elf-ar rcs "${STAGE}/lib/libnxvk_compat.a" /tmp/nvk_compat.o \
    && sed -i 's/-lnvk_support /-lnvk_support -lnxvk_compat /' "${STAGE}/lib/pkgconfig/nxvk.pc" \
    && grep -q -- '-lnxvk_compat' "${STAGE}/lib/pkgconfig/nxvk.pc" \
    && cp -r licenses/. "${STAGE}/licenses/nxvk/" \
    && cp docs/license.rst "${STAGE}/licenses/nxvk/mesa-license.rst" \
    && mkdir -p "${STAGE}/share/nxvk" \
    && printf 'repo=%s\ncommit=%s\ntree=%s\nversion=%s\n' "${NXVK_REPO}" "${NXVK_COMMIT}" "${NXVK_TREE}" \
         "$(cat VERSION)" > "${STAGE}/share/nxvk/REVISION" \
    && ls -lR "${STAGE}/lib" "${STAGE}/share"

# glslang, built from source at a pinned tag and commit (R-07): the one SPIR-V compiler for the renderer's shaders, so the
# output does not depend on a host's brew or apt package. Own stage: it shares no layers with the NXVK build above, so
# bumping it rebuilds only this stage. Bump GLSLANG_* together with PINNED_GLSLANG in tools/ngbtool/switchbuild.py.
# ENABLE_OPT=OFF drops the SPIRV-Tools dependency (glslangValidator -V without -Os does not need it).
FROM ${BASE_IMAGE} AS glslang
ARG GLSLANG_TAG=16.7.0
ARG GLSLANG_COMMIT=d1af4663be4afac702c852479b233a93272165b9
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build python3 git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
RUN git init -q /glslang-src \
    && git -C /glslang-src remote add origin https://github.com/KhronosGroup/glslang.git \
    && git -C /glslang-src fetch -q --depth 1 origin "${GLSLANG_COMMIT}" \
    && git -C /glslang-src checkout -q --detach FETCH_HEAD \
    && test "$(git -C /glslang-src rev-parse HEAD)" = "${GLSLANG_COMMIT}" \
    && cmake -S /glslang-src -B /glslang-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
         -DENABLE_OPT=OFF -DENABLE_SPVREMAPPER=OFF -DENABLE_GLSLANG_BINARIES=ON -DGLSLANG_TESTS=OFF \
         -DBUILD_EXTERNAL=OFF -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
         -DCMAKE_INSTALL_PREFIX=/glslang-stage \
    && cmake --build /glslang-build -j2 \
    && install -D -m 755 "$(find /glslang-build/StandAlone -name glslangValidator -type f -o -name glslangValidator -type l | head -1)" /glslang-stage/bin/glslangValidator \
    && install -D -m 644 /glslang-src/LICENSE.txt /glslang-stage/licenses/glslang/LICENSE.txt \
    && /glslang-stage/bin/glslangValidator --version | tee /dev/stderr | grep -q "${GLSLANG_TAG}"

FROM ${BASE_IMAGE}
COPY --from=glslang /glslang-stage/bin/glslangValidator /usr/local/bin/glslangValidator
COPY --from=glslang /glslang-stage/licenses/glslang/ /opt/devkitpro/portlibs/switch/licenses/glslang/
COPY --from=builder /stage/opt/devkitpro/portlibs/switch/ /opt/devkitpro/portlibs/switch/
ENV DEVKITPRO=/opt/devkitpro
# Run as an unprivileged user by default. Callers that build in a bind mount owned by another uid, or GitHub
# `container:` jobs, pass `--user` (for example `--user "$(id -u):$(id -g)"`); docker/README.md has the details.
RUN useradd --create-home --uid 1000 --user-group ngb
USER ngb
WORKDIR /home/ngb
LABEL org.opencontainers.image.title="ngb-switch toolchain (devkitA64 + NXVK)" \
      org.opencontainers.image.source="https://github.com/JairBarco/ngb-switch" \
      org.opencontainers.image.licenses="GPL-3.0-or-later AND GPL-2.0-or-later AND MIT AND BSD-3-Clause" \
      ngb.nxvk.commit="c3abea1efde44027b7e3e20b48eb55beeecd5ab4"
