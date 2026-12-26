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

LIB_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp open_prefetch.cpp ke.cpp rtl.cpp \
           hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp sched_stub.cpp posix_vfs.cpp archive_vfs.cpp xbe_image.cpp
LIB_HDR := $(wildcard *.hpp) sched_iface.h exports.def $(P)/path_map.hpp
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC)) $(BUILD)/obj/path_map.o
TESTS := test_exports test_mm test_pool test_ob test_file_io test_time_sync test_rtl test_hal_misc test_dispatch test_binding test_io \
         test_io_prefetch test_io_async test_wait_watch test_io_request
# Per-scene open-sequence prefetch (open_prefetch.cpp, opt-in NGB_IO_OPEN_PREFETCH): its test and the offline learner.
TESTS += test_open_prefetch

# ZpackVfs (ADR 0020) needs libzstd: the host's for tests (Homebrew, /usr/local or the distro's libzstd-dev), the
# switch-libzstd portlib on the console. Without zstd.h the zpack test and bench are skipped with a message.
ZSTD_PREFIX ?= $(firstword $(foreach d,/opt/homebrew /usr/local /usr,$(if $(wildcard $(d)/include/zstd.h),$(d))))
ifneq ($(ZSTD_PREFIX),)
ZSTD_CFLAGS := $(if $(filter /usr,$(ZSTD_PREFIX)),,-I$(ZSTD_PREFIX)/include)
ZSTD_LIBS := $(if $(filter /usr,$(ZSTD_PREFIX)),,-L$(ZSTD_PREFIX)/lib) -lzstd
ZTESTS := test_zpack_vfs test_archive_vfs test_zpack_v2
endif

all: $(addprefix $(BUILD)/,$(TESTS) $(ZTESTS))

$(BUILD)/obj/zpack_vfs.o: zpack_vfs.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -c $< -o $@

$(BUILD)/test_zpack_vfs: $(T)/test_zpack_vfs.cpp $(T)/zpack_writer.hpp $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a \
                         $(T)/kshim_test.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -DNGB_TEST_NAME='"zpack_vfs"' -I. $< $(BUILD)/obj/zpack_vfs.o \
	    $(BUILD)/libngbkshim.a $(ZSTD_LIBS) -pthread -o $@

$(BUILD)/test_archive_vfs: $(T)/test_archive_vfs.cpp $(T)/zpack_writer.hpp $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a \
                           $(T)/kshim_test.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -DNGB_TEST_NAME='"archive_vfs"' -I. $< $(BUILD)/obj/zpack_vfs.o \
	    $(BUILD)/libngbkshim.a $(ZSTD_LIBS) -pthread -o $@

# ADR 0034 (zpack v2): reference and duplicate blocks.
$(BUILD)/test_zpack_v2: $(T)/test_zpack_v2.cpp $(T)/zpack_writer.hpp $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a \
                        $(T)/kshim_test.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -DNGB_TEST_NAME='"zpack_v2"' -DNGB_ZPACK_V2_TESTS=1 -I. $< $(BUILD)/obj/zpack_vfs.o \
	    $(BUILD)/libngbkshim.a $(ZSTD_LIBS) -pthread -o $@

# Host dry run of a console package (`ngb package --verify --dry-run`): the kernel's file layer over ZpackVfs over the
# POSIX backend, reading a package's game/ folder. make -C src/kshim BUILD=<dir> SAN= <dir>/pkg_dryrun
$(BUILD)/pkg_dryrun: $(T)/pkg_dryrun.cpp $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a $(LIB_HDR)
	@test -n "$(ZSTD_PREFIX)" || { echo "pkg_dryrun: no zstd.h found; install libzstd-dev or set ZSTD_PREFIX"; exit 1; }
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -I. $< $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a $(ZSTD_LIBS) -pthread -o $@

# Decode microbench (host proxy, ADR 0020): make -C src/kshim bench SAN= CXXFLAGS='-std=c++17 -O2'
$(BUILD)/bench_zpack: $(T)/bench_zpack.cpp $(T)/zpack_writer.hpp $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a
	$(CXX) $(CXXFLAGS) $(ZSTD_CFLAGS) -I. $< $(BUILD)/obj/zpack_vfs.o $(BUILD)/libngbkshim.a $(ZSTD_LIBS) -o $@

bench: $(BUILD)/bench_zpack
	"$(CURDIR)/$(BUILD)/bench_zpack"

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
	$(CXX) $(CXXFLAGS) -DNGB_TEST_NAME='"$*"' -I. $< $(BUILD)/libngbkshim.a -pthread -o $@

test: all
	@set -e; for t in $(TESTS) $(ZTESTS); do "$(CURDIR)/$(BUILD)/$$t"; done
	@$(if $(ZTESTS),:,echo "zpack_vfs: SKIPPED (no zstd.h found; install libzstd-dev or set ZSTD_PREFIX)")
	@python3 $(T)/check_coverage.py

clean:
	rm -rf $(BUILD)

.PHONY: all test bench clean

$(BUILD)/test_open_prefetch: $(T)/test_open_prefetch.cpp open_prefetch.cpp open_prefetch.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. -I$(T) $(T)/test_open_prefetch.cpp open_prefetch.cpp -o $@ -lpthread

$(BUILD)/ngb-open-prefetch-learn: $(T)/open_prefetch_learn.cpp open_prefetch.cpp open_prefetch.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/open_prefetch_learn.cpp open_prefetch.cpp -o $@
