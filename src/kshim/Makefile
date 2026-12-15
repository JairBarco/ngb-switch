# Host build and tests for the kernel shim (macOS/Linux). No Switch toolchain needed.
#   make -C src/kshim test        build and run all host tests under ASan + UBSan
#   make -C src/kshim SAN=        same without sanitizers
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/kshim
P := ../platform

LIB_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp ke.cpp rtl.cpp \
           hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp sched_stub.cpp posix_vfs.cpp xbe_image.cpp
LIB_HDR := $(wildcard *.hpp) sched_iface.h exports.def $(P)/path_map.hpp
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC)) $(BUILD)/obj/path_map.o
TESTS := test_exports test_mm test_pool test_ob test_file_io test_time_sync test_rtl test_hal_misc test_dispatch test_binding test_io

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/obj/%.o: %.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/obj/path_map.o: $(P)/path_map.cpp $(P)/path_map.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbkshim.a: $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbkshim.a $(T)/kshim_test.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"$*"' -I. $< $(BUILD)/libngbkshim.a -o $@

test: all
	@set -e; for t in $(TESTS); do "$(CURDIR)/$(BUILD)/$$t"; done
	@python3 $(T)/check_coverage.py

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
