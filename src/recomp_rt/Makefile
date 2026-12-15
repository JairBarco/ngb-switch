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
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/recomp_rt
F := ../../tests/fixtures/synthetic_lift
K := ../kshim
P := ../platform
INC := -I. -I$(K) -I$(F) -I../../tests

KSHIM_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp ke.cpp rtl.cpp \
             hal.cpp xcrypt.cpp dispatch.cpp binding.cpp sched_stub.cpp
HDR := ngb_rt.h $(wildcard $(K)/*.hpp $(K)/*.h) $(K)/exports.def $(F)/fixture_types.h
OBJ := $(patsubst %.cpp,$(BUILD)/obj/kshim_%.o,$(KSHIM_SRC)) $(BUILD)/obj/path_map.o $(BUILD)/obj/rt_runtime.o \
       $(BUILD)/obj/rt_gen_bridge.o $(BUILD)/obj/fixture_prog.o $(BUILD)/obj/fixture_tables.o

all: $(BUILD)/test_rt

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
$(BUILD)/obj/fixture_%.o: $(F)/fixture_%.c $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CC) $(CFLAGS) -I$(F) -c $< -o $@

$(BUILD)/test_rt: $(T)/test_rt.cpp $(OBJ) $(HDR)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"test_rt"' $(INC) $< $(OBJ) -o $@ $(LDLIBS)

test: all
	"$(CURDIR)/$(BUILD)/test_rt"

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
