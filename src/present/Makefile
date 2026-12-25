# Host build and tests for the presenter (macOS/Linux). No Switch toolchain needed.
#   make -C src/present test      build and run the tests (ASan + UBSan) with the golden checks
#   make -C src/present bless     rewrite tests/present/golden (only in a PR that says why)
#   make -C src/present harness   host pacing harness (ADR 0031): build/pace_harness [seconds] prints latency and jitter
CXX ?= c++
SAN ?= -fsanitize=address,undefined
CXXFLAGS ?= -pthread -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
T := ../../tests/present
O := ../overlay

SRC := presenter.cpp overlay_draw.cpp hello_scene.cpp boot_scene.cpp vk_caps.cpp vk_wsi.cpp frame_pacing.cpp \
       $(O)/font.cpp $(O)/drawlist.cpp $(O)/loc.cpp $(O)/menu.cpp $(O)/menu_view.cpp $(O)/perf_overlay.cpp $(O)/frame_hud.cpp \
       $(O)/overlay.cpp $(O)/raster.cpp $(O)/png.cpp $(O)/scenes.cpp $(O)/pause.cpp $(O)/session.cpp \
       ../settings/settings.cpp ../settings/toml_lite.cpp ../gfx/frame_stats.cpp ../gfx/frame_pacer.cpp \
       ../platform/input_map.cpp ../platform/overclock.cpp ../platform/perf_config.cpp
HDR := $(wildcard *.hpp) $(wildcard $(O)/*.hpp) $(wildcard ../settings/*.hpp) $(wildcard ../gfx/*.hpp) ../platform/input_map.hpp ../platform/overclock.hpp ../platform/perf_config.hpp
OBJ := $(addprefix $(BUILD)/obj/,$(subst /,_,$(subst ../,,$(SRC:.cpp=.o))))
TESTS := test_present test_cadence_follow test_present_scheduler test_vk_caps test_vk_wsi test_frame_pacing test_render_pacing test_quality_map test_effective_state test_overlay_draw test_boot_splash test_boot_splash_bg test_boot_ui

all: $(addprefix $(BUILD)/,$(TESTS))

define compile_rule
$(BUILD)/obj/$(subst /,_,$(subst ../,,$(1:.cpp=.o))): $(1) $(HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $(1) -o $$@
endef
$(foreach s,$(SRC),$(eval $(call compile_rule,$(s))))

$(BUILD)/libngbpresent.a: $(OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngbpresent.a $(HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngbpresent.a -o $@

test: all
	@set -e; for t in $(TESTS); do (cd $(T) && "$(CURDIR)/$(BUILD)/$$t"); done

bless: $(BUILD)/test_present
	cd $(T) && NGB_PRESENT_BLESS=1 "$(CURDIR)/$(BUILD)/test_present"

# Not part of `test`: it runs on the real host clock for about a minute (docs/perf/FRAME_PACING.md).
harness: $(BUILD)/pace_harness
HARNESS_SRC := $(T)/pace_harness.cpp frame_pacing.cpp ../platform/input_pump.cpp ../platform/xbox_pad_bridge.cpp \
               ../platform/input_map.cpp ../settings/settings.cpp ../settings/toml_lite.cpp
$(BUILD)/pace_harness: $(HARNESS_SRC) $(HDR) ../platform/input_pump.hpp ../glue/vblank_anchor.hpp
	@mkdir -p $(BUILD)
	$(CXX) -pthread -std=c++17 -O2 -Wall -Wextra -Werror $(HARNESS_SRC) -o $@

clean:
	rm -rf $(BUILD)

.PHONY: all test bless clean harness
