// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/ContentHash.h"
#include "sectioned_zstd/FrameHeader.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"
#include "sectioned_zstd/SkippableFrame.h"
#include "sectioned_zstd/detail/LittleEndian.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// The sizes of the parts of a diff (see the format in `docs/format.md`).
constexpr size_t headerSize = 8 + 2 + 4 + 32 + 8;
constexpr size_t copyEntrySize = 1 + 3 * 8;
constexpr size_t patchEntrySize = 1 + 4 * 8;
constexpr size_t patchSectionSize = 8 + 32;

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
  EXPECT_LT(diff.size(), headerSize + 2 * copyEntrySize +
                             2 * (patchEntrySize + patchSectionSize) + 15'000);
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
  EXPECT_EQ(identity.size(), headerSize + copyEntrySize);
  EXPECT_EQ(applyDiff(frames.base_, identity).value(), frames.base_);
  // A diff to an empty frame, and from an empty frame.
  auto empty = sectionedFrame({});
  EXPECT_EQ(applyDiff(frames.base_, diffOrFail(frames.base_, empty)).value(),
            empty);
  EXPECT_EQ(applyDiff(empty, diffOrFail(empty, frames.target_)).value(),
            frames.target_);
}

// Consecutive changed sections form a single patch, whose reference is the
// sections of the base between the copies before and after them.
TEST(SectionedDiff, patchesOfRunsUseTheGapAsReference) {
  std::vector<Bytes> baseParts;
  for (unsigned i = 0; i < 5; ++i) {
    baseParts.push_back(binaryLike(40'000, 10 + i));
  }
  // Sections 1 and 3 of the base are changed, section 2 is moved into the
  // middle of section 1, a new section is inserted, and section 4 is
  // unchanged.
  auto changed1 = baseParts[1];
  changed1[100] ^= 1;
  changed1.insert(changed1.begin() + 20'000, baseParts[2].begin(),
                  baseParts[2].end());
  auto changed3 = baseParts[3];
  changed3.erase(changed3.begin() + 500, changed3.begin() + 600);
  std::vector<Bytes> targetParts{baseParts[0], changed1, binaryLike(1000, 99),
                                 changed3, baseParts[4]};
  auto base = sectionedFrame(baseParts);
  auto target = sectionedFrame(targetParts);
  auto diff = diffOrFail(base, target);
  auto summary = describeDiff(diff);
  ASSERT_TRUE(hasValue(summary));
  EXPECT_EQ(summary->numCopiedSections_, 2u);
  EXPECT_EQ(summary->numPatches_, 1u);
  // The patch refers to the sections 1 to 3 of the base, so its size is
  // dominated by the new section (incompressible, about 400 bytes as text).
  EXPECT_LT(summary->patchBytes_, 2'000u);
  EXPECT_EQ(applyDiff(base, diff).value(), target);

  // With a maximum patch size, the run is split into one patch per section.
  // The run and the gap have the same number of sections, so each patch
  // refers to the corresponding section of the gap, which does not contain
  // the moved section 2, so the patches are larger.
  DiffOptions options;
  options.maxPatchSize_ = 1;
  auto split = computeDiff(base, target, options);
  ASSERT_TRUE(hasValue(split));
  EXPECT_EQ(describeDiff(split.value())->numPatches_, 3u);
  EXPECT_GT(describeDiff(split.value())->patchBytes_, summary->patchBytes_);
  EXPECT_EQ(applyDiff(base, split.value()).value(), target);

  // If everything is changed and a section is added (so the run has more
  // sections than the gap), the reference of a patch is the whole base, or
  // with a maximum reference size, the part at the same relative position.
  std::vector<Bytes> allChanged;
  for (auto part : baseParts) {
    part[0] ^= 1;
    allChanged.push_back(part);
  }
  allChanged.push_back(binaryLike(1000, 98));
  auto allChangedFrame = sectionedFrame(allChanged);
  for (uint64_t maxReferenceSize : {uint64_t{1} << 30, uint64_t{50'000}}) {
    options.maxReferenceSize_ = maxReferenceSize;
    auto everything = computeDiff(base, allChangedFrame, options);
    ASSERT_TRUE(hasValue(everything));
    EXPECT_EQ(describeDiff(everything.value())->numPatches_, 6u);
    EXPECT_LT(describeDiff(everything.value())->patchBytes_, 3'000u);
    EXPECT_EQ(applyDiff(base, everything.value()).value(), allChangedFrame);
  }
  // The same with one section less than the base.
  allChanged.resize(4);
  auto fewerSections = sectionedFrame(allChanged);
  options.maxReferenceSize_ = 50'000;
  auto fewer = computeDiff(base, fewerSections, options);
  ASSERT_TRUE(hasValue(fewer));
  EXPECT_EQ(applyDiff(base, fewer.value()).value(), fewerSections);

  // Sections that are reordered and changed are patched relative to the
  // sections of the base at the same positions.
  std::vector<Bytes> reordered{baseParts[4], changed1, baseParts[0]};
  auto reorderedFrame = sectionedFrame(reordered);
  auto reorderedDiff = diffOrFail(base, reorderedFrame);
  EXPECT_EQ(describeDiff(reorderedDiff)->numPatches_, 1u);
  EXPECT_EQ(applyDiff(base, reorderedDiff).value(), reorderedFrame);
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
  EXPECT_EQ(diff.size(), headerSize + 2 * copyEntrySize);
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
  // The entries of the diff: a copy of base section 0, a patch of the second
  // section, a copy of base section 2, and a patch of the new fourth section.
  const size_t copy0 = headerSize;
  const size_t patch1 = copy0 + copyEntrySize;
  const size_t copy2 = patch1 + patchEntrySize + patchSectionSize;
  const size_t patch3 = copy2 + copyEntrySize;
  const size_t payloads = patch3 + patchEntrySize + patchSectionSize;

  // A wrong base: another sectioned frame, an ordinary frame with the same
  // content (which is a single section, see `ordinaryBase` below), or no ZSTD
  // frame at all.
  auto otherBase = sectionedFrame({binaryLike(1000, 7), binaryLike(1000, 8)});
  EXPECT_TRUE(isError(applyDiff(otherBase, diff), ErrorCode::WrongBase,
                      "fingerprint of the base"));
  auto plain = compress(concat(frames.baseParts_));
  EXPECT_TRUE(isError(applyDiff(plain, diff), ErrorCode::WrongBase,
                      "fingerprint of the base"));
  const Bytes garbage(100, 'x');
  EXPECT_TRUE(
      isError(applyDiff(garbage, diff), ErrorCode::WrongBase, "neither"));
  EXPECT_TRUE(isError(computeDiff(garbage, frames.target_),
                      ErrorCode::InvalidArgument, "base is neither"));
  EXPECT_TRUE(isError(computeDiff(frames.base_, plain),
                      ErrorCode::InvalidArgument, "target is not"));
  auto wrongFingerprint = diff;
  wrongFingerprint[8 + 2 + 4 + 5] ^= 1;
  EXPECT_TRUE(isError(applyDiff(frames.base_, wrongFingerprint),
                      ErrorCode::WrongBase, "fingerprint of the base"));

  // A garbage, truncated, or extended diff.
  EXPECT_TRUE(isError(applyDiff(frames.base_, Bytes(5, 'x')),
                      ErrorCode::InvalidFormat, "not a sectioned diff"));
  EXPECT_TRUE(isError(applyDiff(frames.base_, Bytes(100, 'x')),
                      ErrorCode::InvalidFormat, "not a sectioned diff"));
  for (size_t size : {headerSize - 1, patch1 + 5, patch1 + patchEntrySize + 3,
                      payloads, diff.size() - 1}) {
    EXPECT_TRUE(isError(applyDiff(frames.base_, ConstBytes{diff}.first(size)),
                        ErrorCode::InvalidFormat, "truncated"))
        << size;
  }
  auto extended = diff;
  extended.push_back('x');
  EXPECT_TRUE(isError(applyDiff(frames.base_, extended),
                      ErrorCode::InvalidFormat, "trailing bytes"));
  EXPECT_TRUE(isError(
      applyDiff(frames.base_,
                withValueAt<8>(diff, headerSize - 8, uint64_t{1} << 40)),
      ErrorCode::InvalidFormat, "truncated"));
  EXPECT_TRUE(
      isError(applyDiff(frames.base_,
                        withValueAt<8>(diff, patch1 + 17, uint64_t{1} << 40)),
              ErrorCode::InvalidFormat, "truncated"));

  // Corrupted entries: an invalid kind, empty copies and patches, copies and
  // references of sections that the base does not have, and a wrong size of
  // a copy.
  EXPECT_TRUE(isError(applyDiff(frames.base_, withValueAt<1>(diff, patch1, 7)),
                      ErrorCode::InvalidFormat, "invalid kind"));
  EXPECT_TRUE(
      isError(applyDiff(frames.base_, withValueAt<8>(diff, copy0 + 9, 0)),
              ErrorCode::InvalidFormat, "copy without sections"));
  EXPECT_TRUE(
      isError(applyDiff(frames.base_, withValueAt<8>(diff, patch1 + 17, 0)),
              ErrorCode::InvalidFormat, "patch without sections"));
  for (auto [offset, value] :
       std::vector<std::pair<size_t, uint64_t>>{{copy0 + 1, 17},
                                                {copy0 + 9, 4},
                                                {copy0 + 17, 199'999},
                                                {patch1 + 1, 4},
                                                {patch1 + 9, 3},
                                                {copy2 + 1, 3}}) {
    EXPECT_TRUE(isError(
        applyDiff(frames.base_, withValueAt<8>(diff, offset, value)),
        ErrorCode::InvalidFormat, "sections that the base does not have"))
        << offset;
  }

  // A corrupted payload, or a wrong hash of a patched section.
  auto corruptedPayload = diff;
  corruptedPayload[payloads + 20] ^= 1;
  EXPECT_TRUE(isError(applyDiff(frames.base_, corruptedPayload),
                      ErrorCode::InvalidFormat, "cannot be decompressed"));
  auto wrongHash = diff;
  wrongHash[patch1 + patchEntrySize + 8 + 3] ^= 1;
  EXPECT_TRUE(isError(applyDiff(frames.base_, wrongHash),
                      ErrorCode::InvalidFormat, "wrong hash"));

  // A target that is too large.
  EXPECT_TRUE(isError(applyDiff(frames.base_, diff, 1000),
                      ErrorCode::LimitExceeded, "maximum target size"));
  EXPECT_TRUE(isError(applyDiff(frames.base_, diff, 379'999),
                      ErrorCode::LimitExceeded, "maximum target size"));
  EXPECT_TRUE(hasValue(applyDiff(frames.base_, diff, 380'000)));
  EXPECT_TRUE(
      isError(describeDiff(ConstBytes{diff}.first(payloads)), "truncated"));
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

// An ordinary ZSTD frame (with or without a checksum, and with trailing
// skippable frames) can be the base of a diff, as a single section. The diff
// then patches all sections of the target relative to it.
TEST(SectionedDiff, ordinaryBase) {
  BaseAndTarget frames;
  const auto content = concat(frames.baseParts_);
  for (const auto& ordinary :
       {compress(content), compressWithChecksum(content)}) {
    auto view = SectionedFrame::fromOrdinaryFrame(ordinary);
    ASSERT_TRUE(hasValue(view));
    EXPECT_EQ(view->numSections(), 1u);
    EXPECT_EQ(view->numUnits(), 1u);
    EXPECT_EQ(view->section(0).size_, content.size());
    EXPECT_EQ(view->section(0).hash_, hashOfContent(content));
    EXPECT_FALSE(view->unit(0).endsInStartState_);
    auto decompressed = view->decompressSection(0);
    ASSERT_TRUE(hasValue(decompressed));
    EXPECT_TRUE(std::equal(decompressed->begin(), decompressed->end(),
                           content.begin(), content.end()));

    auto diff = diffOrFail(ordinary, frames.target_);
    auto summary = describeDiff(diff).value();
    EXPECT_EQ(summary.numCopiedSections_, 0u);
    // The changed and the unchanged sections are patched relative to the whole
    // base, which costs little more than the diff from the sectioned base.
    EXPECT_LT(diff.size(),
              diffOrFail(frames.base_, frames.target_).size() + 500);
    auto applied = applyDiff(ordinary, diff);
    ASSERT_TRUE(hasValue(applied));
    EXPECT_EQ(applied.value(), frames.target_);
    // The diff does not apply to the sectioned frame with the same content.
    EXPECT_TRUE(isError(applyDiff(frames.base_, diff), ErrorCode::WrongBase,
                        "fingerprint of the base"));
  }

  // A trailing skippable frame (that is not an index) is ignored.
  auto withSkippable = compress(content);
  ASSERT_TRUE(hasValue(appendTrailingSkippableFrame(
      withSkippable, SkippableMagicVariant::make<3>(), Bytes(10, 'a'))));
  auto view = SectionedFrame::readSectionedOrOrdinary(withSkippable);
  ASSERT_TRUE(hasValue(view));
  EXPECT_EQ(view->section(0).hash_, hashOfContent(content));

  // `readSectionedOrOrdinary` reads a sectioned frame with its index, and
  // reports a corrupted index instead of falling back to an ordinary frame.
  auto sectioned = SectionedFrame::readSectionedOrOrdinary(frames.base_);
  ASSERT_TRUE(hasValue(sectioned));
  EXPECT_EQ(sectioned->numSections(), 3u);
  auto corruptedIndex = frames.base_;
  const std::string indexMagic = "SZSTDIDX";
  auto magic = std::search(corruptedIndex.begin(), corruptedIndex.end(),
                           indexMagic.begin(), indexMagic.end());
  ASSERT_NE(magic, corruptedIndex.end());
  *magic ^= 1;
  EXPECT_TRUE(isError(SectionedFrame::readSectionedOrOrdinary(corruptedIndex),
                      ErrorCode::InvalidFormat, "magic"));

  // Errors: no ZSTD frame, a truncated frame, a corrupted frame, or a content
  // size above the limit.
  EXPECT_TRUE(isError(SectionedFrame::fromOrdinaryFrame(Bytes(100, 'x'))));
  auto ordinary = compress(content);
  EXPECT_TRUE(isError(SectionedFrame::fromOrdinaryFrame(
      ConstBytes{ordinary}.first(ordinary.size() - 10))));
  // The first block gets the reserved block type 3.
  auto corruptedFrame = ordinary;
  corruptedFrame[parseFrameHeader(ordinary).value().headerSize_] |= 0x06;
  EXPECT_TRUE(isError(SectionedFrame::fromOrdinaryFrame(corruptedFrame)));
  EXPECT_TRUE(isError(SectionedFrame::fromOrdinaryFrame(ordinary, 1000),
                      ErrorCode::LimitExceeded));
}

// The cost of applying a diff: the unchanged sections are copied, the changed
// ones are compressed, and only the references in the base are decompressed.
TEST(SectionedDiff, costOfApplyingDiff) {
  BaseAndTarget frames;
  auto diff = diffOrFail(frames.base_, frames.target_);
  auto cost = costOfApplyingDiff(frames.base_, diff);
  ASSERT_TRUE(hasValue(cost));
  const auto& base = frames.baseParts_;
  const auto& target = frames.targetParts_;
  EXPECT_EQ(cost->baseSize_, concat(base).size());
  EXPECT_EQ(cost->targetSize_, concat(target).size());
  // Sections 0 and 2 are copied, 1 and 3 are compressed.
  EXPECT_EQ(cost->copiedTargetBytes_, target[0].size() + target[2].size());
  EXPECT_EQ(cost->compressedTargetBytes_, target[1].size() + target[3].size());
  // The patch of section 1 refers to the base section 1 (the gap between the
  // copies), the new section 3 has no reference.
  EXPECT_EQ(cost->decompressedBaseBytes_, base[1].size());
  EXPECT_NE(cost->toString().find("decompresses 50000 of"), std::string::npos)
      << cost->toString();

  // From an ordinary base, the whole base is decompressed, nothing is copied.
  auto ordinary = compress(concat(base));
  auto ordinaryCost =
      costOfApplyingDiff(ordinary, diffOrFail(ordinary, frames.target_));
  ASSERT_TRUE(hasValue(ordinaryCost));
  EXPECT_EQ(ordinaryCost->decompressedBaseBytes_, concat(base).size());
  EXPECT_EQ(ordinaryCost->copiedTargetBytes_, 0u);
  EXPECT_EQ(ordinaryCost->compressedTargetBytes_, concat(target).size());

  // The errors of `applyDiff`.
  EXPECT_TRUE(isError(costOfApplyingDiff(frames.target_, diff),
                      ErrorCode::WrongBase, "fingerprint"));
  EXPECT_TRUE(isError(costOfApplyingDiff(Bytes(100, 'x'), diff),
                      ErrorCode::WrongBase, "neither"));
  EXPECT_TRUE(isError(costOfApplyingDiff(frames.base_, Bytes(5, 'x')),
                      ErrorCode::InvalidFormat));
}
