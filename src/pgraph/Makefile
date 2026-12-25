# First renderer slice (ADR 0025): PGRAPH tap, Vulkan NvRenderer, host frame dump.
#   make -C src/pgraph test        ring/tap tests (ASan + UBSan, no GPU) and, when a Vulkan loader and device exist
#                                  (macOS: brew install molten-vk vulkan-loader vulkan-headers glslang; Linux:
#                                  libvulkan-dev + lavapipe + glslang-tools), the synthetic streams rendered on Vulkan
#                                  and compared with tests/gfx/golden/nv_*.pam. Without Vulkan the GPU test is skipped.
# Shaders are compiled from our sources into build/gen (never committed).
CXX ?= c++
SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
GLSLANG ?= glslangValidator
# Relative paths on purpose: the checkout may live under a directory with spaces.
T := ../../tests/pgraph
G := ../gfx
D := ../devices
VK_INC := $(shell pkg-config --cflags vulkan 2>/dev/null || (test -d /opt/homebrew/include/vulkan && echo -I/opt/homebrew/include))
HAVE_VK := $(shell echo '\#include <vulkan/vulkan.h>' | $(CXX) $(VK_INC) -E -x c++ - >/dev/null 2>&1 && echo yes)
INC := -I$(BUILD)/gen $(VK_INC) -I../platform/mem
GFX_SRC := $(addprefix $(G)/,hash.cpp combiner.cpp combiner_glsl.cpp image.cpp render_scale.cpp nv_vertex_program.cpp \
           nv_texture.cpp nv_renderer.cpp kelvin.cpp nv_capture.cpp cache_fs.cpp pipeline_cache.cpp)
HDR := $(wildcard *.hpp) $(wildcard $(G)/*.hpp) $(D)/nv2a.hpp $(T)/../gfx/nv_streams.hpp

O := ../overlay
PRESENT_SRC := vk_compositor.cpp vk_offscreen.cpp ../present/presenter.cpp ../present/overlay_draw.cpp $(O)/drawlist.cpp $(O)/font.cpp \
               $(O)/raster.cpp $(O)/png.cpp

all: $(BUILD)/test_pgraph_tap $(BUILD)/test_render_split $(BUILD)/test_frame_stats $(BUILD)/test_gpu_backend $(BUILD)/test_dksh_info $(BUILD)/test_raw_draw $(BUILD)/test_tex_policy $(BUILD)/test_movie_ring $(BUILD)/test_stage_info $(BUILD)/test_target_scale $(BUILD)/test_vk_renderer $(BUILD)/test_vk_present

$(BUILD)/gen/pgraph.frag: shaders/make_pgraph_frag.sh shaders/pgraph_tex.glsl $(G)/shaders/uber_combiner.frag
	@mkdir -p $(BUILD)/gen
	sh shaders/make_pgraph_frag.sh $(G)/shaders/uber_combiner.frag shaders/pgraph_tex.glsl $@
$(BUILD)/gen/pgraph_frag_spv.h: $(BUILD)/gen/pgraph.frag
	$(GLSLANG) -V --quiet --vn kPgraphFragSpv -o $@ $<
$(BUILD)/gen/pgraph_vert_spv.h: shaders/pgraph.vert
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kPgraphVertSpv -o $@ $<
# Specialised combiner (ADR 0028 option 4): the uber combiner with its configuration as specialisation constants.
$(BUILD)/gen/pgraph_spec.frag: shaders/make_spec_combiner.sh shaders/make_pgraph_frag.sh shaders/pgraph_tex.glsl $(G)/shaders/uber_combiner.frag
	@mkdir -p $(BUILD)/gen
	sh shaders/make_spec_combiner.sh $(G)/shaders/uber_combiner.frag $(BUILD)/gen/spec_combiner.frag
	sh shaders/make_pgraph_frag.sh $(BUILD)/gen/spec_combiner.frag shaders/pgraph_tex.glsl $@
$(BUILD)/gen/pgraph_spec_frag_spv.h: $(BUILD)/gen/pgraph_spec.frag
	$(GLSLANG) -V --quiet --vn kPgraphSpecFragSpv -o $@ $<
# Bump-env twin of the uber fragment shader (draws with a BUMPENVMAP stage only; pgraph.frag itself is unchanged).
$(BUILD)/gen/pgraph_bump.frag: shaders/make_pgraph_bump_frag.sh shaders/pgraph_bump.glsl $(BUILD)/gen/pgraph.frag
	sh shaders/make_pgraph_bump_frag.sh $(BUILD)/gen/pgraph.frag shaders/pgraph_bump.glsl $@
$(BUILD)/gen/pgraph_bump_frag_spv.h: $(BUILD)/gen/pgraph_bump.frag
	$(GLSLANG) -V --quiet --vn kPgraphBumpFragSpv -o $@ $<
$(BUILD)/gen/pgraph_ff_vert_spv.h: shaders/pgraph_ff.vert shaders/pgraph_attr.glsl
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kPgraphFfVertSpv -o $@ $<
# Vertex-program uber vertex shader (ADR 0028 amendment 4).
$(BUILD)/gen/pgraph_vp_vert_spv.h: shaders/pgraph_vp.vert shaders/pgraph_attr.glsl
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kPgraphVpVertSpv -o $@ $<

$(BUILD)/gen/overlay_vert_spv.h: shaders/overlay.vert
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kOverlayVertSpv -o $@ $<
$(BUILD)/gen/overlay_frag_spv.h: shaders/overlay.frag
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kOverlayFragSpv -o $@ $<
# FSR1 upscaler passes (Performance preset, Settings "Upscaling"); the fragment shaders include shaders/amd_fsr1 (MIT).
$(BUILD)/gen/fsr_vert_spv.h: shaders/fsr.vert
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kFsrVertSpv -o $@ $<
$(BUILD)/gen/fsr_easu_frag_spv.h: shaders/fsr_easu.frag $(wildcard shaders/amd_fsr1/*.h)
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kFsrEasuFragSpv -o $@ $<
$(BUILD)/gen/fsr_rcas_frag_spv.h: shaders/fsr_rcas.frag $(wildcard shaders/amd_fsr1/*.h)
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kFsrRcasFragSpv -o $@ $<

$(BUILD)/test_pgraph_tap: $(T)/test_pgraph_tap.cpp pgraph_tap.cpp frame_dir.cpp $(D)/nv2a.cpp $(GFX_SRC) $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) -I$(D) $(T)/test_pgraph_tap.cpp pgraph_tap.cpp frame_dir.cpp $(D)/nv2a.cpp $(GFX_SRC) -o $@ -lpthread

# The backend seam (gpu_backend.hpp): the NGB_GFX_BACKEND switch.
$(BUILD)/test_gpu_backend: $(T)/test_gpu_backend.cpp gpu_backend.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_gpu_backend.cpp -o $@

# Ping-pong present slots of the deko3d backend under two threads (TSan in `make tsan`).
$(BUILD)/test_present_slots: $(T)/test_present_slots.cpp ../switch/gfx_dk/dk_present_slots.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(T)/test_present_slots.cpp -o $@ -lpthread

# Raw-attribute draws, the part the backends share (raw_draw.hpp).
$(BUILD)/test_raw_draw: $(T)/test_raw_draw.cpp raw_draw.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_raw_draw.cpp -o $@

# Shared texture decisions (tex_policy.hpp).
$(BUILD)/test_tex_policy: $(T)/test_tex_policy.cpp tex_policy.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_tex_policy.cpp -o $@

# Movie-frame slot policy (movie_ring.hpp).
$(BUILD)/test_movie_ring: $(T)/test_movie_ring.cpp movie_ring.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_movie_ring.cpp -o $@

# Render-target / shadow-map stage info and shadow switches (stage_info.hpp).
$(BUILD)/test_stage_info: $(T)/test_stage_info.cpp stage_info.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_stage_info.cpp -o $@

# Internal resolution / MSAA rules (target_scale.hpp).
$(BUILD)/test_target_scale: $(T)/test_target_scale.cpp target_scale.hpp $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_target_scale.cpp $(G)/render_scale.cpp -o $@

# DKSH header reading for the deko3d backend's queue scratch size (src/switch/gfx_dk/dksh_info.hpp; no deko3d needed).
$(BUILD)/test_dksh_info: $(T)/test_dksh_info.cpp ../switch/gfx_dk/dksh_info.hpp ../switch/gfx_dk/dk_timestamp.hpp ../switch/gfx_dk/dk_cmd_mem.hpp ../switch/gfx_dk/dk_present_slots.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(T)/test_dksh_info.cpp -o $@

# Presented-frame statistics and the flash detector (NGB_FLASH_LOG triage).
$(BUILD)/test_frame_stats: $(T)/test_frame_stats.cpp frame_stats.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_frame_stats.cpp -o $@

# Render split (rc8): ordered queue and record thread on the synthetic streams, CPU reference and a tracing renderer.
$(BUILD)/test_render_split: $(T)/test_render_split.cpp render_split.cpp $(GFX_SRC) $(HDR)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $(T)/test_render_split.cpp render_split.cpp $(GFX_SRC) -o $@ -lpthread

# Plain flags for the GPU test: MoltenVK/lavapipe under ASan are slow and noisy.
$(BUILD)/test_vk_renderer: $(T)/test_vk_renderer.cpp vk_renderer.cpp render_split.cpp $(GFX_SRC) $(HDR) $(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h \
		$(BUILD)/gen/fsr_vert_spv.h $(BUILD)/gen/fsr_easu_frag_spv.h $(BUILD)/gen/fsr_rcas_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $(INC) $(T)/test_vk_renderer.cpp vk_renderer.cpp render_split.cpp $(GFX_SRC) -o $@ -ldl -lpthread

# Host deko3d stand-in (src/pgraph/dkshim, docs/research/DEKO3D-SHIM.md): the console's DkNvRenderer
# (src/switch/gfx_dk, unchanged) on Vulkan, with stand-in DKSH headers and the SPIR-V of the same shaders. Host only:
# no Switch build names these files.
DKSHIM_SRC := dkshim/dkshim.cpp dkshim/pgraph_programs.cpp
DKSHIM_HDR := $(wildcard dkshim/*.hpp) dkshim/deko3d.h ../switch/gfx_dk/dk_renderer.hpp
DKSHIM_GEN := $(BUILD)/gen/dkshim/pgraph_frag_dksh.h $(BUILD)/gen/dkshim_clear_vert_spv.h $(BUILD)/gen/dkshim_clear_frag_spv.h
$(BUILD)/gen/dkshim_clear_vert_spv.h: dkshim/dkshim_clear.vert
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kDkshimClearVertSpv -o $@ $<
$(BUILD)/gen/dkshim_clear_frag_spv.h: dkshim/dkshim_clear.frag
	@mkdir -p $(BUILD)/gen
	$(GLSLANG) -V --quiet --vn kDkshimClearFragSpv -o $@ $<
$(BUILD)/gen/dkshim/pgraph_frag_dksh.h: ../../scripts/gen-dkshim-dksh.py $(BUILD)/gen/pgraph_spec.frag
	@mkdir -p $(BUILD)/gen/dkshim
	python3 ../../scripts/gen-dkshim-dksh.py $(BUILD)/gen/pgraph_spec.frag $(BUILD)/gen/dkshim
DKSHIM_OVL := ../switch/dkprobe/probe_checks.cpp ../switch/gfx_dk/dk_overlay.cpp ../present/overlay_draw.cpp $(O)/drawlist.cpp $(O)/font.cpp $(O)/raster.cpp
$(BUILD)/test_dk_shim: $(T)/test_dk_shim.cpp ../switch/gfx_dk/dk_renderer.cpp $(DKSHIM_SRC) $(DKSHIM_HDR) $(DKSHIM_GEN) $(DKSHIM_OVL) ../switch/gfx_dk/dk_overlay.hpp vk_renderer.cpp render_split.cpp $(GFX_SRC) $(HDR) \
		$(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h \
		$(BUILD)/gen/fsr_vert_spv.h $(BUILD)/gen/fsr_easu_frag_spv.h $(BUILD)/gen/fsr_rcas_frag_spv.h $(BUILD)/gen/overlay_vert_spv.h $(BUILD)/gen/overlay_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers -Idkshim -I$(BUILD)/gen/dkshim $(INC) $(T)/test_dk_shim.cpp \
		../switch/gfx_dk/dk_renderer.cpp $(DKSHIM_OVL) $(DKSHIM_SRC) vk_renderer.cpp render_split.cpp $(GFX_SRC) -o $@ -ldl -lpthread

# Frame capture replay on Vulkan (tools/tests/capture_roundtrip.sh; local, captures hold game data).
vk-replay: $(BUILD)/ngb-vk-replay
$(BUILD)/ngb-vk-replay: $(T)/vk_replay.cpp $(T)/../gfx/draw_probe.hpp vk_renderer.cpp render_split.cpp $(GFX_SRC) $(HDR) $(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h \
		$(BUILD)/gen/fsr_vert_spv.h $(BUILD)/gen/fsr_easu_frag_spv.h $(BUILD)/gen/fsr_rcas_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $(INC) $(T)/vk_replay.cpp vk_renderer.cpp render_split.cpp $(GFX_SRC) -o $@ -ldl -lpthread

# Zero-copy present (ADR 0025 amendment 5): snapshot -> blit -> GPU overlay on an offscreen "swapchain" image.
$(BUILD)/test_vk_present: $(T)/test_vk_present.cpp vk_renderer.cpp $(PRESENT_SRC) $(GFX_SRC) $(HDR) $(wildcard $(O)/*.hpp) \
		$(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h $(BUILD)/gen/overlay_vert_spv.h $(BUILD)/gen/overlay_frag_spv.h \
		$(BUILD)/gen/fsr_vert_spv.h $(BUILD)/gen/fsr_easu_frag_spv.h $(BUILD)/gen/fsr_rcas_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $(INC) $(T)/test_vk_present.cpp \
		vk_renderer.cpp $(PRESENT_SRC) $(GFX_SRC) ../settings/settings.cpp ../settings/toml_lite.cpp -o $@ -ldl -lpthread

test: $(BUILD)/test_pgraph_tap $(BUILD)/test_render_split $(BUILD)/test_frame_stats $(BUILD)/test_gpu_backend $(BUILD)/test_dksh_info $(BUILD)/test_raw_draw $(BUILD)/test_tex_policy $(BUILD)/test_movie_ring $(BUILD)/test_stage_info $(BUILD)/test_target_scale
	@cd $(T) && "$(CURDIR)/$(BUILD)/test_pgraph_tap" && "$(CURDIR)/$(BUILD)/test_render_split" && "$(CURDIR)/$(BUILD)/test_frame_stats" && "$(CURDIR)/$(BUILD)/test_gpu_backend" && \
	  "$(CURDIR)/$(BUILD)/test_dksh_info" && "$(CURDIR)/$(BUILD)/test_raw_draw" && \
	  "$(CURDIR)/$(BUILD)/test_tex_policy" && "$(CURDIR)/$(BUILD)/test_movie_ring" && \
	  "$(CURDIR)/$(BUILD)/test_stage_info" && "$(CURDIR)/$(BUILD)/test_target_scale"
	@if [ -n "$(HAVE_VK)" ] && command -v $(GLSLANG) >/dev/null 2>&1; then \
	  $(MAKE) --no-print-directory $(BUILD)/test_vk_renderer $(BUILD)/test_vk_present && cd $(T) && \
	  "$(CURDIR)/$(BUILD)/test_vk_renderer" && "$(CURDIR)/$(BUILD)/test_vk_present" && \
	  $(MAKE) --no-print-directory -C "$(CURDIR)" dk-shim; \
	else echo "vk_renderer: SKIP (no Vulkan headers or glslangValidator)"; fi

# Local draw-path benchmark (not in CI): ms per synthetic frame shaped like the Chapter 1 averages.
$(BUILD)/bench_vk_draws: $(T)/bench_vk_draws.cpp vk_renderer.cpp $(GFX_SRC) $(HDR) $(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $(INC) $(T)/bench_vk_draws.cpp vk_renderer.cpp $(GFX_SRC) -o $@ -ldl -lpthread
bench: $(BUILD)/bench_vk_draws
	@"$(CURDIR)/$(BUILD)/bench_vk_draws"

clean:
	rm -rf $(BUILD)

# The render split's queue and the PGRAPH tap under ThreadSanitizer (no suppressions).
tsan:
	$(MAKE) --no-print-directory BUILD=build/tsan SAN="-fsanitize=thread" build/tsan/test_render_split build/tsan/test_pgraph_tap build/tsan/test_present_slots
	@cd $(T) && TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/test_render_split" && \
	  TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/test_pgraph_tap" && \
	  TSAN_OPTIONS="halt_on_error=1:$$TSAN_OPTIONS" "$(CURDIR)/build/tsan/test_present_slots"

# ngb-dk-replay (host): a frame capture on the console's deko3d backend over the stand-in, with --vk the per-flip diff
# against the Vulkan renderer (docs/research/DEKO3D-SHIM.md). Captures hold game data: local only.
$(BUILD)/ngb-dk-replay: $(T)/dk_replay.cpp ../switch/gfx_dk/dk_renderer.cpp $(DKSHIM_SRC) $(DKSHIM_HDR) $(DKSHIM_GEN) vk_renderer.cpp render_split.cpp $(GFX_SRC) $(HDR) \
		$(BUILD)/gen/pgraph_frag_spv.h $(BUILD)/gen/pgraph_vert_spv.h $(BUILD)/gen/pgraph_ff_vert_spv.h $(BUILD)/gen/pgraph_vp_vert_spv.h $(BUILD)/gen/pgraph_spec_frag_spv.h $(BUILD)/gen/pgraph_bump_frag_spv.h \
		$(BUILD)/gen/fsr_vert_spv.h $(BUILD)/gen/fsr_easu_frag_spv.h $(BUILD)/gen/fsr_rcas_frag_spv.h \
		$(BUILD)/gen/overlay_vert_spv.h $(BUILD)/gen/overlay_frag_spv.h
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers -Idkshim -I$(BUILD)/gen/dkshim $(INC) $(T)/dk_replay.cpp \
		../switch/gfx_dk/dk_renderer.cpp $(DKSHIM_SRC) vk_renderer.cpp render_split.cpp $(GFX_SRC) -o $@ -ldl -lpthread
dk-replay: $(BUILD)/ngb-dk-replay

# The stand-in test, then ngb-dk-replay --vk on the synthetic capture it writes (our own data, under $(BUILD)).
dk-shim: $(BUILD)/test_dk_shim $(BUILD)/ngb-dk-replay
	@cd $(T) && "$(CURDIR)/$(BUILD)/test_dk_shim" "$(CURDIR)/$(BUILD)/dk-shim-capture.ngbcap"
	@if [ -f "$(CURDIR)/$(BUILD)/dk-shim-capture.ngbcap" ]; then "$(CURDIR)/$(BUILD)/ngb-dk-replay" --capture "$(CURDIR)/$(BUILD)/dk-shim-capture.ngbcap" \
	  --out "$(CURDIR)/$(BUILD)/dk-replay-out" --vk --shadows legacy; fi

.PHONY: all test tsan bench clean vk-replay dk-shim dk-replay
