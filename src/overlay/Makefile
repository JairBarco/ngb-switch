# Host build and tests for the overlay menu (macOS/Linux). No Switch toolchain needed.
#   make -C src/overlay test       build and run all tests (ASan + UBSan), including the golden PNG comparison
#   make -C src/overlay bless      rewrite the goldens in tests/overlay/golden (only in a PR that says why)
#   make -C src/overlay preview    render every page to PNG: build/preview/*.png (tools/ngb-menu-preview)
#   make -C src/overlay samples    refresh the committed review images in docs/img/overlay
CXX ?= c++
SAN ?= -fsanitize=address,undefined
CXXFLAGS ?= -pthread -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror $(SAN)
BUILD ?= build
T := ../../tests/overlay
G := ../gfx
S := ../settings

LIB_SRC := font.cpp drawlist.cpp loc.cpp menu.cpp menu_view.cpp perf_overlay.cpp overlay.cpp raster.cpp png.cpp scenes.cpp pause.cpp session.cpp frame_hud.cpp
EXT_SRC := $(S)/settings.cpp $(S)/toml_lite.cpp $(G)/frame_stats.cpp $(G)/frame_pacer.cpp ../platform/input_map.cpp ../platform/overclock.cpp ../platform/perf_config.cpp
LIB_HDR := $(wildcard *.hpp) $(wildcard $(S)/*.hpp) $(wildcard $(G)/*.hpp) ../platform/input_map.hpp ../platform/overclock.hpp ../platform/perf_config.hpp
LIB_OBJ := $(patsubst %.cpp,$(BUILD)/obj/%.o,$(LIB_SRC))
EXT_OBJ := $(BUILD)/obj/ext_settings.o $(BUILD)/obj/ext_toml_lite.o $(BUILD)/obj/ext_frame_stats.o $(BUILD)/obj/ext_frame_pacer.o $(BUILD)/obj/ext_input_map.o $(BUILD)/obj/ext_overclock.o $(BUILD)/obj/ext_perf_config.o
TESTS := test_font test_loc test_png test_menu test_overlay test_perf test_golden test_session test_hud test_quit test_settings_audit

all: $(addprefix $(BUILD)/,$(TESTS)) $(BUILD)/ngb-menu-preview

$(BUILD)/obj/%.o: %.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/ext_settings.o: $(S)/settings.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/ext_toml_lite.o: $(S)/toml_lite.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/ext_frame_stats.o: $(G)/frame_stats.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/ext_frame_pacer.o: $(G)/frame_pacer.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(BUILD)/obj/ext_input_map.o: ../platform/input_map.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/obj/ext_overclock.o: ../platform/overclock.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/obj/ext_perf_config.o: ../platform/perf_config.cpp $(LIB_HDR)
	@mkdir -p $(BUILD)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/libngboverlay.a: $(LIB_OBJ) $(EXT_OBJ)
	rm -f $@
	ar rcs $@ $^

$(BUILD)/test_%: $(T)/test_%.cpp $(BUILD)/libngboverlay.a $(LIB_HDR) $(T)/helpers.hpp
	$(CXX) $(CXXFLAGS) -I$(S) $< $(BUILD)/libngboverlay.a -o $@

$(BUILD)/ngb-menu-preview: ../../tools/ngb-menu-preview/main.cpp $(BUILD)/libngboverlay.a $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libngboverlay.a -o $@

test: all
	@set -e; for t in $(TESTS); do (cd $(T) && "$(CURDIR)/$(BUILD)/$$t"); done

bless: $(BUILD)/test_golden
	cd $(T) && NGB_OVERLAY_BLESS=1 "$(CURDIR)/$(BUILD)/test_golden"

preview: $(BUILD)/ngb-menu-preview
	$(BUILD)/ngb-menu-preview --out $(BUILD)/preview

samples: $(BUILD)/ngb-menu-preview
	$(BUILD)/ngb-menu-preview --out ../../docs/img/overlay --samples

clean:
	rm -rf $(BUILD)

.PHONY: all test bless preview samples clean
