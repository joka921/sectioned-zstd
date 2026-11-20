// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_DETAIL_ASSERT_H
#define SECTIONED_ZSTD_DETAIL_ASSERT_H

#include <stdexcept>
#include <string>

// Internal consistency checks. The library never throws for invalid INPUT
// (that is reported via `Expected`, see `Expected.h`); a failed `SZ_ASSERT`
// means that the library itself (or a caller that violated a documented
// precondition) has a bug. It throws a `std::logic_error`, so that such a bug
// cannot silently corrupt data.
namespace sectioned_zstd::detail {

// Throw the `std::logic_error` for a failed `SZ_ASSERT`.
[[noreturn]] inline void assertionFailed(const char* condition,
                                         const char* file, int line) {
  throw std::logic_error{std::string{"sectioned-zstd: assertion `"} +
                         condition + "` failed at " + file + ":" +
                         std::to_string(line)};
}

}  // namespace sectioned_zstd::detail

// Check the `condition`, see above.
#define SZ_ASSERT(condition)                                          \
  do {                                                                \
    if (!(condition)) {                                               \
      ::sectioned_zstd::detail::assertionFailed(#condition, __FILE__, \
                                                __LINE__);            \
    }                                                                 \
  } while (false)

#endif  // SECTIONED_ZSTD_DETAIL_ASSERT_H
