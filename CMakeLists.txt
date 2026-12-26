# Host-side build of the portable core and its unit tests (macOS/Linux/WSL). The Switch NRO is built by ./Makefile.
cmake_minimum_required(VERSION 3.16)
project(ngb_switch LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(ngb_core STATIC src/core/version.cpp)
# VERSION (repo root) is the single source of the version; the git short hash is optional ("unknown" without git).
file(STRINGS ${CMAKE_SOURCE_DIR}/VERSION NGB_VERSION_FILE LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/VERSION)
execute_process(COMMAND git -C ${CMAKE_SOURCE_DIR} rev-parse --short=8 HEAD OUTPUT_VARIABLE NGB_GIT_HASH_OUT
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE NGB_GIT_RC)
if(NOT NGB_GIT_RC EQUAL 0 OR NGB_GIT_HASH_OUT STREQUAL "")
  set(NGB_GIT_HASH_OUT unknown)
endif()
target_compile_definitions(ngb_core PUBLIC NGB_VERSION_STR="${NGB_VERSION_FILE}" NGB_GIT_HASH="${NGB_GIT_HASH_OUT}")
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
  src/platform/audio_mixer.cpp src/platform/audio_resample.cpp src/platform/audio_ring.cpp src/platform/audio_sink.cpp
  src/platform/diag_log.cpp src/platform/event_trace.cpp src/platform/prof_sampler.cpp src/platform/profiler.cpp src/platform/diag_report.cpp src/platform/input_map.cpp src/platform/json_writer.cpp
  src/platform/log_format.cpp src/platform/overclock.cpp src/platform/perf_config.cpp src/platform/path_map.cpp src/platform/spin.cpp src/platform/thread_cores.cpp
  src/platform/xbox_pad_bridge.cpp src/platform/input_pump.cpp src/platform/renderer_guard.cpp)
target_sources(ngb_platform PRIVATE src/platform/input_script.cpp src/platform/selftest.cpp src/platform/selftest_session.cpp)
target_include_directories(ngb_platform PUBLIC src/platform)
target_compile_options(ngb_platform PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_platform PUBLIC ngb_settings)
foreach(t input audio adpcm paths save applet diag pad_bridge skip_intro input_script thread_cores input_pump renderer_guard overclock perf_config diag_log guest_rate env_file env_edit log_bundle profiler event_trace selftest selftest_session)
  add_executable(platform_${t}_test tests/platform/test_${t}.cpp)
  target_link_libraries(platform_${t}_test PRIVATE ngb_platform Threads::Threads)
  target_compile_options(platform_${t}_test PRIVATE -Wall -Wextra)
  add_test(NAME platform_${t} COMMAND platform_${t}_test)
endforeach()
add_test(NAME diag_readonly COMMAND ${CMAKE_SOURCE_DIR}/scripts/check-diag-readonly.sh WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
find_program(NGB_PYTHON3 python3)
if(NGB_PYTHON3)
  add_test(NAME diag_summary_prof COMMAND ${NGB_PYTHON3} -I ${CMAKE_SOURCE_DIR}/tests/platform/test_diag_summary.py)
  add_test(NAME stall_trace COMMAND ${NGB_PYTHON3} -I ${CMAKE_SOURCE_DIR}/tests/platform/test_stall_trace.py)
endif()

# --- guest memory: MMIO bus, AArch64 load/store decoder, fault path (ADR 0018, docs/architecture/GUEST_MEMORY_MMIO.md).
#     `make -C src/platform/mem test` runs the same tests under ASan/UBSan. test_posix_fault takes real CPU faults on
#     arm64 Linux/macOS and reports a skip elsewhere. ---
add_library(ngb_mem STATIC
  src/platform/mem/a64_ldst.cpp src/platform/mem/mmio_bus.cpp src/platform/mem/mmio_fault.cpp
  src/platform/mem/posix_fault_host.cpp src/platform/mem/guest_space.cpp src/platform/mem/mem_budget.cpp)
target_include_directories(ngb_mem PUBLIC src/platform/mem)
target_compile_options(ngb_mem PRIVATE -Wall -Wextra -Wpedantic)
foreach(t a64_ldst mmio_fault posix_fault mem_budget)
  add_executable(mem_${t}_test tests/platform/mem/test_${t}.cpp)
  target_compile_definitions(mem_${t}_test PRIVATE NGB_TEST_NAME="mem_${t}")
  target_link_libraries(mem_${t}_test PRIVATE ngb_mem Threads::Threads)
  add_test(NAME mem_${t} COMMAND mem_${t}_test)
endforeach()

# --- kernel shim (docs/architecture/KERNEL_SHIM.md, ADR 0015). `make -C src/kshim test` runs the same tests under
#     ASan/UBSan; this target set lets IDEs and ctest see them too. ---
add_library(ngb_kshim STATIC
  src/kshim/binding.cpp src/kshim/diag.cpp src/kshim/dispatch.cpp src/kshim/exports.cpp src/kshim/file_io.cpp src/kshim/open_prefetch.cpp
  src/kshim/guest_mem.cpp src/kshim/hal.cpp src/kshim/io.cpp src/kshim/ke.cpp src/kshim/kernel.cpp src/kshim/mm.cpp src/kshim/ob.cpp
  src/kshim/pool.cpp src/kshim/rtl.cpp src/kshim/sched_stub.cpp src/kshim/vfs.cpp src/kshim/xcrypt.cpp
  src/kshim/posix_vfs.cpp src/kshim/archive_vfs.cpp src/kshim/xbe_image.cpp)
target_include_directories(ngb_kshim PUBLIC src/kshim)
target_compile_options(ngb_kshim PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_kshim PUBLIC ngb_platform Threads::Threads)
foreach(t exports mm pool ob file_io time_sync rtl hal_misc dispatch binding io io_prefetch io_async)
  add_executable(kshim_${t}_test tests/kshim/test_${t}.cpp)
  target_compile_definitions(kshim_${t}_test PRIVATE NGB_TEST_NAME="${t}")
  target_link_libraries(kshim_${t}_test PRIVATE ngb_kshim Threads::Threads)
  add_test(NAME kshim_${t} COMMAND kshim_${t}_test)
endforeach()
add_test(NAME kshim_coverage COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/kshim/check_coverage.py)
# ZpackVfs (ADR 0020): built only when libzstd is found (host tests; the console links devkitPro's switch-libzstd).
find_path(ZSTD_INCLUDE_DIR zstd.h)
find_library(ZSTD_LIBRARY zstd)
if(ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY)
  add_library(ngb_kshim_zpack STATIC src/kshim/zpack_vfs.cpp)
  target_include_directories(ngb_kshim_zpack PUBLIC ${ZSTD_INCLUDE_DIR})
  target_compile_options(ngb_kshim_zpack PRIVATE -Wall -Wextra -Wpedantic)
  target_link_libraries(ngb_kshim_zpack PUBLIC ngb_kshim ${ZSTD_LIBRARY})
  add_executable(kshim_zpack_vfs_test tests/kshim/test_zpack_vfs.cpp)
  target_compile_definitions(kshim_zpack_vfs_test PRIVATE NGB_TEST_NAME="zpack_vfs")
  target_link_libraries(kshim_zpack_vfs_test PRIVATE ngb_kshim_zpack Threads::Threads)
  add_test(NAME kshim_zpack_vfs COMMAND kshim_zpack_vfs_test)
  add_executable(kshim_archive_vfs_test tests/kshim/test_archive_vfs.cpp)
  target_compile_definitions(kshim_archive_vfs_test PRIVATE NGB_TEST_NAME="archive_vfs")
  target_link_libraries(kshim_archive_vfs_test PRIVATE ngb_kshim_zpack Threads::Threads)
  add_test(NAME kshim_archive_vfs COMMAND kshim_archive_vfs_test)
  # ADR 0034 (zpack v2) reference and duplicate blocks.
  add_executable(kshim_zpack_v2_test tests/kshim/test_zpack_v2.cpp)
  target_compile_definitions(kshim_zpack_v2_test PRIVATE NGB_TEST_NAME="zpack_v2" NGB_ZPACK_V2_TESTS=1)
  target_link_libraries(kshim_zpack_v2_test PRIVATE ngb_kshim_zpack Threads::Threads)
  add_test(NAME kshim_zpack_v2 COMMAND kshim_zpack_v2_test)
  add_executable(bench_zpack tests/kshim/bench_zpack.cpp)
  target_link_libraries(bench_zpack PRIVATE ngb_kshim_zpack)
else()
  message(STATUS "libzstd not found: ZpackVfs (ADR 0020) and its test are skipped")
endif()

# --- perf primitives (src/perf, ADR 0021 gate G0): the fast guest-RAM accessor must match kshim::GuestMemory. The
#     benchmarks themselves are built by bench/runtime/Makefile (make -C bench/runtime g0). ---
add_executable(perf_guest_mem_fast_test tests/perf/test_guest_mem_fast.cpp)
target_compile_definitions(perf_guest_mem_fast_test PRIVATE NGB_TEST_NAME="perf_guest_mem_fast")
target_include_directories(perf_guest_mem_fast_test PRIVATE src/perf)
target_link_libraries(perf_guest_mem_fast_test PRIVATE ngb_kshim)
add_test(NAME perf_guest_mem_fast COMMAND perf_guest_mem_fast_test)

# --- Xbox MMIO devices on the ADR 0018 bus: NV2A, APU and AC97 (docs/architecture/RENDERER.md section 18).
#     `make -C src/devices test` runs the same tests under ASan/UBSan; devices_real takes real faults on arm64. ---
add_library(ngb_devices STATIC src/devices/nv2a.cpp src/devices/ac97.cpp src/devices/apu.cpp src/devices/apu_mixer.cpp src/devices/apu_audio.cpp src/devices/stub_device.cpp src/devices/usb_ohci.cpp src/devices/xid_gamepad.cpp src/devices/xbox_devices.cpp)
target_include_directories(ngb_devices PUBLIC src/devices src/platform)
target_link_libraries(ngb_devices PUBLIC ngb_platform)
target_compile_options(ngb_devices PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_devices PUBLIC ngb_mem Threads::Threads)  # the async NV2A pusher thread (ADR 0033)
foreach(t devices devices_pfifo devices_real devices_kshim devices_usb apu_audio apu_quality devices_pusher_async devices_ready_gate devices_pusher_fast)
  add_executable(${t}_test tests/devices/test_${t}.cpp)
  target_compile_definitions(${t}_test PRIVATE NGB_TEST_NAME="${t}")
  target_link_libraries(${t}_test PRIVATE ngb_devices Threads::Threads)
  add_test(NAME ${t} COMMAND ${t}_test)
endforeach()
target_link_libraries(devices_kshim_test PRIVATE ngb_kshim)

# --- kernel shim on the real scheduler (docs/architecture/KSHIM_SCHED_GLUE.md, ADR 0017). `make -C src/glue test`
#     runs the same tests under ASan/UBSan on both fiber backends, `make -C src/glue tsan` under TSan. ---
add_library(ngb_sched STATIC
  src/sched/fiber.cpp src/sched/scheduler.cpp src/sched/trace.cpp src/sched/ngb_sched_c.cpp)
target_include_directories(ngb_sched PUBLIC src/sched)
target_compile_options(ngb_sched PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_sched PUBLIC Threads::Threads)
add_library(ngb_glue STATIC src/glue/sched_adapter.cpp src/glue/guest_seh.cpp src/glue/vblank.cpp)
target_include_directories(ngb_glue PUBLIC src/glue)
target_compile_options(ngb_glue PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ngb_glue PUBLIC ngb_kshim ngb_sched ngb_devices)
foreach(t exports game interrupts)
  add_executable(glue_${t}_test tests/glue/test_glue_${t}.cpp)
  target_compile_definitions(glue_${t}_test PRIVATE NGB_TEST_NAME="glue_${t}")
  target_link_libraries(glue_${t}_test PRIVATE ngb_glue)
  add_test(NAME glue_${t} COMMAND glue_${t}_test)
endforeach()
# The service tick (src/glue/service_tick.hpp) parks a guest with the overlay's pause gate.
add_executable(glue_service_test tests/glue/test_glue_service.cpp src/overlay/pause.cpp)
target_compile_definitions(glue_service_test PRIVATE NGB_TEST_NAME="glue_service")
target_include_directories(glue_service_test PRIVATE src/overlay)
target_link_libraries(glue_service_test PRIVATE ngb_glue)
add_test(NAME glue_service COMMAND glue_service_test)

# --- host boot harness decorator (tools/host-boot/io_model_vfs.hpp): slow-storage model and open-sequence trace. ---
add_executable(host_boot_io_model_vfs_test tests/host_boot/test_io_model_vfs.cpp)
target_compile_definitions(host_boot_io_model_vfs_test PRIVATE NGB_TEST_NAME="io_model_vfs")
target_include_directories(host_boot_io_model_vfs_test PRIVATE tools/host-boot)
target_link_libraries(host_boot_io_model_vfs_test PRIVATE ngb_kshim Threads::Threads)
add_test(NAME host_boot_io_model_vfs COMMAND host_boot_io_model_vfs_test)
if(NGB_PYTHON3)
  add_test(NAME host_boot_io_trace_cut COMMAND ${NGB_PYTHON3} -I ${CMAKE_SOURCE_DIR}/tests/host_boot/test_io_trace_cut.py)
endif()
