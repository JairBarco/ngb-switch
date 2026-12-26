# Host build and tests for the Xbox MMIO device models on the ADR 0018 bus (NV2A, APU, AC97). No Switch toolchain.
#   make -C src/devices test     build and run the tests under ASan + UBSan
#   make -C src/devices SAN=     same without sanitizers
#   make -C src/devices tsan     the NV2A pusher tests under ThreadSanitizer (ADR 0033: required for the async pusher)
#                                (test and tsan run the async pusher tests twice: fixed spins, then NGB_TEST_PUSHER_PARK=1;
#                                and again with NGB_TEST_PUSHER_FAST=1, the runs of plain methods of NGB_PUSHER_FAST)
#   make -C src/devices bench    NV2A push-buffer parse cost per gameplay-shaped frame, -O2 (ADR 0033 host proxy)
# test_devices_real takes real CPU faults on arm64 Linux/macOS and reports a skip elsewhere. test_devices_kshim links
# the kernel shim to check the device table (MmMapIoSpace). Design: docs/architecture/RENDERER.md section 18.
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
LDLIBS := -lpthread
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/devices
M := ../platform/mem
K := ../kshim
P := ../platform
INC := -I. -I$(M) -I$(P)

DEV_SRC := ac97.cpp apu.cpp apu_mixer.cpp apu_audio.cpp nv2a.cpp stub_device.cpp usb_ohci.cpp xid_gamepad.cpp xbox_devices.cpp
MEM_SRC := a64_ldst.cpp mmio_bus.cpp mmio_fault.cpp posix_fault_host.cpp
PLAT_SRC := xbox_pad_bridge.cpp input_map.cpp adpcm_xbox.cpp audio_mixer.cpp audio_resample.cpp audio_ring.cpp audio_sink.cpp
KSHIM_SRC := diag.cpp guest_mem.cpp mm.cpp pool.cpp ob.cpp vfs.cpp exports.cpp kernel.cpp file_io.cpp open_prefetch.cpp ke.cpp rtl.cpp \
             hal.cpp xcrypt.cpp dispatch.cpp binding.cpp io.cpp sched_stub.cpp
HDR := $(wildcard *.hpp $(M)/*.hpp) $(wildcard $(P)/audio_*.hpp $(P)/adpcm_xbox.hpp)
KHDR := $(wildcard $(K)/*.hpp) $(K)/sched_iface.h $(K)/exports.def $(P)/path_map.hpp
OBJ := $(patsubst %.cpp,$(BUILD)/obj/dev_%.o,$(DEV_SRC)) $(patsubst %.cpp,$(BUILD)/obj/mem_%.o,$(MEM_SRC)) \
       $(patsubst %.cpp,$(BUILD)/obj/plat_%.o,$(PLAT_SRC))
KOBJ := $(patsubst %.cpp,$(BUILD)/obj/kshim_%.o,$(KSHIM_SRC)) $(BUILD)/obj/path_map.o
TESTS := test_devices test_devices_pfifo test_devices_real test_devices_kshim test_devices_usb test_apu_audio test_apu_quality \
         test_devices_pusher_async test_devices_ready_gate test_devices_pusher_fast
# Threaded tests TSan checks (the real-fault test is left out: TSan and the SIGSEGV handler do not mix).
TSAN_TESTS := test_devices_pfifo test_devices_pusher_async test_devices_ready_gate test_devices_pusher_fast

all: $(addprefix $(BUILD)/,$(TESTS))

$(BUILD)/obj/dev_%.o: %.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/plat_%.o: $(P)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/mem_%.o: $(M)/%.cpp $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) $(INC) -c $< -o $@
$(BUILD)/obj/kshim_%.o: $(K)/%.cpp $(KHDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/path_map.o: $(P)/path_map.cpp $(P)/path_map.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbdev.a: $(OBJ)
	rm -f $@
	ar rcs $@ $^
$(BUILD)/libngbkshim.a: $(KOBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_devices_kshim: $(T)/test_devices_kshim.cpp $(BUILD)/libngbdev.a $(BUILD)/libngbkshim.a $(HDR) $(KHDR)
	$(CXX) $(CXXFLAGS) $(INC) -I$(K) -DNGB_TEST_NAME='"devices_kshim"' $< $(BUILD)/libngbdev.a $(BUILD)/libngbkshim.a -o $@ $(LDLIBS)
$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbdev.a $(T)/../platform/check.hpp $(HDR)
	$(CXX) $(CXXFLAGS) $(INC) -DNGB_TEST_NAME='"$*"' $< $(BUILD)/libngbdev.a -o $@ $(LDLIBS)

test: all
	@set -e; for t in $(TESTS); do "$(CURDIR)/$(BUILD)/$$t"; done
	NGB_TEST_PUSHER_PARK=1 "$(CURDIR)/$(BUILD)/test_devices_pusher_async"
	NGB_TEST_PUSHER_FAST=1 "$(CURDIR)/$(BUILD)/test_devices_pfifo"
	NGB_TEST_PUSHER_FAST=1 "$(CURDIR)/$(BUILD)/test_devices_pusher_async"

tsan:
	$(MAKE) --no-print-directory BUILD=build/tsan SAN="-fsanitize=thread" $(addprefix build/tsan/,$(TSAN_TESTS))
	@set -e; for t in $(TSAN_TESTS); do TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/$$t"; done
	NGB_TEST_PUSHER_PARK=1 TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/test_devices_pusher_async"
	NGB_TEST_PUSHER_FAST=1 TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/test_devices_pusher_async"

bench:
	$(MAKE) --no-print-directory BUILD=build/bench SAN= CXXFLAGS="-std=c++17 -O2 -g -Wall -Wextra -Werror" \
		build/bench/libngbdev.a
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror $(INC) $(T)/bench_nv2a_pusher.cpp build/bench/libngbdev.a \
		-o build/bench/bench_nv2a_pusher $(LDLIBS)
	"$(CURDIR)/build/bench/bench_nv2a_pusher"

clean:
	rm -rf $(BUILD)

.PHONY: all test tsan bench clean
