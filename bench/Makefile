# ngb-bench host build (macOS / Linux, clang or gcc). Synthetic kernels only, no game data.
#   make                          build the default flag set (ref_nx)
#   make FLAGSET=lto              build one flag set into ../build/bench/<flagset>/ngb-bench
#   make all-flagsets             build every non-PGO flag set
#   make smoke                    quick run of the default build (checksums must all match)
#   scripts/run_host.sh           full proxy campaign (all flag sets, PGO, interleaved rounds)
# SPDX-License-Identifier: GPL-3.0-or-later

CC ?= cc
FLAGSET ?= ref_nx
PGO ?=
PROFILE ?=
BUILDROOT ?= ../build/bench
OUT := $(BUILDROOT)/$(FLAGSET)$(if $(PGO),-pgo)

IS_CLANG := $(shell $(CC) --version 2>/dev/null | grep -qi clang && echo 1)
ARCH := $(shell uname -m)
GIT_COMMIT := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo unknown)

# NX (ngbrecomp-nx) builds game code with these; they are the reference (PERFORMANCE.md lever 13).
SAFE := -fno-strict-aliasing -fwrapv -ffp-contract=off
# PGO: gen and use builds share one object directory (<flagset>-pgo). clang reads the merged
# profile given in PROFILE; gcc finds its .gcda files next to the objects (scripts/run_host.sh
# deletes the .o files, not the .gcda, between the two builds).
ifeq ($(IS_CLANG),1)
  LTO_THIN := -flto=thin
  PGO_GEN := -fprofile-instr-generate
  PGO_USE := -fprofile-instr-use=$(PROFILE)
else
  LTO_THIN := -flto=auto
  PGO_GEN := -fprofile-generate -fprofile-update=single
  PGO_USE := -fprofile-use -fprofile-correction -Wno-missing-profile
endif
ifeq ($(ARCH),arm64)
  A57 := -mcpu=cortex-a57
  ARMV8 := -march=armv8-a
else ifeq ($(ARCH),aarch64)
  A57 := -mcpu=cortex-a57
  ARMV8 := -march=armv8-a+crc+crypto
else
  A57 :=
  ARMV8 :=
endif

FS_ref_nx       := -O2 $(SAFE)
FS_ref_nx_ctl   := -O2 $(SAFE)
FS_o3           := -O3 $(SAFE)
FS_o2_strict    := -O2 -fwrapv -ffp-contract=off
FS_o2_nowrapv   := -O2 -fno-strict-aliasing -ffp-contract=off
FS_o2_fpfast    := -O2 -fno-strict-aliasing -fwrapv -ffp-contract=fast
FS_a57          := -O2 $(SAFE) $(A57)
FS_armv8        := -O2 $(SAFE) $(ARMV8)
FS_lto_thin     := -O2 $(SAFE) $(LTO_THIN)
FS_lto          := -O2 $(SAFE) -flto
FS_nosi         := -O2 $(SAFE) -fno-semantic-interposition
FS_o3_lto       := -O3 $(SAFE) -flto
# frame pointers kept for the x29-chain sampling profiler (PERFORMANCE.md 2.1); always on for macOS arm64
FS_fp           := -O2 $(SAFE) -fno-omit-frame-pointer
# recipe_v1 = ADR 0009 default (keep in sync with docs/adr/0009-optimisation-recipe-v1.md)
FS_recipe_v1    := -O2 $(SAFE) -flto -fno-semantic-interposition -fno-omit-frame-pointer

ALL_FLAGSETS := ref_nx ref_nx_ctl o3 o2_strict o2_nowrapv o2_fpfast a57 armv8 lto_thin lto nosi o3_lto fp recipe_v1

ifeq ($(origin FS_$(FLAGSET)),undefined)
  $(error unknown FLAGSET '$(FLAGSET)'; one of: $(ALL_FLAGSETS))
endif

OPT := $(FS_$(FLAGSET))
ifeq ($(PGO),gen)
  OPT += $(PGO_GEN)
  LDPGO := $(PGO_GEN)
else ifeq ($(PGO),use)
  OPT += $(PGO_USE)
endif

WARN := -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable \
        -Wno-unused-but-set-variable
CFLAGS_COMMON := -std=gnu11 -g0 -DNDEBUG $(WARN) -DNGB_GIT_COMMIT=\"$(GIT_COMMIT)\" \
                 -DNGB_FLAGSET=\"$(FLAGSET)$(if $(filter use,$(PGO)),+pgo)$(if $(filter gen,$(PGO)),+pgogen)\"
LDLIBS := -lm -lpthread

SRC := src/main_host.c src/platform_host.c src/harness.c src/guest.c src/k1_mem.c src/k2_regs.c \
       src/k3_calls.c src/k3_part0.c src/k3_part1.c src/k3_part2.c src/k3_part3.c src/k4_leaves.c \
       src/k4_icall.c src/k5_flags.c src/k6_x87.c src/k7_sched.c src/k8_threads.c src/mix.c
NOLTO_SRC := src/k2_pinned.c
ASM := src/fiber_a64.S
OBJ := $(SRC:src/%.c=$(OUT)/%.o) $(NOLTO_SRC:src/%.c=$(OUT)/%.o) $(ASM:src/%.S=$(OUT)/%.o)
HDR := $(wildcard src/*.h src/*.inc)

.PHONY: all all-flagsets smoke clean list
all: $(OUT)/ngb-bench

$(OUT)/ngb-bench: $(OBJ)
	$(CC) $(OPT) $(LDPGO) -o $@ $(OBJ) $(LDLIBS)

$(OUT)/%.o: src/%.c $(HDR) Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) $(OPT) -c -o $@ $<

$(OUT)/k2_pinned.o: src/k2_pinned.c $(HDR) Makefile
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS_COMMON) $(filter-out -flto%,$(OPT)) -fno-lto -c -o $@ $<

$(OUT)/%.o: src/%.S Makefile
	@mkdir -p $(OUT)
	$(CC) $(filter-out -flto% -fprofile%,$(OPT)) -c -o $@ $<

all-flagsets:
	@for fs in $(ALL_FLAGSETS); do $(MAKE) --no-print-directory FLAGSET=$$fs || exit 1; done

smoke: $(OUT)/ngb-bench
	$(OUT)/ngb-bench --reps 2 --warmup 1 --scale 0.05 --out $(OUT)/smoke.csv
	python3 scripts/check_csv.py $(OUT)/smoke.csv

list: $(OUT)/ngb-bench
	$(OUT)/ngb-bench --list

clean:
	rm -rf $(BUILDROOT)
