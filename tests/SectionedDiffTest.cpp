// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"
#include "sectioned_zstd/detail/LittleEndian.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// The offsets of some fields of a diff (see the format in `docs/format.md`).
constexpr size_t headerSize = 8 + 2 + 4 + 8;
constexpr size_t entrySize = 8 + 32 + 1 + 8 + 8;
constexpr size_t kindOffset = 8 + 32;
constexpr size_t baseSectionOffset = kindOffset + 1;

// Compress the concatenation of the `parts` as a sectioned frame with one
// section per part (at level 1).
Bytes sectionedFrame(const std::vector<Bytes>& parts) {
  auto result = compressSectioned(concat(parts), sizesOf(parts), 1);
  EXPECT_TRUE(hasValue(result));
  return std::move(result).value();
}

// Return a copy of `bytes` in which the `NumBytes`-byte little-endian integer
// at `offset` is replaced by `value`.
template <size_t NumBytes>
Bytes withValueAt(Bytes bytes, size_t offset, uint64_t value) {
  Bytes encoded;
  detail::appendLittleEndian<NumBytes>(encoded, value);
  std::copy(encoded.begin(), encoded.end(), bytes.begin() + offset);
  return bytes;
}

// Return the diff from `base` to `target`, which has to succeed.
Bytes diffOrFail(const Bytes& base, const Bytes& target) {
  auto diff = computeDiff(base, target);
  EXPECT_TRUE(hasValue(diff));
  return std::move(diff).value();
}

// A base and a target frame in which the first and the third section are
// unchanged, the second section is changed, and a fourth section is new.
struct BaseAndTarget {
  std::vector<Bytes> baseParts_{binaryLike(200'000, 1), binaryLike(50'000, 2),
                                binaryLike(100'000, 3)};
  std::vector<Bytes> targetParts_{baseParts_[0], binaryLike(50'000, 2),
                                  baseParts_[2], binaryLike(30'000, 4)};
  Bytes base_ = sectionedFrame(baseParts_);
  Bytes target_;
  BaseAndTarget() {
    targetParts_[1][1000] ^= 1;
    target_ = sectionedFrame(targetParts_);
  }
};

}  // namespace

// The unchanged sections are copied, the others are patched, and applying the
// diff gives exactly the target.
TEST(SectionedDiff, copiesAndPatches) {
  BaseAndTarget frames;
  auto diff = diffOrFail(frames.base_, frames.target_);
  EXPECT_TRUE(isSectionedDiff(diff));
  EXPECT_FALSE(isSectionedDiff(frames.base_));
  // The patch of the second section is tiny, the new section is compressed
  // without a reference.
  EXPECT_LT(diff.size(), headerSize + 4 * entrySize + 15'000);
  auto summary = describeDiff(diff);
  ASSERT_TRUE(hasValue(summary));
  EXPECT_EQ(summary->numSections_, 4u);
  EXPECT_EQ(summary->numCopiedSections_, 2u);
  EXPECT_EQ(summary->copiedBytes_, 300'000u);
  EXPECT_EQ(summary->targetSize_, 380'000u);
  EXPECT_EQ(summary->diffSize_, diff.size());
  EXPECT_NE(summary->toString().find("2 of which (300000 bytes) are copied"),
            std::string::npos);

  auto result = applyDiff(frames.base_, diff);
  ASSERT_TRUE(hasValue(result));
  EXPECT_EQ(result.value(), frames.target_);

  // The diff between identical frames only consists of copies.
  auto identity = diffOrFail(frames.base_, frames.base_);
  EXPECT_EQ(identity.size(), headerSize + 3 * entrySize);
  EXPECT_EQ(applyDiff(frames.base_, identity).value(), frames.base_);
  // A diff to an empty frame, and from an empty frame.
  auto empty = sectionedFrame({});
  EXPECT_EQ(applyDiff(frames.base_, diffOrFail(frames.base_, empty)).value(),
            empty);
  EXPECT_EQ(applyDiff(empty, diffOrFail(empty, frames.target_)).value(),
            frames.target_);
}

// A copied section that is not a complete unit of the base (here: the base
// sections are copied in a different order, and a section of a merged unit is
// copied alone) is decompressed and compressed again, which also gives
// exactly the target.
TEST(SectionedDiff, copiesThatAreNotCompleteUnits) {
  BaseAndTarget frames;
  std::vector<Bytes> reordered{frames.baseParts_[2], frames.baseParts_[0],
                               frames.baseParts_[1]};
  auto target = sectionedFrame(reordered);
  auto diff = diffOrFail(frames.base_, target);
  EXPECT_EQ(diff.size(), headerSize + 3 * entrySize);
  EXPECT_EQ(applyDiff(frames.base_, diff).value(), target);

  // The first two sections of `merged` form a single unit.
  std::vector<Bytes> mergedParts{compressibleWithoutFinalMatches(5),
                                 binaryLike(50'000, 6)};
  auto merged = sectionedFrame(mergedParts);
  ASSERT_EQ(SectionedFrame::read(merged)->numUnits(), 1u);
  auto onlySecond = sectionedFrame({mergedParts[1]});
  auto diffToSecond = diffOrFail(merged, onlySecond);
  EXPECT_EQ(describeDiff(diffToSecond)->numCopiedSections_, 1u);
  EXPECT_EQ(applyDiff(merged, diffToSecond).value(), onlySecond);
}

// The diff only applies to its base, and every corruption of the diff is
// detected.
TEST(SectionedDiff, errors) {
  BaseAndTarget frames;
  auto diff = diffOrFail(frames.base_, frames.target_);

  // A wrong base: another sectioned frame, or a frame that is not sectioned.
  auto otherBase = sectionedFrame({binaryLike(1000, 7), binaryLike(1000, 8)});
  EXPECT_TRUE(isError(applyDiff(otherBase, diff), ErrorCode::WrongBase,
                      "does not belong"));
  auto plain = compress(concat(frames.baseParts_));
  EXPECT_TRUE(isError(applyDiff(plain, diff), ErrorCode::WrongBase, "not one"));
  EXPECT_TRUE(isError(computeDiff(plain, frames.target_),
                      ErrorCode::InvalidArgument, "base is not"));
  EXPECT_TRUE(isError(computeDiff(frames.base_, plain),
                      ErrorCode::InvalidArgument, "target is not"));

  // A garbage, truncated, or extended diff.
  EXPECT_TRUE(isError(applyDiff(frames.base_, Bytes(5, 'x')),
                      ErrorCode::InvalidFormat, "not a sectioned diff"));
  EXPECT_TRUE(isError(applyDiff(frames.base_, Bytes(100, 'x')),
                      ErrorCode::InvalidFormat, "not a sectioned diff"));
  EXPECT_TRUE(
      isError(applyDiff(frames.base_, ConstBytes{diff}.first(headerSize - 1)),
              ErrorCode::InvalidFormat, "truncated"));
  auto truncated = diff;
  truncated.pop_back();
  EXPECT_TRUE(isError(applyDiff(frames.base_, truncated),
                      ErrorCode::InvalidFormat, "truncated"));
  auto extended = diff;
  extended.push_back('x');
  EXPECT_TRUE(isError(applyDiff(frames.base_, extended),
                      ErrorCode::InvalidFormat, "trailing bytes"));
  auto tooManySections =
      withValueAt<8>(diff, headerSize - 8, uint64_t{1} << 40);
  EXPECT_TRUE(isError(applyDiff(frames.base_, tooManySections),
                      ErrorCode::InvalidFormat, "truncated"));

  // A corrupted entry: an invalid kind, a missing base section, a copy whose
  // hash does not match the base, and a corrupted payload.
  const size_t secondEntry = headerSize + entrySize;
  EXPECT_TRUE(
      isError(applyDiff(frames.base_,
                        withValueAt<1>(diff, secondEntry + kindOffset, 7)),
              ErrorCode::InvalidFormat, "invalid kind"));
  EXPECT_TRUE(isError(
      applyDiff(frames.base_,
                withValueAt<8>(diff, headerSize + baseSectionOffset, 17)),
      ErrorCode::WrongBase, "is missing"));
  EXPECT_TRUE(isError(
      applyDiff(frames.base_,
                withValueAt<8>(diff, headerSize + baseSectionOffset, 2)),
      ErrorCode::WrongBase, "different hash"));
  auto corruptedPayload = diff;
  corruptedPayload[headerSize + 4 * entrySize + 20] ^= 1;
  EXPECT_TRUE(isError(applyDiff(frames.base_, corruptedPayload),
                      ErrorCode::InvalidFormat, "cannot be decompressed"));

  // A target that is too large.
  EXPECT_TRUE(isError(applyDiff(frames.base_, diff, 1000),
                      ErrorCode::LimitExceeded, "maximum target size"));
  EXPECT_TRUE(isError(describeDiff(truncated), "truncated"));
}

// A corrupted base whose index is still valid is detected when one of its
// sections has to be decompressed.
TEST(SectionedDiff, corruptedBase) {
  BaseAndTarget frames;
  auto diff = diffOrFail(frames.base_, frames.target_);
  // Corrupt the compressed blocks of the second unit (the reference of the
  // patch of the second section).
  auto base = SectionedFrame::read(frames.base_).value();
  auto corrupted = frames.base_;
  const size_t offset =
      static_cast<size_t>(base.unitBlocks(1).data() - frames.base_.data()) +
      base.unitBlocks(1).size() / 2;
  for (size_t i = 0; i < 16; ++i) {
    corrupted[offset + i] = static_cast<char>(~corrupted[offset + i]);
  }
  ASSERT_TRUE(hasValue(SectionedFrame::read(corrupted)));
  EXPECT_TRUE(isError(applyDiff(corrupted, diff)));
}
