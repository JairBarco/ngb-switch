# Switch homebrew build (devkitA64 + libnx). Run inside the devkitpro/devkita64 image or a local devkitPro install:
#   make                       -> ngb-switch.nro (hello-world), ngb-diag.nro (console diagnostics, src/switch/diag)
#                                 and ngb-sched.nro (scheduler replay check and bench)
#   make APP=ngb-switch        -> only the hello NRO (presenter, framebuffer backend, overlay menu; ADR 0024)
#   make APP=ngb-switch NGB_VULKAN=1
#                              -> the hello NRO with the Vulkan presenter backend on NXVK (src/switch/present_vk),
#                                 framebuffer as runtime fallback. Needs the NXVK toolchain image (docker/Dockerfile)
#   make APP=ngb-switch NGB_GEN_DIR=<gen> [NGB_TOOLKIT_DIR=<toolkit>] [NGB_GEN_TYPES_H=<hdr>] -j<n>
#                              -> the game NRO: lifted C + our runtime, presenter, renderer (CPU reference renderer),
#                                 overlay, input bridge (what `ngb build` stage switch-build runs; CI uses
#                                 NGB_GEN_DIR=tests/fixtures/synthetic_lift NGB_GEN_TYPES_H=fixture_types.h)
#   make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_VULKAN=1 [NGB_SPV_DIR=<dir>] -j<n>
#                              -> the same with the Vulkan presenter on NXVK (NXVK image) and, with NGB_SPV_DIR (the
#                                 headers scripts/gen-pgraph-spv.sh writes), the Vulkan renderer on the same device
#                                 (`ngb build --vulkan` does both)
#   make APP=ngb-diag          -> only the diagnostics NRO
#   make APP=ngb-sched         -> only the scheduler self-test/bench NRO (src/switch/sched + src/sched, ADR 0014)
#   make ngb-vkprobe           -> Vulkan capability probe (src/switch/vkprobe). Needs the NXVK toolchain image
#                                 (docker/Dockerfile); not part of the default goal, the plain devkitA64 image has no Vulkan
#   make ngb-dkprobe NGB_DKSH_DIR=<dir>   (and ngb-dkreplay: frame captures replayed on deko3d, src/switch/dkreplay)
#                              -> deko3d backend probe (src/switch/dkprobe + src/switch/gfx_dk, RC12 spec 7.4): the plain
#                                 devkitA64 image has deko3d and uam; <dir> holds the headers scripts/gen-pgraph-dksh.sh
#                                 writes. Not part of the default goal. The game build takes the same NGB_DKSH_DIR to
#                                 carry the deko3d backend next to Vulkan (opt-in at run time: NGB_GFX_BACKEND=deko3d)
#   make clean                 -> cleans every app
# Known limitation: a repo path containing spaces breaks the VPATH/recursive-make logic (and devkitPro's rules);
# build from a path without spaces (docs/BUILDING.md).
# Based on the standard libnx application template (switchbrew/switch-examples, templates/application/Makefile,
# commit d6db1e45), which is under the Creative Commons Public Domain Mark; about a third of its lines are shared
# with that template (docs/ATTRIBUTION.md). The two-app driver, flags and paths are ours. Host tests use CMakeLists.txt.
.SUFFIXES:

# No APP given: build every app by re-invoking make once per app (APP on the command line also reaches the
# recursive make inside the build directory through MAKEFLAGS).
ifeq ($(origin APP),undefined)
.PHONY: all clean ngb-switch ngb-diag ngb-sched ngb-vkprobe ngb-dkprobe ngb-dkreplay
all: ngb-switch ngb-diag ngb-sched
ngb-switch ngb-diag ngb-sched ngb-vkprobe ngb-dkprobe ngb-dkreplay:
	@$(MAKE) --no-print-directory APP=$@
clean:
	@$(MAKE) --no-print-directory APP=ngb-switch clean
	@$(MAKE) --no-print-directory APP=ngb-diag clean
	@$(MAKE) --no-print-directory APP=ngb-sched clean
	@$(MAKE) --no-print-directory APP=ngb-vkprobe clean
	@$(MAKE) --no-print-directory APP=ngb-dkprobe clean
	@$(MAKE) --no-print-directory APP=ngb-dkreplay clean
else

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

# switch_rules and the recursive make are not space-safe; fail early with a pointer instead of obscure errors.
ifneq ($(word 2,$(CURDIR)),)
$(error "Path contains spaces: $(CURDIR). Use scripts/build-switch-docker.sh or scripts/build-switch.sh (both handle it), see docs/BUILDING.md")
endif
TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

ifeq ($(APP),ngb-switch)
TARGET      := ngb-switch
APP_TITLE   := Ninja Gaiden Black
ifeq ($(strip $(NGB_GEN_DIR)),)
# No lift given: the hello-world NRO (CI's default build).
BUILD       := build-switch
# Hello NRO with the presenter (ADR 0024): src/present + the libnx framebuffer backend, the overlay menu and its deps.
SOURCES     := src/switch src/switch/present src/present src/overlay src/settings src/core
SOURCE_FILES := src/switch/backend/pad_backend.cpp src/switch/backend/clock_backend.cpp src/platform/overclock.cpp src/platform/perf_config.cpp src/platform/diag_log.cpp src/platform/input_map.cpp src/gfx/frame_stats.cpp src/gfx/frame_pacer.cpp
INCLUDES    := src/core/include src/present src/overlay src/platform src/switch/backend src/switch/present
ifeq ($(NGB_VULKAN),1)
# Plus the Vulkan backend on NXVK (its own build dir, so objects never mix with the framebuffer-only build).
BUILD       := build-switch-vk
SOURCES     += src/switch/present_vk
INCLUDES    += src/switch/present_vk
NGB_NXVK    := 1
endif
else
# Game build (RECOMP_PIPELINE.md stage 10, ADR 0022): the lifted C in NGB_GEN_DIR (written by `ngb build` on the
# player's machine, never in the repo), the toolkit's headers in NGB_TOOLKIT_DIR, and our runtime: the lifted-code
# runtime (src/recomp_rt), kernel shim, scheduler, glue, MMIO devices and fault path, platform layer, renderer core
# and overlay. CI runs the same rules on tests/fixtures/synthetic_lift (NGB_GEN_TYPES_H=fixture_types.h).
BUILD       := build-game
RT_DIRS     := src/recomp_rt src/kshim src/sched src/glue src/devices src/platform src/platform/mem \
               src/switch/backend src/gfx src/overlay
# The game NRO presents through the same stack as the hello NRO (ADR 0024) and runs the settings overlay (M6).
SOURCES     := src/switch/boot src/core $(RT_DIRS) src/settings src/present src/switch/present
INCLUDES    := src/core/include $(RT_DIRS) src/settings src/present src/switch/present src/pgraph
# Renderer hookup (ADR 0025): the PGRAPH method tap; the Kelvin decoder and the CPU reference renderer are in src/gfx.
SOURCE_FILES := src/pgraph/pgraph_tap.cpp src/pgraph/render_split.cpp src/pgraph/frame_capture.cpp
ifeq ($(NGB_VULKAN),1)
SOURCES     += src/switch/present_vk
INCLUDES    += src/switch/present_vk
NGB_NXVK    := 1
# The object directory is keyed by the renderer mode: -DNGB_HAVE_PGRAPH_VK and -I<spv> are not part of the objects'
# dependencies, so one directory shared by the CPU-renderer and the GPU-renderer build reused stale objects (a package
# that said "Vulkan renderer" ran on the CPU reference renderer). Shader header changes are tracked by the .d files.
BUILD       := build-game-vk-cpu
# The Vulkan renderer needs its SPIR-V headers, generated on the host (no glslang in the images).
ifneq ($(strip $(NGB_SPV_DIR)),)
NGB_SPV_ABS ?= $(abspath $(NGB_SPV_DIR))
export NGB_SPV_ABS
SOURCE_FILES += src/pgraph/vk_renderer.cpp src/pgraph/vk_compositor.cpp
BUILD       := build-game-vk-gpu
endif
endif
# The deko3d backend next to the others (opt-in at run time, docs/research/DEKO3D.md): its own object directory, as
# for the Vulkan modes above.
ifneq ($(strip $(NGB_DKSH_DIR)),)
NGB_DKSH_ABS ?= $(abspath $(NGB_DKSH_DIR))
export NGB_DKSH_ABS
SOURCE_FILES += src/switch/gfx_dk/dk_renderer.cpp src/switch/gfx_dk/dk_present.cpp src/switch/gfx_dk/dk_overlay.cpp
# In-game deko3d test actions for the Lab (src/switch/dktest; the replay and probe checks, run only on request).
SOURCE_FILES += src/switch/dktest/dk_selftest.cpp src/switch/dkprobe/probe_checks.cpp
BUILD       := $(BUILD)-dk
endif
# Resolved once in the top-level make (relative to the repo or staged tree) and inherited by the recursive make.
NGB_GEN_ABS ?= $(abspath $(NGB_GEN_DIR))
NGB_TOOLKIT_ABS ?= $(if $(strip $(NGB_TOOLKIT_DIR)),$(abspath $(NGB_TOOLKIT_DIR)))
export NGB_GEN_ABS NGB_TOOLKIT_ABS
NGB_GEN_TYPES_H ?=
export NGB_GEN_TYPES_H
endif
else ifeq ($(APP),ngb-diag)
TARGET      := ngb-diag
BUILD       := build-diag
SOURCES     := src/switch/diag src/switch/backend src/platform src/platform/mem src/core
INCLUDES    := src/core/include src/platform src/switch/backend src/switch/diag
APP_TITLE   := ngb-diag
else ifeq ($(APP),ngb-sched)
TARGET      := ngb-sched
BUILD       := build-sched
SOURCES     := src/switch/sched src/sched src/core
INCLUDES    := src/core/include src/sched
APP_TITLE   := ngb-sched
else ifeq ($(APP),ngb-vkprobe)
TARGET      := ngb-vkprobe
BUILD       := build-vkprobe
SOURCES     := src/switch/vkprobe
INCLUDES    :=
APP_TITLE   := ngb-vkprobe
else ifeq ($(APP),ngb-dkprobe)
TARGET      := ngb-dkprobe
BUILD       := build-dkprobe
SOURCES     := src/switch/dkprobe src/switch/gfx_dk
SOURCE_FILES := src/gfx/combiner.cpp src/gfx/combiner_glsl.cpp src/gfx/nv_renderer.cpp src/gfx/nv_texture.cpp src/gfx/image.cpp \
                src/gfx/hash.cpp src/overlay/raster.cpp src/overlay/drawlist.cpp src/overlay/font.cpp src/present/overlay_draw.cpp \
                src/gfx/kelvin.cpp src/gfx/nv_vertex_program.cpp
INCLUDES    := src/switch/gfx_dk src/platform/mem
APP_TITLE   := ngb-dkprobe
NGB_DKSH_ABS ?= $(abspath $(NGB_DKSH_DIR))
export NGB_DKSH_ABS
else ifeq ($(APP),ngb-dkreplay)
# Frame captures replayed on the deko3d backend on the console (src/switch/dkreplay; RC13 deko3d plan P5).
TARGET      := ngb-dkreplay
BUILD       := build-dkreplay
SOURCES     := src/switch/dkreplay src/switch/gfx_dk
SOURCE_FILES := src/gfx/combiner.cpp src/gfx/combiner_glsl.cpp src/gfx/nv_renderer.cpp src/gfx/nv_texture.cpp src/gfx/image.cpp \
                src/gfx/hash.cpp src/gfx/kelvin.cpp src/gfx/nv_capture.cpp src/gfx/nv_vertex_program.cpp \
                src/overlay/raster.cpp src/overlay/drawlist.cpp src/overlay/font.cpp src/present/overlay_draw.cpp \
                src/switch/dktest/dk_selftest.cpp src/switch/dkprobe/probe_checks.cpp
INCLUDES    := src/switch/gfx_dk src/platform/mem
APP_TITLE   := ngb-dkreplay
NGB_DKSH_ABS ?= $(abspath $(NGB_DKSH_DIR))
export NGB_DKSH_ABS
else
$(error Unknown APP '$(APP)': use ngb-switch, ngb-diag, ngb-sched, ngb-vkprobe, ngb-dkprobe or ngb-dkreplay)
endif

APP_AUTHOR  := ngb-switch contributors
# VERSION (repo root) is the single source of the version: NACP display version, -DNGB_VERSION_STR, the package.
NGB_VERSION  ?= $(strip $(shell cat $(CURDIR)/VERSION 2>/dev/null))
ifeq ($(NGB_VERSION),)
NGB_VERSION  := 0.0.0-unknown
endif
NGB_GIT_HASH ?= $(strip $(shell cat $(CURDIR)/NGB_GIT_HASH 2>/dev/null || git -C $(CURDIR) rev-parse --short=8 HEAD 2>/dev/null))
ifeq ($(NGB_GIT_HASH),)
NGB_GIT_HASH := unknown
endif
export NGB_VERSION NGB_GIT_HASH
APP_VERSION := $(NGB_VERSION)
DEFINES     := -DNGB_VERSION_STR=\"$(NGB_VERSION)\" -DNGB_GIT_HASH=\"$(NGB_GIT_HASH)\"

ARCH     := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS   := -g -Wall -O2 -ffunction-sections $(ARCH) $(DEFINES)
CFLAGS   += $(INCLUDE) -D__SWITCH__
CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++17
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := -lnx
ifeq ($(APP),ngb-vkprobe)
NGB_NXVK := 1
CFLAGS   += -Wextra -Werror -fdata-sections
endif
ifeq ($(NGB_NXVK),1)
# NXVK is a static Vulkan ICD with no loader: link it as its nxvk.pc says (whole-archive libnvk, then its support group).
NXVK_PC := $(PORTLIBS)/lib/pkgconfig/nxvk.pc
ifeq ($(wildcard $(NXVK_PC))$(filter clean,$(MAKECMDGOALS)),)
$(error $(APP) with Vulkan needs NXVK in $(PORTLIBS); build in the toolchain image from docker/Dockerfile (docs/BUILDING.md))
endif
LIBS     := $(shell sed -n 's|^Libs: ||p' $(NXVK_PC) 2>/dev/null | sed 's|$${libdir}|$(PORTLIBS)/lib|g') -lnx -lstdc++ -lm
endif
ifeq ($(APP)$(NGB_NXVK),ngb-switch1)
# nxvk.pc's Cflags (VK_USE_PLATFORM_VI_NN for VkViSurfaceCreateInfoNN) plus the switch main.cpp tests.
CFLAGS   += -DVK_USE_PLATFORM_VI_NN -DNGB_HAVE_VULKAN=1 -fdata-sections
CXXFLAGS += -DVK_USE_PLATFORM_VI_NN -DNGB_HAVE_VULKAN=1 -fdata-sections
endif
ifneq ($(strip $(NGB_SPV_ABS)),)
ifeq ($(wildcard $(NGB_SPV_ABS)/overlay_frag_spv.h)$(filter clean,$(MAKECMDGOALS)),)
$(error NGB_SPV_DIR=$(NGB_SPV_DIR) has no overlay_frag_spv.h (or pgraph_*); run scripts/gen-pgraph-spv.sh <dir> first)
endif
CFLAGS   += -I$(NGB_SPV_ABS) -DNGB_HAVE_PGRAPH_VK=1
CXXFLAGS += -I$(NGB_SPV_ABS) -DNGB_HAVE_PGRAPH_VK=1
endif
ifneq ($(strip $(NGB_DKSH_ABS)),)
ifeq ($(wildcard $(NGB_DKSH_ABS)/pgraph_frag_dksh.h)$(filter clean,$(MAKECMDGOALS)),)
$(error NGB_DKSH_DIR=$(NGB_DKSH_DIR) has no pgraph_frag_dksh.h; run scripts/gen-pgraph-dksh.sh <dir> first)
endif
CFLAGS   += -I$(NGB_DKSH_ABS) -DNGB_HAVE_DEKO3D=1
CXXFLAGS += -I$(NGB_DKSH_ABS) -DNGB_HAVE_DEKO3D=1
LIBS     := -ldeko3d $(LIBS)
else ifneq ($(filter ngb-dkprobe ngb-dkreplay,$(APP)),)
ifeq ($(filter clean,$(MAKECMDGOALS)),)
$(error $(APP) needs NGB_DKSH_DIR=<dir> (scripts/gen-pgraph-dksh.sh <dir>))
endif
endif
ifneq ($(APP)$(strip $(NGB_GEN_DIR)),ngb-switch)
ifeq ($(APP),ngb-switch)
# Game build: game/ may hold zpack containers (ADR 0020), served by ZpackVfs and its read-ahead (src/kshim/file_io.cpp,
# zpack_vfs.cpp) with devkitPro's switch-libzstd portlib (BSD-3-Clause, docs/ATTRIBUTION.md), which both pinned images
# carry. Plain files pass through, so a copied game/ still works.
ifeq ($(wildcard $(PORTLIBS)/lib/libzstd.a)$(filter clean,$(MAKECMDGOALS)),)
$(error the game build needs libzstd in $(PORTLIBS)/lib (devkitPro: pacman -S switch-zstd; or use the toolchain image, docs/BUILDING.md))
endif
CFLAGS   += -DNGB_HAVE_ZSTD
CXXFLAGS += -DNGB_HAVE_ZSTD
LIBS     := -lzstd $(LIBS)
endif
endif
LIBDIRS  := $(PORTLIBS) $(LIBNX)

# Lifted C (game build only). Flags follow ngbrecomp's own build of the same generated code (its CMakeLists.txt,
# target ngb_gen, commit 7f884229: -O2 -fno-strict-aliasing -fwrapv; the guest memory model aliases freely). No -g:
# debug info for ~2.2M generated lines costs memory and time and is not useful without the guest addresses.
#
# Optimisation profile of the game build (ADR 0026; measured there, host and proxy). Override any of these on the
# make command line, e.g. `make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_LTO=0`:
#   NGB_GEN_OPT     optimisation level of the lifted C (default -O2; -O3 measured no better, ADR 0009 A1, 0026)
#   NGB_GEN_HIDDEN  1 (default): lifted files see every external declaration as hidden, so runtime globals they
#                   read on every access (g_xbox_mem_offset, the entry countdown) are PC-relative, not GOT loads.
#                   Safe because the NRO is one static PIE. 0 turns it off.
#   NGB_LTO         all (default): link-time optimisation of the runtime and the lifted C together (link peak
#                   about 1.6 GB, about +4 min of link on the real lift, ADR 0026); rt: our runtime only; 0: none
#   NGB_LTO_FLAGS   the -flto flags used when NGB_LTO is on (default -flto=<online CPUs>; the link runs without
#                   make's jobserver, see LD below)
#   NGB_PGO_GEN     1: instrument the lifted C (-fprofile-generate) for a training run (ADR 0009 A6, ADR 0042).
#   NGB_PGO_USE     folder of .gcda files from a training run (ADR 0042: the console-layout host harness built on
#                   Linux arm64 with devkitA64's GCC 15.2.0, tools/host-boot/pgo-train.sh): -fprofile-use on the
#                   lifted C, functions the run never reached optimised as without a profile
#                   (-fprofile-partial-training), hot and cold blocks split (-freorder-blocks-and-partition). A
#                   function whose checksums differ from the profile is a compile error (-Wcoverage-mismatch). Empty
#                   (default here; `ngb install` passes a matching local profile, --no-pgo leaves it out): no PGO.
#   NGB_PGO_FLAGS   the flags added with NGB_PGO_USE (default above), e.g. without the block split for an A/B
#   NGB_FUNC_ORDER  section ordering file for the linker (--section-ordering-file, binutils >= 2.43), the hot
#                   functions first (`ngb profile --order`); crt0 is kept ahead of it.
NGB_GEN_OPT    ?= -O2
NGB_GEN_HIDDEN ?= 1
NGB_LTO        ?= all
NGB_LTO_FLAGS  ?= -flto=$(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
NGB_PGO_GEN    ?= 0
NGB_PGO_USE    ?=
NGB_PGO_FLAGS  ?= -fprofile-partial-training -freorder-blocks-and-partition
NGB_FUNC_ORDER ?=
# NGB_GEN_DEFS  extra -D switches for the lifted code's prelude only, e.g. the ADR 0041 off switches
#               (-DNGB_BASE_LOCAL=0). Empty by default.
NGB_GEN_DEFS   ?=
ifneq ($(strip $(NGB_GEN_ABS)),)
GEN_INCLUDE := -I$(NGB_GEN_ABS) $(if $(NGB_TOOLKIT_ABS),-I$(NGB_TOOLKIT_ABS)/include)
# Every lifted file gets src/recomp_rt/ngb_gen_prelude.h force-included: inline entry-checkpoint countdown and the
# spin-pause interval (docs/perf/FRAME_BUDGET.md, G1), packed SSE as NEON (ngb_gen_sse.h, ADR 0030 item 4).
# -ffp-contract=off: no fused multiply-add in lifted code (ADR 0009 A3); GCC's default in GNU C is `fast`, which
# fuses a guest mulss/mulps and a following addss/addps into one rounding and changes guest-visible results.
# TOPDIR is the repo, exported to the recursive make.
GEN_CFLAGS  := $(NGB_GEN_OPT) $(NGB_GEN_DEFS) -fno-strict-aliasing -fwrapv -ffp-contract=off -w -ffunction-sections $(ARCH) -D__SWITCH__ $(GEN_INCLUDE) \
               $(if $(strip $(NGB_GEN_TYPES_H)),-DNGB_GEN_TYPES_H='"$(NGB_GEN_TYPES_H)"') \
               $(if $(filter 1,$(NGB_GEN_HIDDEN)),-DNGB_GEN_HIDDEN=1) \
               -include $(TOPDIR)/src/recomp_rt/ngb_gen_prelude.h
CFLAGS      += $(GEN_INCLUDE) -fno-strict-aliasing -fwrapv \
               $(if $(strip $(NGB_GEN_TYPES_H)),-DNGB_GEN_TYPES_H='"$(NGB_GEN_TYPES_H)"')
ifneq ($(filter rt all,$(NGB_LTO)),)
CFLAGS      += $(NGB_LTO_FLAGS)
CXXFLAGS    += $(NGB_LTO_FLAGS)
# GCC LTO takes -fno-strict-aliasing / -fwrapv from the compile step; repeat them at link so the guest memory model
# holds even if a unit lacks them.
LDFLAGS     += $(NGB_LTO_FLAGS) -O2 -ffunction-sections -fno-strict-aliasing -fwrapv -ffp-contract=off
endif
ifeq ($(NGB_LTO),all)
GEN_CFLAGS  += $(NGB_LTO_FLAGS)
endif
ifeq ($(NGB_PGO_GEN),1)
# .gcda names relative to the build folder (-fprofile-prefix-path), the same as the training harness writes them.
GEN_CFLAGS  += -fprofile-generate -fprofile-prefix-path=$(CURDIR) -fno-profile-values -fprofile-update=single
LDFLAGS     += -fprofile-generate
endif
# Paths resolved once in the top-level make (the recursive make runs in the build directory), like NGB_GEN_ABS.
NGB_PGO_USE_ABS ?= $(if $(strip $(NGB_PGO_USE)),$(abspath $(NGB_PGO_USE)))
NGB_FUNC_ORDER_ABS ?= $(if $(strip $(NGB_FUNC_ORDER)),$(abspath $(NGB_FUNC_ORDER)))
export NGB_PGO_USE_ABS NGB_FUNC_ORDER_ABS
ifneq ($(strip $(NGB_PGO_USE_ABS)),)
GEN_CFLAGS  += -fprofile-use=$(NGB_PGO_USE_ABS) -fprofile-prefix-path=$(CURDIR) -fprofile-correction \
               -Wno-missing-profile $(NGB_PGO_FLAGS)
endif
ifneq ($(strip $(NGB_FUNC_ORDER_ABS)),)
# The listed sections would otherwise go before libnx's crt0, which must stay at offset 0 of .text (the NRO header and
# _start; nfsmw-nx's "keep _start first"). The build directory gets a copy with crt0 pinned first (rule below).
LDFLAGS     += -Wl,--section-ordering-file=func_order.ld
endif
endif

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT := $(CURDIR)/$(TARGET)
export TOPDIR := $(CURDIR)
export VPATH  := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) $(sort $(foreach f,$(SOURCE_FILES),$(CURDIR)/$(dir $(f)))) $(NGB_GEN_ABS)
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp))) $(notdir $(filter %.cpp,$(SOURCE_FILES)))
export GEN_OFILES := $(if $(NGB_GEN_ABS),$(patsubst %.c,%.o,$(notdir $(wildcard $(NGB_GEN_ABS)/*.c))))
ifneq ($(strip $(NGB_GEN_ABS)),)
ifeq ($(strip $(GEN_OFILES)),)
$(error NGB_GEN_DIR=$(NGB_GEN_DIR) has no .c files)
endif
endif
export LD := $(CXX)
ifneq ($(strip $(NGB_GEN_ABS)),)
ifneq ($(filter rt all,$(NGB_LTO)),)
# The LTO link runs without make's jobserver: devkitA64 GCC 15.2's lto1 hits an internal compiler error
# (return_token, opts-common.cc) when it inherits one from `make -j` (ADR 0026).
export LD := env -u MAKEFLAGS -u MFLAGS $(CXX)
endif
endif
export OFILES := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(GEN_OFILES)
export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
ifeq ($(APP),ngb-switch)
# The original icon (tools/icon/make_icon.py); `ngb build --icon` replaces the staged copy. Not game art.
export APP_ICON := $(TOPDIR)/assets/icon/ngb-icon.jpg
else
export APP_ICON := $(LIBNX)/default_icon.jpg
endif
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@echo clean ...
	@rm -fr $(BUILD) build-game-vk-cpu build-game-vk-gpu $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

.PHONY: all
DEPENDS := $(OFILES:.o=.d)
all: $(OUTPUT).nro
$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES)
ifneq ($(strip $(GEN_OFILES)),)
$(GEN_OFILES): CFLAGS := $(GEN_CFLAGS)
# The staged sources keep their mtimes, so a change of the lifted code's flags (PGO on or off, NGB_GEN_DEFS, ...)
# would otherwise reuse stale objects: they depend on a stamp holding GEN_CFLAGS (rewritten only when it changes)
# and on the profile's .gcda files.
ifneq ($(file < gen_cflags.txt),$(GEN_CFLAGS))
$(file > gen_cflags.txt,$(GEN_CFLAGS))
endif
$(GEN_OFILES): gen_cflags.txt $(if $(NGB_PGO_USE_ABS),$(wildcard $(NGB_PGO_USE_ABS)/*.gcda))
# src/gfx/render_scale.cpp throws on an unknown preset id (a programming error); with -fexceptions that is a
# terminate() instead of a compile error. Everything else keeps -fno-exceptions.
render_scale.o: CXXFLAGS += -fexceptions
endif
ifneq ($(strip $(NGB_FUNC_ORDER_ABS)),)
$(OUTPUT).elf: func_order.ld
func_order.ld: $(NGB_FUNC_ORDER_ABS)
	@{ echo '.text : { KEEP (*(.crt0)) }'; cat $<; } > $@
endif
-include $(DEPENDS)

endif

endif # APP selected
