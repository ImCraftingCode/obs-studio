cmake_minimum_required(VERSION 3.28...3.30)

find_package(FFnvcodec 12 REQUIRED)

add_executable(obs-nvenc-test)

target_sources(obs-nvenc-test PRIVATE obs-nvenc-test.cpp ../nvenc-codec-helpers.h ../nvenc-iterative-selection.h
  ../nvenc-capability-helpers.h ../nvenc-d3d11-ownership.h ../nvenc-busy-policy.h)
target_link_libraries(obs-nvenc-test FFnvcodec::FFnvcodec)

target_include_directories(obs-nvenc-test PRIVATE "${CMAKE_SOURCE_DIR}/libobs")

# Run deterministic iterative-selection and state-machine checks without
# loading NVENC, CUDA, NVML or requiring a supported GPU.
if(NOT CMAKE_CROSSCOMPILING)
  add_custom_target(
    obs-nvenc-logic-test
    COMMAND $<TARGET_FILE:obs-nvenc-test> --logic-only
    DEPENDS obs-nvenc-test
    COMMENT "Running hardware-free NVENC iterative-encoding logic tests"
    USES_TERMINAL
    VERBATIM
  )
endif()

if(BUILD_TESTING)
  add_test(NAME obs-nvenc-iterative-logic COMMAND obs-nvenc-test --logic-only)
endif()

if(OS_WINDOWS)
  configure_file(cmake/windows/obs-module.rc.in obs-nvenc-test.rc)
  target_sources(obs-nvenc-test PRIVATE obs-nvenc-test.rc)
endif()

set_target_properties_obs(obs-nvenc-test PROPERTIES FOLDER plugins/obs-nvenc)
