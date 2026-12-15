# Host build and test for the settings library (macOS/Linux). No Switch toolchain needed.
CXX ?= c++
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined
BUILD ?= build

$(BUILD)/settings_test: settings.cpp toml_lite.cpp tests/settings_test.cpp settings.hpp toml_lite.hpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) settings.cpp toml_lite.cpp tests/settings_test.cpp -o $@

test: $(BUILD)/settings_test
	./$(BUILD)/settings_test

clean:
	rm -rf $(BUILD)

.PHONY: test clean
