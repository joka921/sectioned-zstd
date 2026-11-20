// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/detail/LittleEndian.h"

using namespace sectioned_zstd;

// An `Expected` holds either a value or an error, and accessing the wrong one
// is a bug that is detected.
TEST(Expected, valueOrError) {
  Expected<std::string> value{std::string{"hello"}};
  ASSERT_TRUE(value.hasValue());
  EXPECT_EQ(value.value(), "hello");
  EXPECT_EQ(value->size(), 5u);
  EXPECT_ANY_THROW(value.error());
  EXPECT_EQ(std::move(value).value(), "hello");

  Expected<std::string> error{Error{"something is wrong"}};
  ASSERT_FALSE(error.hasValue());
  EXPECT_EQ(error.error().message_, "something is wrong");
  EXPECT_ANY_THROW(error.value());
  const auto& constError = error;
  EXPECT_ANY_THROW(constError.value());
  EXPECT_EQ(std::move(error).error().message_, "something is wrong");

  Expected<void> success;
  EXPECT_TRUE(success.hasValue());
  EXPECT_ANY_THROW(success.error());
  Expected<void> failure{Error{"failed"}};
  ASSERT_FALSE(failure.hasValue());
  EXPECT_EQ(failure.error().message_, "failed");
  EXPECT_EQ(std::move(failure).error().message_, "failed");
}

// Integers are written and read in little-endian order, independently of the
// byte order of the platform.
TEST(LittleEndian, readAndAppend) {
  using namespace sectioned_zstd::detail;
  std::vector<char> bytes;
  appendLittleEndian<3>(bytes, 0x123456);
  EXPECT_EQ(bytes, (std::vector<char>{0x56, 0x34, 0x12}));
  EXPECT_EQ(readLittleEndian<3>(bytes), 0x123456u);
  EXPECT_EQ(readLittleEndian<1>(bytes), 0x56u);
  // Bytes >= 128 are not sign-extended.
  bytes.clear();
  appendLittleEndian<8>(bytes, 0xFFEEDDCCBBAA9988);
  EXPECT_EQ(readLittleEndian<8>(bytes), 0xFFEEDDCCBBAA9988u);
  EXPECT_EQ(readLittleEndian<2>(bytes), 0x9988u);
  // Too few bytes to read, or a value that does not fit, are bugs.
  EXPECT_ANY_THROW(readLittleEndian<4>(ConstBytes{bytes}.first(3)));
  EXPECT_ANY_THROW(appendLittleEndian<1>(bytes, 256));
}
