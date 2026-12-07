# Copyright 2026 The sectioned-zstd Authors.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.16)
project(sectioned_zstd VERSION 0.1.0 LANGUAGES CXX)

# Tests and examples are only built by default if this is the top-level
# project (not when it is used via `add_subdirectory` or `FetchContent`).
if (CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(SECTIONED_ZSTD_IS_TOP_LEVEL ON)
else ()
  set(SECTIONED_ZSTD_IS_TOP_LEVEL OFF)
endif ()
option(SECTIONED_ZSTD_BUILD_TESTS "Build the unit tests" ${SECTIONED_ZSTD_IS_TOP_LEVEL})
option(SECTIONED_ZSTD_BUILD_EXAMPLES "Build the examples" ${SECTIONED_ZSTD_IS_TOP_LEVEL})
option(SECTIONED_ZSTD_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(SECTIONED_ZSTD_ZSTD_TARGET "" CACHE STRING
    "An existing CMake target for ZSTD to link against (default: find ZSTD on the system)")

if (NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif ()
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ______________________________________________________________________________
# ZSTD (version 1.4.0 or newer, only its stable API is used).
if (SECTIONED_ZSTD_ZSTD_TARGET)
  set(SECTIONED_ZSTD_ZSTD ${SECTIONED_ZSTD_ZSTD_TARGET})
else ()
  find_path(ZSTD_INCLUDE_DIR zstd.h)
  find_library(ZSTD_LIBRARY NAMES zstd libzstd zstd_static)
  if (NOT ZSTD_INCLUDE_DIR OR NOT ZSTD_LIBRARY)
    message(FATAL_ERROR "ZSTD was not found. Set `ZSTD_INCLUDE_DIR` and "
        "`ZSTD_LIBRARY`, or `SECTIONED_ZSTD_ZSTD_TARGET`.")
  endif ()
  file(STRINGS "${ZSTD_INCLUDE_DIR}/zstd.h" ZSTD_VERSION_LINES
       REGEX "#define ZSTD_VERSION_(MAJOR|MINOR|RELEASE) +[0-9]+")
  foreach (part MAJOR MINOR RELEASE)
    string(REGEX REPLACE ".*#define ZSTD_VERSION_${part} +([0-9]+).*" "\\1"
           ZSTD_VERSION_${part} "${ZSTD_VERSION_LINES}")
  endforeach ()
  set(ZSTD_VERSION "${ZSTD_VERSION_MAJOR}.${ZSTD_VERSION_MINOR}.${ZSTD_VERSION_RELEASE}")
  if (ZSTD_VERSION VERSION_LESS 1.4.0)
    message(FATAL_ERROR "sectioned-zstd needs ZSTD 1.4.0 or newer, found ${ZSTD_VERSION}")
  endif ()
  message(STATUS "sectioned-zstd: using ZSTD ${ZSTD_VERSION} (${ZSTD_LIBRARY})")
  add_library(sectioned_zstd_libzstd INTERFACE)
  target_include_directories(sectioned_zstd_libzstd INTERFACE ${ZSTD_INCLUDE_DIR})
  target_link_libraries(sectioned_zstd_libzstd INTERFACE ${ZSTD_LIBRARY})
  set(SECTIONED_ZSTD_ZSTD sectioned_zstd_libzstd)
endif ()

# ______________________________________________________________________________
# The library.
add_library(sectioned_zstd
    src/Chunking.cpp
    src/ContentHash.cpp
    src/EntryIndependence.cpp
    src/FrameBlocks.cpp
    src/FrameHeader.cpp
    src/HandWrittenBlocks.cpp
    src/IndependentUnit.cpp
    src/PatchFrom.cpp
    src/SectionedDiff.cpp
    src/SectionedFrame.cpp
    src/SkippableFrame.cpp)
add_library(sectioned_zstd::sectioned_zstd ALIAS sectioned_zstd)
target_include_directories(sectioned_zstd PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(sectioned_zstd PUBLIC cxx_std_17)
# The public headers do not include `zstd.h`, so ZSTD is a private dependency.
target_link_libraries(sectioned_zstd PRIVATE ${SECTIONED_ZSTD_ZSTD})

# The warnings for the targets of this project.
add_library(sectioned_zstd_warnings INTERFACE)
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(sectioned_zstd_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
  if (SECTIONED_ZSTD_WARNINGS_AS_ERRORS)
    target_compile_options(sectioned_zstd_warnings INTERFACE -Werror)
  endif ()
endif ()
target_link_libraries(sectioned_zstd PRIVATE $<BUILD_INTERFACE:sectioned_zstd_warnings>)

include(GNUInstallDirs)
install(TARGETS sectioned_zstd ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/sectioned_zstd DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# ______________________________________________________________________________
if (SECTIONED_ZSTD_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif ()
if (SECTIONED_ZSTD_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif ()
