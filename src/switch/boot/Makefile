# Host test of the game NRO's renderer hookup (game_frames.*): the PGRAPH tap, the Kelvin decoder and the CPU reference
# renderer on the synthetic streams (tests/gfx/nv_streams.hpp). The Switch build of this folder is ./Makefile's game
# branch; this file only builds the host test.
#   make -C src/switch/boot test      ASan + UBSan
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces.
T := ../../../tests/boot
G := ../../gfx
SRC := game_frames.cpp ../../pgraph/pgraph_tap.cpp ../../pgraph/render_split.cpp ../../pgraph/frame_capture.cpp ../../devices/nv2a.cpp \
       $(addprefix $(G)/,hash.cpp combiner.cpp combiner_glsl.cpp image.cpp render_scale.cpp nv_vertex_program.cpp \
       nv_texture.cpp nv_renderer.cpp kelvin.cpp nv_capture.cpp)
HDR := $(wildcard *.hpp) $(wildcard $(G)/*.hpp) ../../pgraph/pgraph_tap.hpp ../../pgraph/render_split.hpp ../../devices/nv2a.hpp

$(BUILD)/test_game_frames: $(T)/test_game_frames.cpp $(SRC) $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I../../platform/mem $(T)/test_game_frames.cpp $(SRC) -o $@ -lpthread

$(BUILD)/test_relaunch: $(T)/test_relaunch.cpp relaunch.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/test_relaunch.cpp -o $@

$(BUILD)/test_boot_progress: $(T)/test_boot_progress.cpp boot_progress.cpp boot_progress.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/test_boot_progress.cpp boot_progress.cpp -o $@ -lpthread

$(BUILD)/test_load_io: $(T)/test_load_io.cpp load_io.cpp load_io.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/test_load_io.cpp load_io.cpp -o $@

$(BUILD)/test_boot_exit: $(T)/test_boot_exit.cpp boot_exit.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/test_boot_exit.cpp -o $@

$(BUILD)/test_boot_fail_log: $(T)/test_boot_fail_log.cpp boot_fail_log.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -I. $(T)/test_boot_fail_log.cpp -o $@ -lpthread

test: $(BUILD)/test_game_frames $(BUILD)/test_relaunch $(BUILD)/test_boot_progress $(BUILD)/test_boot_exit $(BUILD)/test_boot_fail_log $(BUILD)/test_load_io
	@cd $(T) && "$(CURDIR)/$(BUILD)/test_game_frames"
	@"$(CURDIR)/$(BUILD)/test_relaunch"
	@"$(CURDIR)/$(BUILD)/test_boot_progress"
	@"$(CURDIR)/$(BUILD)/test_boot_exit"
	@"$(CURDIR)/$(BUILD)/test_boot_fail_log"
	@"$(CURDIR)/$(BUILD)/test_load_io"

clean:
	rm -rf $(BUILD)

.PHONY: test clean
