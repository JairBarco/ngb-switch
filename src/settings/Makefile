# Host build and test for the settings library (macOS/Linux). No Switch toolchain needed.
CXX ?= c++
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined
BUILD ?= build

$(BUILD)/settings_test: settings.cpp toml_lite.cpp tests/settings_test.cpp settings.hpp toml_lite.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) settings.cpp toml_lite.cpp tests/settings_test.cpp -o $@

$(BUILD)/cheats_test: cheats.cpp toml_lite.cpp tests/cheats_test.cpp cheats.hpp toml_lite.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) cheats.cpp toml_lite.cpp tests/cheats_test.cpp -o $@

test: $(BUILD)/settings_test $(BUILD)/cheats_test
	./$(BUILD)/settings_test
	cd tests && ../$(BUILD)/cheats_test

# Regenerate default_settings.toml (the settings.toml `ngb package --package-dir` puts on the SD card) from to_toml.
defaults: $(BUILD)/settings_test
	./$(BUILD)/settings_test --write-defaults default_settings.toml

clean:
	rm -rf $(BUILD)

.PHONY: test clean defaults
