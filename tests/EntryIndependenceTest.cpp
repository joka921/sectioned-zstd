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
#include "sectioned_zstd/Chunking.h"
#include "sectioned_zstd/EntryIndependence.h"
#include "sectioned_zstd/FrameBlocks.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// The unit options for entry-independent units without merging.
const UnitOptions entryIndependent{true, 0};

// Data with all kinds of matches: text, binary data with runs of zeros (which
// ZSTD encodes with repeat offsets), and random bytes.
std::vector<Bytes> mixedParts() {
  return {someData(30'000, 1),   binaryLike(20'000, 2), randomBytes(5'000, 3),
          binaryLike(70'000, 4), someData(1'000, 5),    binaryLike(150'000, 6),
          Bytes(40'000, '\0'),   binaryLike(9'000, 7)};
}

// Compress the concatenation of the `parts` with one section per part.
Bytes compressParts(const std::vector<Bytes>& parts,
                    const SectionedFrame* base = nullptr,
                    UnitOptions options = entryIndependent, int level = 1) {
  auto result =
      compressSectioned(concat(parts), sizesOf(parts), level, base, options);
  EXPECT_TRUE(hasValue(result));
  return std::move(result).value();
}

// Return the sectioned frame that `compressed` holds.
SectionedFrame readFrame(const Bytes& compressed) {
  auto frame = SectionedFrame::read(compressed);
  EXPECT_TRUE(hasValue(frame));
  return std::move(frame).value();
}

}  // namespace

// The units of an entry-independent frame can be put together in any order,
// and every ZSTD decoder still decompresses the result.
TEST(EntryIndependence, unitsArePermutable) {
  for (int level : {1, 3, 9, 19}) {
    auto parts = mixedParts();
    auto compressed = compressParts(parts, nullptr, entryIndependent, level);
    auto frame = readFrame(compressed);
    EXPECT_TRUE(frame.index().entryIndependent_);
    ASSERT_EQ(frame.numUnits(), parts.size());
    EXPECT_EQ(plainDecompress(compressed), concat(parts));

    // Copy the units in reversed order.
    SectionedFrameBuilder builder{level, true};
    std::vector<Bytes> reversed;
    for (size_t u = frame.numUnits(); u-- > 0;) {
      ASSERT_TRUE(hasValue(builder.copyUnit(frame, u)));
      reversed.push_back(parts[u]);
    }
    auto permuted = std::move(builder).finish();
    ASSERT_TRUE(hasValue(permuted));
    EXPECT_EQ(plainDecompress(permuted.value()), concat(reversed));
    // Copying a unit gives the same result as compressing it again.
    EXPECT_EQ(permuted.value(),
              compressParts(reversed, nullptr, entryIndependent, level));
  }
}

// A single unit, compressed directly.
TEST(EntryIndependence, compressEntryIndependentUnit) {
  for (const auto& data :
       {Bytes{}, Bytes(1, 'a'), binaryLike(500'000, 8), randomBytes(1000, 9)}) {
    auto unit = compressEntryIndependentUnit(data, 1);
    ASSERT_TRUE(hasValue(unit));
    EXPECT_TRUE(unit->endsInStartState_);
    auto blocks = blocksOfFrame(compress(Bytes{}));
    ASSERT_TRUE(hasValue(blocks));
    // A frame of the unit alone is valid.
    auto frame = compressParts({data});
    EXPECT_EQ(plainDecompress(frame), data);
  }
  // A unit that already is entry-independent stays the same.
  auto blocks = makeEntryIndependent({});
  ASSERT_TRUE(hasValue(blocks));
  EXPECT_TRUE(blocks->empty());
}

// The units of a reusable base are copied, the new sections are merged into
// units of at most the maximum size, and the frames of version 1 and 2 do not
// share units.
TEST(EntryIndependence, reuseAndMerge) {
  auto parts = mixedParts();
  auto baseCompressed = compressParts(parts);
  auto base = readFrame(baseCompressed);

  // Change sections 1, 2, 3, 4 (neighbors) and 6.
  auto changed = parts;
  for (size_t i : {1, 2, 3, 4, 6}) {
    changed[i][0] ^= 1;
  }
  // Return the number of sections of each unit.
  auto numSectionsOfUnits = [](const SectionedFrame& frame) {
    std::vector<uint64_t> result;
    for (size_t u = 0; u < frame.numUnits(); ++u) {
      result.push_back(frame.unit(u).numSections_);
    }
    return result;
  };
  // Sections 1, 2, 3, and 4 (96'000 bytes) are merged, and section 6 is a
  // unit of its own.
  auto merged = readFrame(compressParts(changed, &base, {true, 100'000}));
  EXPECT_EQ(numSectionsOfUnits(merged), (std::vector<uint64_t>{1, 4, 1, 1, 1}));
  // With a maximum size of 90'000 bytes, sections 1 and 2 (25'000 bytes) are
  // merged, and sections 3 and 4 (71'000 bytes).
  merged = readFrame(compressParts(changed, &base, {true, 90'000}));
  EXPECT_EQ(numSectionsOfUnits(merged),
            (std::vector<uint64_t>{1, 2, 2, 1, 1, 1}));
  // If one section of a merged unit changes again, the sections that did not
  // change become units of their own again, and only the new section is
  // compressed alone (it has no new neighbors).
  // (The frame only holds a view of the compressed bytes.)
  auto mergedBytes = compressParts(changed, &base, {true, 90'000});
  auto mergedFrame = readFrame(mergedBytes);
  auto changedAgain = changed;
  changedAgain[3][0] ^= 2;
  auto resplit =
      readFrame(compressParts(changedAgain, &mergedFrame, {true, 90'000}));
  EXPECT_EQ(numSectionsOfUnits(resplit),
            (std::vector<uint64_t>{1, 2, 1, 1, 1, 1, 1}));
  // A section that is larger than the maximum size is a unit of its own.
  auto large = readFrame(compressParts(changed, &base, {true, 10'000}));
  EXPECT_EQ(large.numUnits(), parts.size());

  // Without merging, each section is a unit.
  auto notMerged = readFrame(compressParts(changed, &base, {true, 0}));
  EXPECT_EQ(notMerged.numUnits(), parts.size());
  // Without a base, there is nothing to merge.
  EXPECT_EQ(
      readFrame(compressParts(changed, nullptr, {true, 100'000})).numUnits(),
      parts.size());

  // A base of the other version is not reused, but the result is the same.
  auto version1 = compressParts(parts, nullptr, UnitOptions{});
  auto version1Frame = readFrame(version1);
  EXPECT_FALSE(version1Frame.index().entryIndependent_);
  EXPECT_EQ(compressParts(changed, &version1Frame, {true, 0}),
            compressParts(changed, nullptr, {true, 0}));
  EXPECT_EQ(compressParts(changed, &base, UnitOptions{}),
            compressParts(changed, nullptr, UnitOptions{}));

  // The builder decompresses units of the other version.
  SectionedFrameBuilder builder{1, false};
  for (size_t u = 0; u < base.numUnits(); ++u) {
    ASSERT_TRUE(hasValue(builder.copyUnit(base, u)));
  }
  auto copied = std::move(builder).finish();
  ASSERT_TRUE(hasValue(copied));
  EXPECT_EQ(plainDecompress(copied.value()), concat(parts));
  EXPECT_FALSE(readFrame(copied.value()).index().entryIndependent_);
}

// A diff to an entry-independent target copies complete units and reproduces
// the units of the target exactly, also across several versions.
TEST(EntryIndependence, diffs) {
  auto parts = mixedParts();
  const UnitOptions merging{true, 100'000};
  Bytes previous = compressParts(parts);
  for (unsigned week = 0; week < 6; ++week) {
    auto changed = parts;
    changed[week % parts.size()][week] ^= 1;
    changed[(week + 1) % parts.size()][week] ^= 2;
    if (week % 2 == 1) {
      changed.insert(changed.begin() + 3, binaryLike(5'000, 100 + week));
    }
    auto previousFrame = readFrame(previous);
    auto target = compressParts(changed, &previousFrame, merging);
    auto diff = computeDiff(previous, target);
    ASSERT_TRUE(hasValue(diff));
    auto summary = describeDiff(diff.value());
    ASSERT_TRUE(hasValue(summary));
    EXPECT_GT(summary->numCopiedSections_, 0u);
    auto applied = applyDiff(previous, diff.value());
    ASSERT_TRUE(hasValue(applied));
    EXPECT_EQ(applied.value(), target);
    auto cost = costOfApplyingDiff(previous, diff.value());
    ASSERT_TRUE(hasValue(cost));
    EXPECT_EQ(cost->copiedTargetBytes_ + cost->compressedTargetBytes_,
              concat(changed).size());
    EXPECT_LT(cost->compressedTargetBytes_, concat(changed).size() / 2);
    previous = std::move(target);
    parts = std::move(changed);
  }
  EXPECT_EQ(plainDecompress(previous), concat(parts));

  // A diff between the versions 1 and 2, in both directions.
  auto version1 = compressParts(parts, nullptr, UnitOptions{});
  for (const auto& [from, to] :
       {std::pair{&version1, &previous}, std::pair{&previous, &version1}}) {
    auto diff = computeDiff(*from, *to);
    ASSERT_TRUE(hasValue(diff));
    auto applied = applyDiff(*from, diff.value());
    ASSERT_TRUE(hasValue(applied));
    EXPECT_EQ(applied.value(), *to);
  }
  // From an ordinary frame.
  auto ordinary = compress(concat(parts));
  auto diff = computeDiff(ordinary, previous);
  ASSERT_TRUE(hasValue(diff));
  auto applied = applyDiff(ordinary, diff.value());
  ASSERT_TRUE(hasValue(applied));
  EXPECT_EQ(applied.value(), previous);
}

// Automatic sections for entry-independent units end anywhere.
TEST(EntryIndependence, automaticSections) {
  auto data = concat(mixedParts());
  ChunkingOptions options;
  options.averageSectionSize_ = 16 * 1024;
  options.entryIndependentUnits_ = true;
  auto compressed = compressWithAutomaticSections(data, options, 1);
  ASSERT_TRUE(hasValue(compressed));
  EXPECT_EQ(plainDecompress(compressed.value()), data);
  auto frame = readFrame(compressed.value());
  EXPECT_TRUE(frame.index().entryIndependent_);
  EXPECT_GT(frame.numSections(), data.size() / (64 * 1024));
  EXPECT_EQ(frame.numUnits(), frame.numSections());

  // An insertion only changes the sections around it.
  auto changed = data;
  auto insertion = someData(100, 77);
  changed.insert(changed.begin() + 200'000, insertion.begin(), insertion.end());
  auto target = compressWithAutomaticSections(changed, options, 1, &frame);
  ASSERT_TRUE(hasValue(target));
  auto diff = computeDiff(compressed.value(), target.value());
  ASSERT_TRUE(hasValue(diff));
  auto cost = costOfApplyingDiff(compressed.value(), diff.value());
  ASSERT_TRUE(hasValue(cost));
  EXPECT_LT(cost->compressedTargetBytes_, 6 * options.averageSectionSize_);
  auto applied = applyDiff(compressed.value(), diff.value());
  ASSERT_TRUE(hasValue(applied));
  EXPECT_EQ(applied.value(), target.value());
}
