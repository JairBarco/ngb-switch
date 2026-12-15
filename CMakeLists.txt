# Host-side build of the portable core and its unit tests (macOS/Linux/WSL). The Switch NRO is built by ./Makefile.
cmake_minimum_required(VERSION 3.16)
project(ngb_switch LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(ngb_core STATIC src/core/version.cpp)
target_include_directories(ngb_core PUBLIC src/core/include)
target_compile_options(ngb_core PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(test_version tests/test_version.cpp)
target_link_libraries(test_version PRIVATE ngb_core)
add_test(NAME version COMMAND test_version)

# --- platform layer (portable logic; the libnx backend in src/switch/backend is built by ./Makefile only) ---
find_package(Threads REQUIRED)
add_subdirectory(src/settings)  # provides ngb_settings (and its own tests) for the settings bridge
add_library(ngb_platform STATIC
  src/platform/adpcm_xbox.cpp src/platform/applet_state.cpp src/platform/atomic_save.cpp
  src/platform/audio_mixer.cpp src/platform/audio_resample.cpp src/platform/audio_ring.cpp
  src/platform/diag_report.cpp src/platform/input_map.cpp src/platform/json_writer.cpp
  src/platform/log_format.cpp src/platform/path_map.cpp src/platform/spin.cpp)
target_include_directories(ngb_platform PUBLIC src/platform)
target_compile_options(ngb_platform PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_platform PUBLIC ngb_settings)
foreach(t input audio adpcm paths save applet diag)
  add_executable(platform_${t}_test tests/platform/test_${t}.cpp)
  target_link_libraries(platform_${t}_test PRIVATE ngb_platform Threads::Threads)
  target_compile_options(platform_${t}_test PRIVATE -Wall -Wextra)
  add_test(NAME platform_${t} COMMAND platform_${t}_test)
endforeach()
add_test(NAME diag_readonly COMMAND ${CMAKE_SOURCE_DIR}/scripts/check-diag-readonly.sh WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
