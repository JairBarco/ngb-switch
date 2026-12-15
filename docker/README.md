# docker/

No custom image yet: builds use the official `devkitpro/devkita64` image (see `docs/adr/0006-toolchain-build-ci.md`).
Put a Dockerfile here only when the project needs packages the official image lacks (for example a patched Mesa),
and base it on `devkitpro/devkita64`, pinned by tag.
