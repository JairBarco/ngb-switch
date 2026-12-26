# ngb-rt-bench: runtime hot-path benchmarks for gate G0 (ADR 0021). Host only (macOS/Linux, clang or gcc).
#   make -C bench/runtime bench     build at -O2 (no sanitizers) and run; table on stdout, CSV in build/rt-bench.csv
#   make -C bench/runtime test      GuestMemFast vs GuestMemory equivalence test under ASan + UBSan
#   make -C bench/runtime g0        bench + ngb-sched-bench + budget check (what the CI job "perf g0" runs)
# Links the kernel shim and platform sources read-only; it never changes them. Synthetic data only.
CXX ?= c++
WARN := -Wall -Wextra -Wpedantic -Werror
OPT ?= -O2 -g
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
BUILD ?= build
ROUNDS ?= 7
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
K := ../../src/kshim
P := ../../src/platform
PF := ../../src/perf
KSRC := $(addprefix $(K)/,diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp open_prefetch.cpp \
        ke.cpp rtl.cpp hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp sched_stub.cpp) $(P)/path_map.cpp
ASRC := $(addprefix $(P)/,audio_mixer.cpp audio_resample.cpp audio_ring.cpp adpcm_xbox.cpp)
INC := -I$(K) -I$(P) -I$(PF) -I.
HDR := $(wildcard $(K)/*.hpp) $(K)/exports.def $(PF)/guest_mem_fast.hpp rt_cc.hpp

all: $(BUILD)/ngb-rt-bench $(BUILD)/test_guest_mem_fast

$(BUILD)/ngb-rt-bench: rt_bench.cpp rt_cc.cpp rt_cc_callee.cpp $(KSRC) $(ASRC) $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 $(OPT) $(WARN) $(INC) rt_bench.cpp rt_cc.cpp rt_cc_callee.cpp $(KSRC) $(ASRC) -o $@ -lpthread

$(BUILD)/test_guest_mem_fast: ../../tests/perf/test_guest_mem_fast.cpp $(K)/guest_mem.cpp $(K)/diag.cpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O1 -g $(WARN) $(SAN) -DNGB_TEST_NAME='"perf_guest_mem_fast"' $(INC) \
	  ../../tests/perf/test_guest_mem_fast.cpp $(K)/guest_mem.cpp $(K)/diag.cpp -o $@

test: $(BUILD)/test_guest_mem_fast
	$(BUILD)/test_guest_mem_fast

bench: $(BUILD)/ngb-rt-bench
	$(BUILD)/ngb-rt-bench --rounds $(ROUNDS) --csv $(BUILD)/rt-bench.csv

smoke: $(BUILD)/ngb-rt-bench
	$(BUILD)/ngb-rt-bench --quick --csv $(BUILD)/rt-smoke.csv

g0: test bench
	$(MAKE) -C ../../src/sched build/bench/ngb-sched-bench CXX=$(CXX)
	../../src/sched/build/bench/ngb-sched-bench --rounds $(ROUNDS) --csv $(BUILD)/sched-bench.csv
	@# One automatic rerun of both benches before failing: a shared runner can have one noisy run. A real regression
	@# fails twice; the report of the run that decides is what build/g0-report.md holds.
	@python3 ../scripts/check_budgets.py --budgets budgets.json --out $(BUILD)/g0-report.md $(BUILD)/rt-bench.csv $(BUILD)/sched-bench.csv \
	 || { echo "G0 check failed once; rerunning both benches once before failing"; \
	      $(BUILD)/ngb-rt-bench --rounds $(ROUNDS) --csv $(BUILD)/rt-bench.csv && \
	      ../../src/sched/build/bench/ngb-sched-bench --rounds $(ROUNDS) --csv $(BUILD)/sched-bench.csv && \
	      python3 ../scripts/check_budgets.py --budgets budgets.json --out $(BUILD)/g0-report.md $(BUILD)/rt-bench.csv $(BUILD)/sched-bench.csv; }

clean:
	rm -rf $(BUILD)

.PHONY: all test bench smoke g0 clean
