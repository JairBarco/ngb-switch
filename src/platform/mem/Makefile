# Host build and tests for the guest-memory MMIO fault path (ADR 0018). No Switch toolchain needed.
#   make -C src/platform/mem test     build and run the tests under ASan + UBSan
#   make -C src/platform/mem SAN=     same without sanitizers
# test_posix_fault takes real CPU faults on arm64 Linux/macOS and reports a skip elsewhere.
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
LDLIBS := -lpthread
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../../tests/platform/mem

LIB_SRC := a64_ldst.cpp mmio_bus.cpp mmio_fault.cpp posix_fault_host.cpp guest_space.cpp mem_budget.cpp
LIB_HDR := $(wildcard *.hpp)
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC))
TESTS := test_a64_ldst test_mmio_fault test_posix_fault test_mem_budget test_page_track

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/obj/%.o: %.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbmem.a: $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbmem.a $(T)/../check.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"$*"' -I. $< $(BUILD)/libngbmem.a -o $@ $(LDLIBS)

test: all
	@set -e; for t in $(TESTS); do "$(CURDIR)/$(BUILD)/$$t"; done

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
