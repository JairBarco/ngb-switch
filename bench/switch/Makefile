# ngb-bench NROs for Nintendo Switch homebrew (devkitA64 + libnx). Run inside the
# devkitpro/devkita64 image (see docs/BUILDING.md) or with a local devkitPro install:
#   make -C bench/switch              -> bench/switch/out/ngb-bench-<flagset>.nro for each flag set
#   make -C bench/switch FLAGSETS=nxref
# The repo path must not contain spaces (devkitPro Makefile limitation, docs/BUILDING.md).
# Written for this project; a few lines follow the libnx application template (switchbrew/switch-examples,
# public domain mark; docs/ATTRIBUTION.md). SPDX-License-Identifier: GPL-3.0-or-later
.SUFFIXES:
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif
include $(DEVKITPRO)/libnx/switch_rules

FLAGSETS ?= nxref o3 lto recipe_v1
GIT_COMMIT := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo unknown)

SAFE := -fno-strict-aliasing -fwrapv -ffp-contract=off
FS_nxref     := -O2 $(SAFE)
FS_o3        := -O3 $(SAFE)
FS_lto       := -O2 $(SAFE) -flto
# keep in sync with bench/Makefile FS_recipe_v1 and ADR 0009
FS_recipe_v1 := -O2 $(SAFE) -flto -fno-semantic-interposition -fno-omit-frame-pointer

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
SRCDIR := ../src
CSRC := harness.c guest.c k1_mem.c k2_regs.c k3_calls.c k3_part0.c k3_part1.c k3_part2.c \
        k3_part3.c k4_leaves.c k4_icall.c k5_flags.c k6_x87.c k7_sched.c k8_threads.c mix.c
NXSRC := main_nx.c platform_nx.c
WARN := -Wall -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable
HDR := $(wildcard $(SRCDIR)/*.h $(SRCDIR)/*.inc)

.PHONY: all clean
all:
	@for fs in $(FLAGSETS); do $(MAKE) --no-print-directory nro FS=$$fs || exit 1; done

ifneq ($(FS),)
OPT := $(FS_$(FS))
OBJDIR := build/$(FS)
OBJS := $(CSRC:%.c=$(OBJDIR)/%.o) $(NXSRC:%.c=$(OBJDIR)/%.o) $(OBJDIR)/k2_pinned.o $(OBJDIR)/fiber_a64.o
CFLAGS_NX := -g -std=gnu11 $(WARN) $(OPT) -ffunction-sections $(ARCH) -D__SWITCH__ \
             -I$(LIBNX)/include -I$(SRCDIR) -DNGB_GIT_COMMIT=\"$(GIT_COMMIT)\" -DNGB_FLAGSET=\"$(FS)\"
LDFLAGS_NX := -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) $(OPT)
ELF := out/ngb-bench-$(FS).elf

.PHONY: nro
nro: out/ngb-bench-$(FS).nro

$(OBJDIR)/%.o: $(SRCDIR)/%.c $(HDR) Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS_NX) -c -o $@ $<
$(OBJDIR)/%.o: %.c $(HDR) Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS_NX) -c -o $@ $<
$(OBJDIR)/k2_pinned.o: $(SRCDIR)/k2_pinned.c $(HDR) Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(filter-out -flto%,$(CFLAGS_NX)) -fno-lto -c -o $@ $<
$(OBJDIR)/fiber_a64.o: $(SRCDIR)/fiber_a64.S Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(ARCH) -c -o $@ $<

$(ELF): $(OBJS)
	@mkdir -p out
	$(CC) $(LDFLAGS_NX) -o $@ $(OBJS) -L$(LIBNX)/lib -lnx -lm
out/ngb-bench-$(FS).nacp:
	@mkdir -p out
	$(DEVKITPRO)/tools/bin/nacptool --create "ngb-bench $(FS)" "ngb-switch contributors" "1.0.0" $@
out/ngb-bench-$(FS).nro: $(ELF) out/ngb-bench-$(FS).nacp
	$(DEVKITPRO)/tools/bin/elf2nro $(ELF) $@ --icon=$(LIBNX)/default_icon.jpg --nacp=out/ngb-bench-$(FS).nacp
endif

clean:
	rm -rf build out
