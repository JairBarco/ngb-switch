# Host build, tests and bench for the guest-thread scheduler (macOS/Linux, clang or gcc). No Switch toolchain needed.
#   make -C src/sched test       build and run all tests with ASan + UBSan, both fiber backends
#   make -C src/sched tsan       build and run the tests with ThreadSanitizer (threads backend, plus asm with TSan fibers)
#   make -C src/sched bench      build the bench (-O2, no sanitizers) and run it; prints a table and writes CSV
#   make -C src/sched tools      ngb-sched-trace (run scenarios, diff/stats/json of traces)
# The Switch build of the same sources is the ngb-sched NRO of the root Makefile (APP=ngb-sched).
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
WARN := -Wall -Wextra -Wpedantic -Werror
CXXFLAGS ?= -std=c++17 -O1 -g $(WARN) $(SAN)
LDLIBS := -lpthread
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/sched

LIB_SRC := fiber.cpp scheduler.cpp trace.cpp ngb_sched_c.cpp scenarios.cpp
LIB_HDR := $(wildcard *.hpp) ngb_sched.h
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC))
TESTS := test_sched_core test_sched_waits test_sched_determinism test_sched_trace test_sched_device_wait test_sched_property

all: $(addprefix $(BUILD)/,$(TESTS)) $(BUILD)/ngb-sched-trace

$(BUILD)/obj/%.o: %.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbsched.a: $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbsched.a $(T)/sched_test.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) -I. $< $(BUILD)/libngbsched.a -o $@ $(LDLIBS)

$(BUILD)/ngb-sched-trace: $(T)/trace_tool.cpp $(BUILD)/libngbsched.a $(LIB_HDR)
	$(CXX) $(CXXFLAGS) -I. $< $(BUILD)/libngbsched.a -o $@ $(LDLIBS)

# detect_stack_use_after_return exercises ASan's fake stacks across fiber switches (gcc's default on Linux).
test: all
	@set -e; for t in $(TESTS); do ASAN_OPTIONS="detect_stack_use_after_return=1:$$ASAN_OPTIONS" "$(BUILD)/$$t"; done
	@$(MAKE) --no-print-directory replay-check

# Replay check through the CLI: the same scenario on both backends (where available) must give identical traces.
replay-check: $(BUILD)/ngb-sched-trace
	@set -e; for s in mixed frame_loop inversion; do \
	  $(BUILD)/ngb-sched-trace run $$s --backend asm -o $(BUILD)/replay-$$s-asm.csv && \
	  $(BUILD)/ngb-sched-trace run $$s --backend threads -o $(BUILD)/replay-$$s-threads.csv && \
	  $(BUILD)/ngb-sched-trace diff $(BUILD)/replay-$$s-asm.csv $(BUILD)/replay-$$s-threads.csv --mode exact; done

tsan:
	$(MAKE) --no-print-directory BUILD=build/tsan SAN="-fsanitize=thread" test

bench: build/bench/ngb-sched-bench
	build/bench/ngb-sched-bench --csv build/bench/bench.csv

build/bench/ngb-sched-bench: $(T)/bench_sched.cpp $(LIB_SRC) $(LIB_HDR)
	@mkdir -p build/bench
	$(CXX) -std=c++17 -O2 -g $(WARN) -I. $< $(LIB_SRC) -o $@ $(LDLIBS)

tools: $(BUILD)/ngb-sched-trace

clean:
	rm -rf build

.PHONY: all test tsan bench tools clean replay-check
