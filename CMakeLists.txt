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
