# Host build and integration tests of the kernel shim on the real scheduler (macOS/Linux, clang or gcc).
#   make -C src/glue test     ASan + UBSan, both fiber backends (asm where available, threads)
#   make -C src/glue tsan     ThreadSanitizer, threads backend (the one TSan can check end to end)
#   make -C src/glue SAN=     same tests without sanitizers
# Design: docs/architecture/KSHIM_SCHED_GLUE.md, ADR 0017. Synthetic guest programs only: no game data.
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
WARN := -Wall -Wextra -Wpedantic -Werror
CXXFLAGS ?= -std=c++17 -O1 -g $(WARN) $(SAN)
LDLIBS := -lpthread
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/glue
S := ../sched
K := ../kshim
P := ../platform
D := ../devices
M := ../platform/mem
INC := -I. -I$(S) -I$(K) -I$(D) -I$(M)

SCHED_SRC := fiber.cpp scheduler.cpp trace.cpp ngb_sched_c.cpp
KSHIM_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp open_prefetch.cpp ke.cpp rtl.cpp \
             hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp
GLUE_SRC := sched_adapter.cpp guest_seh.cpp vblank.cpp
DEV_SRC := nv2a.cpp
HDR := $(wildcard *.h *.hpp $(S)/*.hpp $(S)/*.h $(K)/*.hpp $(K)/*.h $(D)/*.hpp) $(M)/mmio_bus.hpp $(K)/exports.def \
       $(P)/path_map.hpp
OBJ := $(patsubst %.cpp,$(BUILD)/obj/sched_%.o,$(SCHED_SRC)) $(patsubst %.cpp,$(BUILD)/obj/kshim_%.o,$(KSHIM_SRC)) \
       $(patsubst %.cpp,$(BUILD)/obj/glue_%.o,$(GLUE_SRC)) $(patsubst %.cpp,$(BUILD)/obj/dev_%.o,$(DEV_SRC)) \
       $(BUILD)/obj/path_map.o $(BUILD)/obj/pause.o
TESTS := test_glue_exports test_glue_game test_glue_interrupts test_glue_service

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/obj/sched_%.o: $(S)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/kshim_%.o: $(K)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/dev_%.o: $(D)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/glue_%.o: %.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/path_map.o: $(P)/path_map.cpp $(P)/path_map.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

# The overlay's pause gate (test_glue_service parks a guest at the service tick with it).
$(BUILD)/obj/pause.o: ../overlay/pause.cpp ../overlay/pause.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbglue.a: $(OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbglue.a $(T)/glue_test.hpp $(HDR)
	$(CXX) $(CXXFLAGS) $(INC) -DNGB_TEST_NAME='"$*"' $< $(BUILD)/libngbglue.a -o $@ $(LDLIBS)

# detect_stack_use_after_return exercises ASan's fake stacks across fiber switches (as src/sched does).
test: all
	@set -e; for t in $(TESTS); do ASAN_OPTIONS="detect_stack_use_after_return=1:$$ASAN_OPTIONS" "$(BUILD)/$$t"; done

tsan:
	$(MAKE) --no-print-directory BUILD=build/tsan SAN="-fsanitize=thread" all
	@set -e; for t in $(TESTS); do NGB_SCHED_BACKENDS=threads "build/tsan/$$t"; done

clean:
	rm -rf build

.PHONY: all test tsan clean
