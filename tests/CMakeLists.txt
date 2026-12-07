# Copyright 2026 The sectioned-zstd Authors.
# SPDX-License-Identifier: Apache-2.0

# GoogleTest: use an installed version if there is one, otherwise download it.
find_package(GTest QUIET)
if (NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(googletest
      URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
      URL_HASH SHA256=8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif ()
include(GoogleTest)

# One test binary per test file. The tests also use ZSTD directly (to check
# that every ZSTD decompressor reads the frames of this library).
function(sectioned_zstd_add_test name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE sectioned_zstd ${SECTIONED_ZSTD_ZSTD}
                        GTest::gtest_main sectioned_zstd_warnings)
  gtest_discover_tests(${name})
endfunction()

sectioned_zstd_add_test(ExpectedTest)
sectioned_zstd_add_test(FrameHeaderTest)
sectioned_zstd_add_test(FrameBlocksTest)
sectioned_zstd_add_test(SkippableFrameTest)
sectioned_zstd_add_test(IndependentUnitTest)
sectioned_zstd_add_test(SectionedFrameTest)
sectioned_zstd_add_test(ContentHashTest)
sectioned_zstd_add_test(PatchFromTest)
sectioned_zstd_add_test(SectionedDiffTest)
sectioned_zstd_add_test(ChunkingTest)
sectioned_zstd_add_test(EndToEndTest)
sectioned_zstd_add_test(EntryIndependenceTest)
