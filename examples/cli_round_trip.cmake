# Copyright 2026 The sectioned-zstd Authors.
# SPDX-License-Identifier: Apache-2.0
#
# A round trip through the command-line tool: compress two versions of a file,
# compute the diff, apply it, and check that the result is the second version
# (byte for byte), and that it decompresses to the second file.
#
# Usage: cmake -DCLI=<path to sectioned-zstd> -DWORK_DIR=<dir> -P cli_round_trip.cmake

file(REMOVE_RECURSE ${WORK_DIR})
file(MAKE_DIRECTORY ${WORK_DIR})

# Run the tool with the given arguments and fail if it fails.
function(run)
  execute_process(COMMAND ${CLI} ${ARGN} RESULT_VARIABLE result
                  OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if (NOT result EQUAL 0)
    message(FATAL_ERROR "`sectioned-zstd ${ARGN}` failed: ${error}")
  endif ()
  message(STATUS "${output}")
endfunction()

# Two versions of a file of 200 lines of 1000 bytes each, which differ in one
# line.
set(line "")
foreach (i RANGE 99)
  string(APPEND line "0123456789")
endforeach ()
set(v1 "")
set(v2 "")
foreach (i RANGE 199)
  string(APPEND v1 "${line}\n")
  if (i EQUAL 150)
    string(APPEND v2 "a changed line\n")
  else ()
    string(APPEND v2 "${line}\n")
  endif ()
endforeach ()
file(WRITE ${WORK_DIR}/v1.txt "${v1}")
file(WRITE ${WORK_DIR}/v2.txt "${v2}")

run(compress ${WORK_DIR}/v1.txt ${WORK_DIR}/v1.szst --chunk 50000)
run(compress ${WORK_DIR}/v2.txt ${WORK_DIR}/v2.szst --chunk 50000
    --base ${WORK_DIR}/v1.szst)
run(diff ${WORK_DIR}/v1.szst ${WORK_DIR}/v2.szst ${WORK_DIR}/v1-to-v2.diff)
run(apply ${WORK_DIR}/v1.szst ${WORK_DIR}/v1-to-v2.diff ${WORK_DIR}/applied.szst)
run(decompress ${WORK_DIR}/applied.szst ${WORK_DIR}/applied.txt)
run(info ${WORK_DIR}/applied.szst)
run(info ${WORK_DIR}/v1-to-v2.diff)

# The same with automatic sections. Each line ends with a run of 20 equal
# bytes, after which a section can end (see `Chunking.h`).
set(v3 "")
set(v4 "")
foreach (i RANGE 1999)
  set(line3 "line ${i}: 00000000000000000000\n")
  string(APPEND v3 "${line3}")
  if (i EQUAL 300)
    string(APPEND v4 "an inserted line\n")
  endif ()
  if (NOT i EQUAL 1500)
    string(APPEND v4 "${line3}")
  endif ()
endforeach ()
file(WRITE ${WORK_DIR}/v3.txt "${v3}")
file(WRITE ${WORK_DIR}/v4.txt "${v4}")
run(compress ${WORK_DIR}/v3.txt ${WORK_DIR}/v3.szst --auto 4K)
run(compress ${WORK_DIR}/v4.txt ${WORK_DIR}/v4.szst --auto 4K
    --base ${WORK_DIR}/v3.szst)
run(diff ${WORK_DIR}/v3.szst ${WORK_DIR}/v4.szst ${WORK_DIR}/v3-to-v4.diff)
run(apply ${WORK_DIR}/v3.szst ${WORK_DIR}/v3-to-v4.diff ${WORK_DIR}/applied4.szst)
run(decompress ${WORK_DIR}/applied4.szst ${WORK_DIR}/applied4.txt)

# Automatic sections within fixed sections, the first of which (prefixed by
# `=`) is not split. It is a single section of its own, so the output of
# `info` has to name its size.
string(LENGTH "${v3}" v3Size)
math(EXPR rest "${v3Size} - 20000")
run(compress ${WORK_DIR}/v3.txt ${WORK_DIR}/v3-fixed.szst --auto 4K
    --sections =20000,${rest})
execute_process(COMMAND ${CLI} info ${WORK_DIR}/v3-fixed.szst
                OUTPUT_VARIABLE info RESULT_VARIABLE result)
if (NOT result EQUAL 0 OR NOT info MATCHES "section 0: 20000 bytes")
  message(FATAL_ERROR "The unsplit section is missing: ${info}")
endif ()

foreach (pair "v2.szst;applied.szst" "v2.txt;applied.txt"
         "v4.szst;applied4.szst" "v4.txt;applied4.txt")
  list(GET pair 0 expected)
  list(GET pair 1 actual)
  execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
                  ${WORK_DIR}/${expected} ${WORK_DIR}/${actual}
                  RESULT_VARIABLE different)
  if (different)
    message(FATAL_ERROR "${actual} differs from ${expected}")
  endif ()
endforeach ()
