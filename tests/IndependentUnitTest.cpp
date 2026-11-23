// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <zstd.h>

#include <random>
#include <string>
#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/FrameBlocks.h"
#include "sectioned_zstd/HandWrittenBlocks.h"
#include "sectioned_zstd/IndependentUnit.h"
#include "sectioned_zstd/detail/LittleEndian.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// Return a frame that consists of the given `blocks` (the last of which is
// marked as the last block) and decompresses to `contentSize` bytes.
Bytes frameOf(const Bytes& blocks, uint64_t contentSize) {
  Bytes frame;
  SingleSegmentFrame::appendHeader(frame, contentSize);
  frame.insert(frame.end(), blocks.begin(), blocks.end());
  auto blockSpan = MutableBytes{frame}.subspan(SingleSegmentFrame::headerSize);
  EXPECT_TRUE(hasValue(setLastBlockFlag(
      blockSpan, lastBlockHeaderOffset(blockSpan).value(), true)));
  return frame;
}

// Decompress the `frame` with ZSTD and return the result (empty on failure).
Bytes decompress(const Bytes& frame, size_t contentSize) {
  Bytes result(contentSize);
  size_t size =
      ZSTD_decompress(result.data(), result.size(), frame.data(), frame.size());
  EXPECT_FALSE(ZSTD_isError(size)) << ZSTD_getErrorName(size);
  return ZSTD_isError(size) ? Bytes{} : result;
}
}  // namespace

// A hand-written single-match block copies three bytes from the given offset,
// also for offsets that need more than one byte in the bitstream, and also if
// the match overlaps itself (offset 1).
TEST(HandWrittenBlocks, singleMatchBlock) {
  Bytes literals = randomBytes(2000, 1);
  Bytes blocks;
  appendRawBlocks(blocks, literals);
  for (uint32_t offset : {8u, 1u, 1000u, 2000u}) {
    EXPECT_TRUE(hasValue(appendSingleMatchBlock(blocks, offset)));
  }

  Bytes expected = literals;
  auto copyMatch = [&expected](size_t offset) {
    for (size_t i = 0; i < 3; ++i) {
      expected.push_back(expected[expected.size() - offset]);
    }
  };
  copyMatch(8);
  copyMatch(1);
  copyMatch(1000);
  copyMatch(2000);
  EXPECT_EQ(decompress(frameOf(blocks, expected.size()), expected.size()),
            expected);

  // Invalid offsets are rejected, and nothing is appended.
  const auto sizeBefore = blocks.size();
  EXPECT_TRUE(isError(appendSingleMatchBlock(blocks, 0), "Invalid offset"));
  EXPECT_TRUE(
      isError(appendSingleMatchBlock(blocks, 1u << 30), "Invalid offset"));
  EXPECT_EQ(blocks.size(), sizeBefore);
}

// Large literals are split into several raw blocks.
TEST(HandWrittenBlocks, rawBlocks) {
  Bytes literals = randomBytes(300'000, 2);
  Bytes blocks;
  appendRawBlocks(blocks, Bytes{});
  EXPECT_TRUE(blocks.empty());
  appendRawBlocks(blocks, literals);
  EXPECT_EQ(blocks.size(), literals.size() + 3 * BlockHeader::size);
  EXPECT_EQ(decompress(frameOf(blocks, literals.size()), literals.size()),
            literals);
}

// A unit that ends in the start state can be followed by any other unit, and
// each unit can also be decompressed on its own.
TEST(IndependentUnit, unitsCanBeCombined) {
  auto first = binaryLike(500'000, 3);
  auto second = binaryLike(200'000, 4);
  auto firstUnit = compressIndependentUnit(first, 3, true);
  ASSERT_TRUE(hasValue(firstUnit));
  EXPECT_TRUE(firstUnit->endsInStartState_);
  // The compression is not much worse than a regular compression.
  auto regularSize = compressIndependentUnit(first, 3, false)->blocks_.size();
  EXPECT_LT(firstUnit->blocks_.size(), regularSize + regularSize / 20);
  auto secondUnit = compressIndependentUnit(second, 1, false);
  ASSERT_TRUE(hasValue(secondUnit));
  EXPECT_FALSE(secondUnit->endsInStartState_);

  auto combined = concat(firstUnit->blocks_, secondUnit->blocks_);
  auto expected = concat(first, second);
  EXPECT_EQ(decompress(frameOf(combined, expected.size()), expected.size()),
            expected);

  // Each unit on its own.
  for (const auto& [unit, data] : {std::pair{&firstUnit.value(), &first},
                                   std::pair{&secondUnit.value(), &second}}) {
    Bytes out(data->size());
    EXPECT_TRUE(hasValue(SingleSegmentFrame::decompressBlocks(
        unit->blocks_, data->size(), out)));
    EXPECT_EQ(out, *data);
  }
}

// Data without matches close to its end is stored uncompressed in raw blocks
// if this is cheap (random, short, or empty data), otherwise it cannot end in
// the start state.
TEST(IndependentUnit, withoutFinalMatches) {
  // Return true iff `unit` consists of raw blocks that decompress to `data`.
  auto isRawUnitOf = [](const CompressedUnit& unit, const Bytes& data) {
    Bytes out(data.size());
    size_t position = 0;
    while (position < unit.blocks_.size()) {
      auto block =
          BlockHeader::read(ConstBytes{unit.blocks_}.subspan(position));
      if (!block.hasValue() || block->type_ != BlockHeader::Type::Raw) {
        return false;
      }
      position += block->totalSize();
    }
    return unit.endsInStartState_ &&
           SingleSegmentFrame::decompressBlocks(unit.blocks_, data.size(), out)
               .hasValue() &&
           out == data;
  };
  for (const auto& data :
       {randomBytes(500'000, 5), Bytes(5, 'x'), Bytes{},
        concat(Bytes(1000, '\0'), randomBytes(500'000, 6))}) {
    auto unit = compressIndependentUnit(data, 3, true);
    ASSERT_TRUE(hasValue(unit));
    EXPECT_TRUE(isRawUnitOf(unit.value(), data));
    // A raw unit can be followed by any other unit.
    auto next = binaryLike(10'000, 8);
    auto nextUnit = compressIndependentUnit(next, 3, false).value();
    auto expected = concat(data, next);
    EXPECT_EQ(decompress(frameOf(concat(unit->blocks_, nextUnit.blocks_),
                                 expected.size()),
                         expected.size()),
              expected);
  }
  // Compressible data without final matches cannot end in the start state, so
  // it is compressed regularly.
  auto withoutMatches =
      compressIndependentUnit(compressibleWithoutFinalMatches(7), 3, true);
  ASSERT_TRUE(hasValue(withoutMatches));
  EXPECT_FALSE(withoutMatches->endsInStartState_);
  EXPECT_EQ(
      withoutMatches->blocks_,
      compressIndependentUnit(compressibleWithoutFinalMatches(7), 3, false)
          ->blocks_);
  // Followed by a few zeros, it is compressed with the final matches.
  auto withZeros = concat(compressibleWithoutFinalMatches(7), Bytes(20, '\0'));
  auto unit = compressIndependentUnit(withZeros, 3, true);
  ASSERT_TRUE(hasValue(unit));
  EXPECT_LT(unit->blocks_.size(), withZeros.size() / 2);
  Bytes out(withZeros.size());
  EXPECT_TRUE(hasValue(SingleSegmentFrame::decompressBlocks(
      unit->blocks_, withZeros.size(), out)));
  EXPECT_EQ(out, withZeros);

  // Without the start state, everything can be compressed, also empty data.
  for (const auto& data : {randomBytes(1000, 7), Bytes{}}) {
    auto plain = compressIndependentUnit(data, 3, false);
    ASSERT_TRUE(hasValue(plain));
    Bytes decompressed(data.size());
    EXPECT_TRUE(hasValue(SingleSegmentFrame::decompressBlocks(
        plain->blocks_, data.size(), decompressed)));
    EXPECT_EQ(decompressed, data);
  }
}

// A sorted array of 64-bit integers never repeats with a period of 4 bytes (the
// high bytes of neighboring values are equal, the low bytes differ), so its
// compression cannot end in the start state. A few zero bytes at its end (for
// example, padding that the writer of the data adds) are enough.
TEST(IndependentUnit, sortedIntegerArrays) {
  std::mt19937_64 generator{1};
  Bytes sorted;
  uint64_t value = 0;
  for (size_t i = 0; i < 100'000; ++i) {
    value += 1 + generator() % 8;
    detail::appendLittleEndian<8>(sorted, value);
  }
  auto unit = compressIndependentUnit(sorted, 3, true);
  ASSERT_TRUE(hasValue(unit));
  EXPECT_FALSE(unit->endsInStartState_);
  auto padded = concat(sorted, Bytes(16, '\0'));
  unit = compressIndependentUnit(padded, 3, true);
  ASSERT_TRUE(hasValue(unit));
  EXPECT_TRUE(unit->endsInStartState_);
  Bytes out(padded.size());
  EXPECT_TRUE(hasValue(
      SingleSegmentFrame::decompressBlocks(unit->blocks_, padded.size(), out)));
  EXPECT_EQ(out, padded);
}

// `hasFinalMatchesNearEnd` only looks at the given end of the data.
TEST(IndependentUnit, hasFinalMatchesNearEnd) {
  auto data = binaryLike(100'000, 1);
  EXPECT_TRUE(hasFinalMatchesNearEnd(data, data.size()));
  EXPECT_TRUE(hasFinalMatchesNearEnd(ConstBytes{data}.last(1000), 10'000'000));
  EXPECT_FALSE(hasFinalMatchesNearEnd(randomBytes(10'000, 2), 10'000));
  EXPECT_FALSE(hasFinalMatchesNearEnd({}, 0));
  // After random bytes, 16 zero bytes are not enough (the three matches must
  // not overlap, and the first one refers to 8 bytes before it), but 17 are.
  EXPECT_FALSE(hasFinalMatchesNearEnd(
      concat(randomBytes(100, 3), Bytes(16, '\0')), 116));
  EXPECT_TRUE(hasFinalMatchesNearEnd(
      concat(randomBytes(100, 3), Bytes(17, '\0')), 117));
  // The matches must start at most `max(4096, totalSize / 20)` bytes before
  // the end.
  auto lateMatches = concat(Bytes(17, '\0'), randomBytes(5000, 4));
  EXPECT_FALSE(hasFinalMatchesNearEnd(lateMatches, lateMatches.size()));
  EXPECT_TRUE(hasFinalMatchesNearEnd(lateMatches, 1'000'000));
}
