# Copyright 2026 The sectioned-zstd Authors.
# SPDX-License-Identifier: Apache-2.0

# `basic`, `weekly_updates`, and `evaluate_sections` use ZSTD directly (to show that every ZSTD
# decompressor reads sectioned frames).
foreach (example basic weekly_updates evaluate_sections)
  add_executable(${example} ${example}.cpp)
  target_link_libraries(${example} PRIVATE sectioned_zstd ${SECTIONED_ZSTD_ZSTD}
                        sectioned_zstd_warnings)
endforeach ()

add_executable(sectioned-zstd sectioned_zstd_cli.cpp)
target_link_libraries(sectioned-zstd PRIVATE sectioned_zstd sectioned_zstd_warnings)

# Run the examples and a round trip through the command-line tool as tests.
if (SECTIONED_ZSTD_BUILD_TESTS)
  add_test(NAME example.basic COMMAND basic)
  add_test(NAME example.weekly_updates COMMAND weekly_updates 2 200000)
  add_test(NAME example.evaluate_sections COMMAND evaluate_sections --synthetic 5)
  add_test(NAME example.cli_round_trip
           COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:sectioned-zstd>
                   -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_round_trip
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_round_trip.cmake)
endif ()
