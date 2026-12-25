# macOS/Linux host boot harness (ADR 0019 stage B3, ADR 0023): the player's lifted C compiled for the host against
# our runtime, to boot the title's entry point without a console. LOCAL ONLY: it needs a lift (NGB_GEN_DIR), writes
# only under NGB_HOST_OUT (default ~/ngb-local/host-boot, refused inside the repository), and is never built in CI.
#   make -C tools/host-boot NGB_GEN_DIR=<gen> [NGB_TOOLKIT_DIR=<toolkit>] [NGB_HOST_OUT=<dir>] [JOBS=<n>] [GEN_OPT=-O1]
#   local perf counters (gate G1, off by default): NGB_RT_CFLAGS=-DNGB_PERF=1 and GEN_OPT="-O2 -DNGB_PERF=1"
#   (every lifted file gets src/recomp_rt/ngb_gen_prelude.h force-included; docs/perf/FRAME_BUDGET.md)
#   gameplay window (G1): --perf-window-ms N snapshots the counters at guest time N and at the end (report lines
#   window_start/window_end: guest-thread CPU, retired instructions, MMIO per device, kernel calls per export, NV2A)
#   memory (ADR 0030 item n): --mem-sample-ms N samples footprint, malloc, guest-window residency and the renderer's
#   rings/targets every N ms and prints the per-subsystem peaks (`mem:` / `mem_host:` lines, docs/perf/MEMORY_BUDGET.md)
#   build-flag A/Bs (ADR 0026): GEN_OPT="-O2 -DNGB_GEN_HIDDEN=1", NGB_RT_CFLAGS=-flto=thin NGB_HOST_LDFLAGS=-flto=thin
#   then: <out>/ngb-host-boot --xbe <default.xbe> --root <dir with game/> [--time-limit-ms N] [--log <file>]
#         [--frames N [--frames-dir <dir>]]   render through PGRAPH (ADR 0025) and write every Nth presented frame as
#         PNG (default ~/ngb-local/host-boot/frames; refused inside a git checkout). Needs brew molten-vk,
#         vulkan-loader, vulkan-headers and glslang; frames are game-derived: keep them local.
#         [--input-script <file>] (or NGB_INPUT_SCRIPT) scripted pad presses on the guest clock, format in
#         src/platform/input_script.hpp; [--timeline <file>] writes "<host epoch ms> <guest ms>" every 100 ms, so a
#         dumped frame's mtime maps to the guest time a script needs. Scripts and timelines stay under ~/ngb-local.
#         [--renderer dk-shim] draws with the console's deko3d backend on the host stand-in instead of the Vulkan
#         renderer (docs/research/DEKO3D-SHIM.md; frames read back per written frame; NGB_HOST_DKSHIM=0 builds without it).
#         [--frames-from-ms T] starts the renderer only at guest time T (faster to reach late scenes; state set
#         before T is missed, so early frames can lack textures).
#         [--audio-wav <file>] [--audio-timeline <csv>] [--audio-out]   the APU mix (ADR 0027) as a WAV, per-guest-second
#         non-silent counts, or live through CoreAudio; files refused inside a git checkout (game audio stays local).
#         [--pusher sync|async] where the NV2A push-buffer parse runs (ADR 0033, PERF-10). sync (default, also NGB_PUSHER
#         unset) is deterministic; async parses on the model's own thread (not reproducible: A/B on medians, not hashes).
#   missed indirect calls: NGB_ICALL_STRICT=1 in the environment aborts on the first missed target (no translated
#   function, or outside the title's code range) with the target, the recent-target ring and a host backtrace; use it
#   for scripted and A/B runs so a miss cannot pass silently. Default: log once per target, count, skip (eax = 0).
#   hot-function order (ADR 0030 item 7): `tools/ngb profile --order -- <your run command>` samples this binary
#   and writes func_order.ld (Switch link, NGB_FUNC_ORDER) and func_order.ld64 (host A/B:
#   NGB_HOST_LDFLAGS=-Wl,-order_file,<file>) under ~/ngb-local/profile; game-derived, never commit them.
# The binary contains game-derived code: never commit, upload or share it (AGENTS.md).
NGB_HOST_OUT ?= $(HOME)/ngb-local/host-boot
JOBS ?= 8
GEN_OPT ?= -O1

.PHONY: all
all:
	@test -n "$(NGB_GEN_DIR)" || { echo "host-boot: NGB_GEN_DIR is required (the lifted C from ngb build, kept outside the repo)"; exit 2; }
	@NGB_GEN_DIR="$(NGB_GEN_DIR)" NGB_TOOLKIT_DIR="$(NGB_TOOLKIT_DIR)" NGB_HOST_OUT="$(NGB_HOST_OUT)" JOBS="$(JOBS)" \
	  GEN_OPT="$(GEN_OPT)" NGB_RT_CFLAGS="$(NGB_RT_CFLAGS)" NGB_HOST_LDFLAGS="$(NGB_HOST_LDFLAGS)" sh ./build.sh
