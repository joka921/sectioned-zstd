// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/PatchFrom.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {
// Return a copy of `data` with a few modifications: some bytes are changed,
// some are inserted, and some are deleted.
Bytes modified(const Bytes& data) {
  Bytes result{data};
  result[1000] ^= 1;
  result.insert(result.begin() + 200'000, {'n', 'e', 'w'});
  result.erase(result.begin() + 300'000, result.begin() + 300'100);
  return result;
}

// Decompress the `compressed` data, which decompresses to `size` bytes, with
// the `reference`.
Expected<Bytes> decompress(ConstBytes reference, ConstBytes compressed,
                           size_t size) {
  Bytes result(size);
  auto decompressed = decompressWithReference(reference, compressed, result);
  if (!decompressed.hasValue()) {
    return std::move(decompressed).error();
  }
  EXPECT_EQ(decompressed.value(), size);
  return result;
}
}  // namespace

// A modified version of the reference is compressed to a tiny patch, which
// only decompresses with the same reference.
TEST(PatchFrom, roundTrip) {
  auto reference = binaryLike(500'000, 1);
  auto data = modified(reference);
  auto patch = compressWithReference(reference, data, 19);
  ASSERT_TRUE(hasValue(patch));
  // The patch is much smaller than the data compressed on its own.
  EXPECT_LT(patch->size(), 1000u);
  EXPECT_GT(compress(data, 19).size(), 100'000u);
  auto decompressed = decompress(reference, patch.value(), data.size());
  ASSERT_TRUE(hasValue(decompressed));
  EXPECT_EQ(decompressed.value(), data);

  // A different reference is detected (via the checksum of the frame).
  auto otherReference = binaryLike(500'000, 2);
  EXPECT_TRUE(isError(decompress(otherReference, patch.value(), data.size()),
                      ErrorCode::ZstdFailure));
  // Too small output.
  EXPECT_TRUE(isError(decompress(reference, patch.value(), data.size() - 1),
                      ErrorCode::ZstdFailure));
  // A corrupted patch.
  auto corrupted = patch.value();
  corrupted[corrupted.size() / 2] ^= 1;
  EXPECT_TRUE(isError(decompress(reference, corrupted, data.size())));
}

// Empty data and an empty reference are fine, and so is a reference that
// overlaps with the data in memory.
TEST(PatchFrom, edgeCases) {
  auto data = binaryLike(100'000, 3);
  for (const auto& [reference, content] :
       {std::pair{Bytes{}, data}, std::pair{data, Bytes{}},
        std::pair{Bytes{}, Bytes{}}}) {
    auto patch = compressWithReference(reference, content, 3);
    ASSERT_TRUE(hasValue(patch));
    auto decompressed = decompress(reference, patch.value(), content.size());
    ASSERT_TRUE(hasValue(decompressed));
    EXPECT_EQ(decompressed.value(), content);
  }
  // The data is a part of the reference.
  ConstBytes part = ConstBytes{data}.subspan(1000, 50'000);
  auto patch = compressWithReference(data, part, 3);
  ASSERT_TRUE(hasValue(patch));
  EXPECT_LT(patch->size(), 100u);
  auto decompressed = decompress(data, patch.value(), part.size());
  ASSERT_TRUE(hasValue(decompressed));
  EXPECT_TRUE(rangesEqual(decompressed.value(), part));
}
