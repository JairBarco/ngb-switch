# PGO training harness image (ADR 0042): devkitA64's GCC version (15.2.0) on Debian arm64, so the host harness's
# profile (.gcda) carries the checksums the Switch build computes. Vulkan (lavapipe) and glslang for the frame gates,
# perf and valgrind for host proxies. Built locally by tools/host-boot/pgo-train.sh; never pushed or published.
FROM gcc:15.2.0
RUN apt-get update && apt-get install -y --no-install-recommends libzstd-dev libvulkan-dev glslang-tools \
      mesa-vulkan-drivers linux-perf python3 valgrind && rm -rf /var/lib/apt/lists/*
# Not root: pgo-train.sh runs the container as the caller's uid:gid anyway, so the profile stays theirs.
RUN useradd -m -u 1000 ngb
USER ngb
