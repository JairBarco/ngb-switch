# Host build and test of the lifted-code runtime (macOS/Linux) on the synthetic lift fixture. No Switch toolchain,
# no game data.
#   make -C src/recomp_rt test     ASan + UBSan
#   make -C src/recomp_rt SAN=     without sanitizers
# The Switch build of the same files is the top-level Makefile (APP=ngb-switch with NGB_GEN_DIR). ADR 0022.
CC ?= cc
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
WARN := -Wall -Wextra -Werror
CXXFLAGS ?= -std=c++17 -O1 -g $(WARN) -Wpedantic $(SAN)
CFLAGS ?= -std=gnu11 -O1 -g $(WARN) -fno-strict-aliasing -fwrapv $(SAN)
LDLIBS := -lpthread
# PERF=1|2 builds the gate G1 counters in (ngb_perf.h); off by default. `make perf-test` = PERF=2 in build-perf.
PERF ?=
ifneq ($(PERF),)
CXXFLAGS += -DNGB_PERF=$(PERF)
CFLAGS += -DNGB_PERF=$(PERF)
endif
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/recomp_rt
F := ../../tests/fixtures/synthetic_lift
K := ../kshim
P := ../platform
S := ../sched
G := ../glue
D := ../devices
M := ../platform/mem
INC := -I. -I$(K) -I$(F) -I../../tests
BOOT_INC := $(INC) -I$(S) -I$(G) -I$(D) -I$(M) -I$(P)

KSHIM_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp open_prefetch.cpp ke.cpp rtl.cpp \
             hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp sched_stub.cpp
BOOT_SRC := $(S)/fiber.cpp $(S)/scheduler.cpp $(S)/trace.cpp $(S)/ngb_sched_c.cpp $(G)/sched_adapter.cpp \
            $(G)/guest_seh.cpp $(G)/vblank.cpp $(D)/nv2a.cpp $(D)/ac97.cpp $(D)/apu.cpp $(D)/stub_device.cpp $(P)/xbox_pad_bridge.cpp $(P)/input_map.cpp $(D)/usb_ohci.cpp $(D)/xid_gamepad.cpp $(D)/xbox_devices.cpp \
            $(M)/a64_ldst.cpp $(M)/mmio_bus.cpp $(M)/mmio_fault.cpp $(M)/posix_fault_host.cpp $(M)/guest_space.cpp \
            $(M)/mem_budget.cpp $(K)/posix_vfs.cpp $(K)/archive_vfs.cpp $(K)/xbe_image.cpp rt_fibers.cpp rt_boot.cpp
# The fiber backend and the XAPI fiber runtime are part of every test (the fixture's SwitchToFiber wrapper calls it).
FIBER_OBJ := $(BUILD)/obj/boot_fiber.o $(BUILD)/obj/boot_rt_fibers.o
BOOT_OBJ := $(filter-out $(FIBER_OBJ),$(patsubst %.cpp,$(BUILD)/obj/boot_%.o,$(notdir $(BOOT_SRC))))
vpath %.cpp $(S) $(G) $(D) $(M) $(K) $(P)
HDR := ngb_rt.h ngb_perf.h ngb_gen_prelude.h ngb_gen_sse.h ngb_gen_mmx.h $(wildcard $(K)/*.hpp $(K)/*.h) $(K)/exports.def $(F)/fixture_types.h
OBJ := $(patsubst %.cpp,$(BUILD)/obj/kshim_%.o,$(KSHIM_SRC)) $(BUILD)/obj/path_map.o $(BUILD)/obj/rt_runtime.o \
       $(BUILD)/obj/rt_gen_bridge.o $(BUILD)/obj/fixture_prog.o $(BUILD)/obj/fixture_tables.o \
       $(BUILD)/obj/fixture_entry.o $(BUILD)/obj/fixture_mmio.o $(FIBER_OBJ)

all: $(BUILD)/test_game_speed $(BUILD)/test_rt $(BUILD)/test_boot $(BUILD)/test_fibers $(BUILD)/test_sse $(BUILD)/test_sse_dyn $(BUILD)/test_mmx $(BUILD)/test_console_mem $(BUILD)/test_mv $(BUILD)/test_hk
all: $(BUILD)/test_console_mem_global $(BUILD)/test_console_mem_verify  # the ADR 0041 off switches

$(BUILD)/obj/kshim_%.o: $(K)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/path_map.o: $(P)/path_map.cpp $(P)/path_map.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/rt_runtime.o: rt_runtime.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/rt_gen_bridge.o: rt_gen_bridge.c $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CC) $(CFLAGS) $(INC) -DNGB_GEN_TYPES_H='"fixture_types.h"' -c $< -o $@
# The fixture is compiled as the game builds compile a lift: with the prelude force-included (ngb_gen_prelude.h).
$(BUILD)/obj/fixture_%.o: $(F)/fixture_%.c $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CC) $(CFLAGS) -I$(F) -DNGB_GEN_TYPES_H='"fixture_types.h"' -include ngb_gen_prelude.h -c $< -o $@

$(BUILD)/obj/boot_%.o: %.cpp $(HDR) $(wildcard $(S)/*.hpp $(G)/*.hpp $(G)/*.h $(D)/*.hpp $(M)/*.hpp) rt_boot.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(BOOT_INC) -c $< -o $@

$(BUILD)/test_boot: $(T)/test_boot.cpp $(OBJ) $(BOOT_OBJ) $(HDR)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"test_boot"' $(BOOT_INC) $< $(BOOT_OBJ) $(OBJ) -o $@ $(LDLIBS)

$(BUILD)/test_game_speed: $(T)/test_game_speed.cpp game_speed.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"test_game_speed"' -I. $< -o $@

$(BUILD)/test_rt: $(T)/test_rt.cpp $(OBJ) $(HDR)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"test_rt"' $(INC) $< $(OBJ) -o $@ $(LDLIBS)

$(BUILD)/test_fibers: $(T)/test_fibers.cpp $(OBJ) $(HDR) rt_fibers.hpp
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"test_fibers"' $(BOOT_INC) $< $(OBJ) -o $@ $(LDLIBS)

# Packed SSE helpers (ngb_gen_sse.h, ADR 0030 item 4): NEON against the x86 reference on AArch64, the reference
# against the processor's own SSE on x86-64; static MXCSR and the DAZ/FTZ (NGB_SSE_MXCSR_DYNAMIC) build.
$(BUILD)/test_sse: $(T)/test_sse.c ngb_gen_sse.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -ffp-contract=off -I. $< -o $@ -lm
$(BUILD)/test_sse_dyn: $(T)/test_sse.c ngb_gen_sse.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -ffp-contract=off -DNGB_SSE_MXCSR_DYNAMIC=1 -I. $< -o $@ -lm

# MMX helpers (ngb_gen_mmx.h): NEON against the scalar model on AArch64, the model against the processor on x86-64.
$(BUILD)/test_mmx: $(T)/test_mmx.c ngb_gen_mmx.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -I. $< -o $@

# Movie decoder kernels (ADR 0037 gate G1): each stage alone (NGB_MV_KERNEL_ONLY: no hook, no runtime) against
# its reference; the NEON bodies on AArch64, the portable bodies elsewhere.
MV_SRC := ngb_mv_colour.cpp ngb_mv_coeffs.cpp ngb_mv_idct.cpp ngb_mv_mc.cpp ngb_mv_mb.cpp
$(BUILD)/test_mv: $(T)/test_mv.cpp $(MV_SRC) ngb_mv_kernels.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffp-contract=off -DNGB_MV_KERNEL_ONLY=1 -I. $< $(MV_SRC) -o $@

test-mv: $(BUILD)/test_mv
	"$(CURDIR)/$(BUILD)/test_mv"

# Gameplay hot-function hooks (gate G1): the pure stages (NGB_HK_STAGE_ONLY) against references from the instruction
# semantics, synthetic values only.
$(BUILD)/test_hk: $(T)/test_hk.cpp ngb_hk.cpp ngb_hk.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -ffp-contract=off -DNGB_HK_STAGE_ONLY=1 -I. $< ngb_hk.cpp -o $@

test-hk: $(BUILD)/test_hk
	"$(CURDIR)/$(BUILD)/test_hk"

test-mmx: $(BUILD)/test_mmx
	"$(CURDIR)/$(BUILD)/test_mmx"

test-sse: $(BUILD)/test_sse $(BUILD)/test_sse_dyn
	"$(CURDIR)/$(BUILD)/test_sse"
	"$(CURDIR)/$(BUILD)/test_sse_dyn" 50000

# Console memory layout of the prelude (NGB_CONSOLE_MEM), with a small window and RAM so the test allocates little.
# Without the perf counters (PERF=2 turns g_xbox_mem_offset into a call; the test sets it).
$(BUILD)/test_console_mem: $(T)/test_console_mem.c $(T)/console_mem_types.h ngb_gen_prelude.h ngb_perf.h
	@mkdir -p $(BUILD)
	$(CC) $(filter-out -DNGB_PERF=%,$(CFLAGS)) -I. -I$(T) -DNGB_CONSOLE_MEM=1 -DNGB_CONSOLE_WINDOW=0x00100000u -DNGB_CONSOLE_RAM=0x00080000u \
	  -DNGB_GEN_TYPES_H='"console_mem_types.h"' -include ngb_gen_prelude.h $< -o $@
# The same with the ADR 0041 off switches: the guest base read from the global (NGB_BASE_LOCAL=0, R1), volatile
# guest memory (NGB_GUEST_VOLATILE=1, R2) and the whole-address range check (NGB_RANGE_BASE=0, R3b)
# separate window and alias tests (NGB_ALIAS_MASK=0, R4) and the per-use x87 control-word read (NGB_X87_PC_HOIST=0, R6).
$(BUILD)/test_console_mem_global: $(T)/test_console_mem.c $(T)/console_mem_types.h ngb_gen_prelude.h ngb_perf.h
	@mkdir -p $(BUILD)
	$(CC) $(filter-out -DNGB_PERF=%,$(CFLAGS)) -I. -I$(T) -DNGB_CONSOLE_MEM=1 -DNGB_CONSOLE_WINDOW=0x00100000u -DNGB_CONSOLE_RAM=0x00080000u \
	  -DNGB_BASE_LOCAL=0 -DNGB_GUEST_VOLATILE=1 -DNGB_RANGE_BASE=0 -DNGB_ALIAS_MASK=0 -DNGB_X87_PC_HOIST=0 -DNGB_GEN_TYPES_H='"console_mem_types.h"' -include ngb_gen_prelude.h $< -o $@
# And with every register-based range check verified against the full check (NGB_ELIDE_VERIFY=1, ADR 0041 R3b).
$(BUILD)/test_console_mem_verify: $(T)/test_console_mem.c $(T)/console_mem_types.h ngb_gen_prelude.h ngb_perf.h
	@mkdir -p $(BUILD)
	$(CC) $(filter-out -DNGB_PERF=%,$(CFLAGS)) -I. -I$(T) -DNGB_CONSOLE_MEM=1 -DNGB_CONSOLE_WINDOW=0x00100000u -DNGB_CONSOLE_RAM=0x00080000u \
	  -DNGB_RANGE_BASE=1 -DNGB_ELIDE_VERIFY=1 -DNGB_GEN_TYPES_H='"console_mem_types.h"' -include ngb_gen_prelude.h $< -o $@

test: all
	"$(CURDIR)/$(BUILD)/test_game_speed"
	"$(CURDIR)/$(BUILD)/test_console_mem"
	"$(CURDIR)/$(BUILD)/test_console_mem_global"
	"$(CURDIR)/$(BUILD)/test_console_mem_verify"
	"$(CURDIR)/$(BUILD)/test_sse"
	"$(CURDIR)/$(BUILD)/test_sse_dyn" 50000
	"$(CURDIR)/$(BUILD)/test_mmx"
	"$(CURDIR)/$(BUILD)/test_mv"
	"$(CURDIR)/$(BUILD)/test_hk"
	ASAN_OPTIONS="detect_stack_use_after_return=0:$$ASAN_OPTIONS" "$(CURDIR)/$(BUILD)/test_rt"
	ASAN_OPTIONS="detect_stack_use_after_return=0:$$ASAN_OPTIONS" "$(CURDIR)/$(BUILD)/test_fibers"
	NGB_SCHED_FAST=1 ASAN_OPTIONS="detect_stack_use_after_return=0:$$ASAN_OPTIONS" "$(CURDIR)/$(BUILD)/test_fibers"
	ASAN_OPTIONS="detect_stack_use_after_return=0:$$ASAN_OPTIONS" \
	  LSAN_OPTIONS="suppressions=$(T)/lsan.supp:$$LSAN_OPTIONS" "$(CURDIR)/$(BUILD)/test_boot"

perf-test:
	$(MAKE) PERF=2 BUILD=build-perf test

clean:
	rm -rf $(BUILD) build-perf

.PHONY: all test test-sse test-mmx test-mv test-hk perf-test clean
