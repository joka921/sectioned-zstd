// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_TESTS_TESTHELPERS_H
#define SECTIONED_ZSTD_TESTS_TESTHELPERS_H

#include <gtest/gtest.h>
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// Helpers that are shared by the tests: deterministic test data with different
// compression properties, plain ZSTD compression, and matchers for
// `Expected`.
namespace testHelpers {

using Bytes = std::vector<char>;
using Sizes = std::vector<uint64_t>;

// Return compressible bytes that are deterministic for a given `seed` and large
// enough to be split into several blocks.
inline Bytes someData(size_t numBytes, unsigned seed) {
  std::mt19937 generator{seed};
  Bytes result;
  while (result.size() < numBytes) {
    auto word = std::to_string(generator() % 10000);
    result.insert(result.end(), word.begin(), word.end());
    result.push_back(static_cast<char>(generator() % 3));
  }
  result.resize(numBytes);
  return result;
}

// Return bytes that resemble typical binary data: numbers as text, separated
// by runs of up to 15 zero bytes (like small integers that are stored in 64
// bits). Such data contains the repetitions that a unit needs to end in the
// start state (see `IndependentUnit.h`). Deterministic for a given `seed`.
inline Bytes binaryLike(size_t numBytes, unsigned seed) {
  std::mt19937 generator{seed};
  Bytes result;
  while (result.size() < numBytes) {
    auto word = std::to_string(generator() % 100000);
    result.insert(result.end(), word.begin(), word.end());
    result.insert(result.end(), generator() % 16, '\0');
  }
  result.resize(numBytes);
  return result;
}

// Return `numBytes` pseudo-random bytes, which contain (almost) no matches.
inline Bytes randomBytes(size_t numBytes, unsigned seed) {
  std::mt19937 generator{seed};
  Bytes result(numBytes);
  for (auto& byte : result) {
    byte = static_cast<char>(generator());
  }
  return result;
}

// Return compressible data without matches close to its end, which cannot end
// in the start state (see `IndependentUnit.h`): zeros followed by random bytes
// that are longer than the uncompressed tail of a unit.
inline Bytes compressibleWithoutFinalMatches(unsigned seed) {
  Bytes result(400'000, '\0');
  auto random = randomBytes(100'000, seed);
  result.insert(result.end(), random.begin(), random.end());
  return result;
}

// Return the concatenation of the `parts`.
inline Bytes concat(const std::vector<Bytes>& parts) {
  Bytes result;
  for (const auto& part : parts) {
    result.insert(result.end(), part.begin(), part.end());
  }
  return result;
}

// Return the concatenation of `a` and `b`.
inline Bytes concat(const Bytes& a, const Bytes& b) { return concat({a, b}); }

// Return the sizes of the `parts`.
inline Sizes sizesOf(const std::vector<Bytes>& parts) {
  Sizes result;
  for (const auto& part : parts) {
    result.push_back(part.size());
  }
  return result;
}

// Return true iff `a` and `b` have the same elements.
template <typename A, typename B>
bool rangesEqual(const A& a, const B& b) {
  return std::equal(std::begin(a), std::end(a), std::begin(b), std::end(b));
}

// Compress `data` with `ZSTD_compress` at the given level (without a
// checksum).
inline Bytes compress(sectioned_zstd::ConstBytes data, int level = 1) {
  Bytes result(ZSTD_compressBound(data.size()));
  size_t size = ZSTD_compress(result.data(), result.size(), data.data(),
                              data.size(), level);
  EXPECT_FALSE(ZSTD_isError(size));
  result.resize(size);
  return result;
}

// Compress `data` with ZSTD at level 1 into a frame with a checksum.
inline Bytes compressWithChecksum(const Bytes& data) {
  ZSTD_CCtx* context = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(context, ZSTD_c_compressionLevel, 1);
  ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
  Bytes result(ZSTD_compressBound(data.size()));
  size_t size = ZSTD_compress2(context, result.data(), result.size(),
                               data.data(), data.size());
  ZSTD_freeCCtx(context);
  EXPECT_FALSE(ZSTD_isError(size));
  result.resize(size);
  return result;
}

// Decompress `compressed` with plain `ZSTD_decompress` into a buffer whose size
// is the content size of its first frame, like a reader that knows nothing
// about sectioned frames. Return an empty vector on failure.
inline Bytes plainDecompress(sectioned_zstd::ConstBytes compressed) {
  auto size = ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN) {
    ADD_FAILURE() << "no content size";
    return {};
  }
  Bytes result(size);
  size_t decompressed = ZSTD_decompress(result.data(), result.size(),
                                        compressed.data(), compressed.size());
  if (ZSTD_isError(decompressed) || decompressed != size) {
    ADD_FAILURE() << "decompression failed";
    return {};
  }
  return result;
}

// Return success iff the `expected` holds a value. On failure, report the
// message of the error.
template <typename T>
::testing::AssertionResult hasValue(
    const sectioned_zstd::Expected<T>& expected) {
  if (expected.hasValue()) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << "unexpected error: " << expected.error().message_;
}

// Return success iff the `expected` holds an error whose message contains the
// `substring`.
template <typename T>
::testing::AssertionResult isError(const sectioned_zstd::Expected<T>& expected,
                                   std::string_view substring = "") {
  if (expected.hasValue()) {
    return ::testing::AssertionFailure()
           << "expected an error, but got a value";
  }
  if (expected.error().message_.find(substring) == std::string::npos) {
    return ::testing::AssertionFailure()
           << "the error message \"" << expected.error().message_
           << "\" does not contain \"" << substring << "\"";
  }
  return ::testing::AssertionSuccess();
}

// Same as above, but also check the `code` of the error.
template <typename T>
::testing::AssertionResult isError(const sectioned_zstd::Expected<T>& expected,
                                   sectioned_zstd::ErrorCode code,
                                   std::string_view substring = "") {
  auto result = isError(expected, substring);
  if (!result) {
    return result;
  }
  if (expected.error().code_ != code) {
    return ::testing::AssertionFailure()
           << "the error code is " << toString(expected.error().code_)
           << " instead of " << toString(code) << " (message: \""
           << expected.error().message_ << "\")";
  }
  return ::testing::AssertionSuccess();
}

}  // namespace testHelpers

#endif  // SECTIONED_ZSTD_TESTS_TESTHELPERS_H
