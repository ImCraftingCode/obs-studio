project(obs-cmocka)

find_package(CMocka CONFIG REQUIRED)

# Imported FFmpeg targets are directory-scoped; resolve them for this test directory.
find_package(FFmpeg 8.1.3 REQUIRED avcodec avformat avutil)

# Serializer test
add_executable(test_serializer test_serializer.c)
target_include_directories(test_serializer PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_serializer PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})
add_test(test_serializer ${CMAKE_CURRENT_BINARY_DIR}/test_serializer)

# darray test
add_executable(test_darray test_darray.c)
target_include_directories(test_darray PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_darray PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_darray ${CMAKE_CURRENT_BINARY_DIR}/test_darray)

# bitstream test
add_executable(test_bitstream test_bitstream.c)
target_include_directories(test_bitstream PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_bitstream PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_bitstream ${CMAKE_CURRENT_BINARY_DIR}/test_bitstream)

# OS path test
add_executable(test_os_path test_os_path.c)
target_include_directories(test_os_path PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(test_os_path PRIVATE OBS::libobs ${CMOCKA_LIBRARIES})

add_test(test_os_path ${CMAKE_CURRENT_BINARY_DIR}/test_os_path)

# Hybrid MP4 recording admission-budget tests
add_executable(test_mp4_record_budget test_mp4_record_budget.c)
target_include_directories(test_mp4_record_budget PRIVATE ${CMOCKA_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/plugins/obs-outputs)
target_link_libraries(test_mp4_record_budget PRIVATE ${CMOCKA_LIBRARIES})
add_test(test_mp4_record_budget ${CMAKE_CURRENT_BINARY_DIR}/test_mp4_record_budget)


# GPU encoder memory-budget selection tests
add_executable(test_gpu_encode_budget test_gpu_encode_budget.c)
target_include_directories(test_gpu_encode_budget PRIVATE ${CMAKE_SOURCE_DIR}/libobs)
target_link_libraries(test_gpu_encode_budget PRIVATE ${CMOCKA_LIBRARIES})
add_test(test_gpu_encode_budget ${CMAKE_CURRENT_BINARY_DIR}/test_gpu_encode_budget)

# FFmpeg MOV regression: cleanly finalise hybrid fragmented MP4 with no packets.
add_executable(test_mp4_empty_finalisation test_mp4_empty_finalisation.c)
target_include_directories(test_mp4_empty_finalisation PRIVATE ${CMOCKA_INCLUDE_DIR})
target_link_libraries(
  test_mp4_empty_finalisation
  PRIVATE
    ${CMOCKA_LIBRARIES}
    FFmpeg::avcodec
    FFmpeg::avformat
    FFmpeg::avutil
)
add_test(test_mp4_empty_finalisation ${CMAKE_CURRENT_BINARY_DIR}/test_mp4_empty_finalisation)

# Encoder timestamp rational conversion tests
add_executable(test_packet_timebase test_packet_timebase.c)
target_include_directories(test_packet_timebase PRIVATE ${CMAKE_SOURCE_DIR}/libobs)
target_link_libraries(test_packet_timebase PRIVATE ${CMOCKA_LIBRARIES})
add_test(test_packet_timebase ${CMAKE_CURRENT_BINARY_DIR}/test_packet_timebase)

# Multi-track decode-timestamp interleaving readiness tests
add_executable(test_output_interleaver test_output_interleaver.c)
target_include_directories(test_output_interleaver PRIVATE ${CMAKE_SOURCE_DIR}/libobs)
target_link_libraries(test_output_interleaver PRIVATE ${CMOCKA_LIBRARIES})
add_test(test_output_interleaver ${CMAKE_CURRENT_BINARY_DIR}/test_output_interleaver)
