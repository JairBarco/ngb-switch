# Host build and tests for the gfx library (macOS/Linux). No Switch toolchain, no Vulkan SDK needed.
#   make -C src/gfx test          build and run all host tests (ASan + UBSan)
#   make -C src/gfx scenes        render the synthetic scenes on the CPU reference and compare with the goldens
#   make -C src/gfx bless         rewrite the goldens from the CPU reference (only in a PR that says why)
#   make -C src/gfx vk-runner     build the Vulkan scene runner (needs libvulkan-dev + glslangValidator; CI)
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
# Relative paths on purpose: the checkout may live under a directory with spaces, which make cannot quote.
T := ../../tests/gfx

LIB_SRC := hash.cpp render_scale.cpp frame_stats.cpp frame_pacer.cpp rate_selector.cpp pacer_sim.cpp cache_fs.cpp pipeline_cache.cpp dyn_res.cpp \
           combiner.cpp combiner_glsl.cpp ff_combiner.cpp image.cpp scene.cpp \
           nv_vertex_program.cpp nv_texture.cpp nv_renderer.cpp kelvin.cpp nv_capture.cpp
LIB_HDR := $(wildcard *.hpp)
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC))
TESTS := test_render_scale test_dyn_res test_movie_cap test_stable30 test_gpu_pass_prof test_under30 test_gpu_spikes test_frame_pacer test_pipeline_cache test_combiner test_scene test_kelvin test_gpu_mem test_vtx_index test_shadow_pcf_budget test_capture test_guard_clip

# R4 transform A/B switches (transform_ab.hpp); generic test_% rule.
TESTS += test_transform_ab
# Per-draw replay probe (tests/gfx/draw_probe.hpp); generic test_% rule.
TESTS += test_draw_probe

# G5a shadow PCF by screen size (shadow_pcf_size.hpp); generic test_% rule.
TESTS += test_shadow_pcf_size

all: $(addprefix $(BUILD)/,$(TESTS)) $(BUILD)/ngb-scene-tool

$(BUILD)/obj/%.o: %.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngbgfx.a: $(LIB_OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/obj/glsl_mini.o: $(T)/glsl_mini.cpp $(T)/glsl_mini.hpp
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/test_combiner: $(T)/test_combiner.cpp $(BUILD)/obj/glsl_mini.o $(BUILD)/libngbgfx.a $(T)/test_util.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/obj/glsl_mini.o $(BUILD)/libngbgfx.a -o $@

$(BUILD)/test_kelvin: $(T)/test_kelvin.cpp $(T)/nv_streams.hpp $(BUILD)/libngbgfx.a $(T)/test_util.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

$(BUILD)/test_guard_clip: $(T)/test_guard_clip.cpp $(T)/nv_streams.hpp $(BUILD)/libngbgfx.a $(T)/test_util.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

$(BUILD)/test_gpu_mem: $(T)/test_gpu_mem.cpp $(T)/nv_streams.hpp $(BUILD)/libngbgfx.a $(T)/test_util.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbgfx.a $(T)/test_util.hpp $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

$(BUILD)/test_draw_probe: $(T)/test_draw_probe.cpp $(T)/draw_probe.hpp $(BUILD)/libngbgfx.a $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

$(BUILD)/ngb-scene-tool: $(T)/scene_tool.cpp $(T)/draw_probe.hpp $(BUILD)/libngbgfx.a $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbgfx.a -o $@

test: all
	@set -e; for t in $(TESTS); do (cd $(T) && "$(CURDIR)/$(BUILD)/$$t"); done
	@$(MAKE) --no-print-directory scenes
	@$(MAKE) --no-print-directory capture-replay

# Frame capture CLI on a synthetic capture (never a game capture): one flip, one PNG.
capture-replay: $(BUILD)/ngb-scene-tool $(BUILD)/test_capture
	@mkdir -p $(BUILD)/capture-out
	NGB_CAPTURE_SYNTH_OUT=$(BUILD)/synthetic.ngbcap $(BUILD)/test_capture > /dev/null
	$(BUILD)/ngb-scene-tool replay --capture $(BUILD)/synthetic.ngbcap --out $(BUILD)/capture-out --passes 2
	$(BUILD)/ngb-scene-tool replay --capture $(BUILD)/synthetic.ngbcap --out $(BUILD)/capture-out --dump-draw 0-1 > /dev/null
	grep -q "^draw=0 " $(BUILD)/capture-out/draws.txt && test -s $(BUILD)/capture-out/draw_000000.png
	test -s $(BUILD)/capture-out/flip_01.png
	! $(BUILD)/ngb-scene-tool replay --capture Makefile --out $(BUILD)/capture-out 2> /dev/null

scenes: $(BUILD)/ngb-scene-tool
	$(BUILD)/ngb-scene-tool check --scenes $(T)/scenes --golden $(T)/golden --out $(BUILD)/scene-out

bless: $(BUILD)/ngb-scene-tool $(BUILD)/test_kelvin
	$(BUILD)/ngb-scene-tool bless --scenes $(T)/scenes --golden $(T)/golden
	cd $(T) && NGB_BLESS=1 "$(CURDIR)/$(BUILD)/test_kelvin"

# Vulkan runner: CI (gfx.yml) only. Plain flags: lavapipe + ASan together is slow and noisy.
vk-runner: $(BUILD)/ngb-vk-scene-runner
$(BUILD)/ngb-vk-scene-runner: $(T)/vk/vk_scene_runner.cpp $(LIB_SRC) $(LIB_HDR)
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Wno-missing-field-initializers $< $(LIB_SRC) -lvulkan -o $@

clean:
	rm -rf $(BUILD)

.PHONY: all test scenes bless vk-runner clean capture-replay
