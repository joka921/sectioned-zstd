// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <numeric>
#include <set>
#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/Chunking.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// Return the sections of `data` with the given `sizes` as (size, hash) pairs.
std::multiset<std::pair<uint64_t, ContentHash>> sectionsOf(const Bytes& data,
                                                           const Sizes& sizes) {
  std::multiset<std::pair<uint64_t, ContentHash>> result;
  uint64_t begin = 0;
  for (uint64_t size : sizes) {
    result.insert({size, hashOfContent(ConstBytes{data}.subspan(begin, size))});
    begin += size;
  }
  return result;
}

// Return the number of sections of `data` with the given `sizes` that also
// occur in `other`.
size_t numCommonSections(
    const Bytes& data, const Sizes& sizes,
    const std::multiset<std::pair<uint64_t, ContentHash>>& other) {
  size_t result = 0;
  for (const auto& section : sectionsOf(data, sizes)) {
    result += other.count(section) > 0 ? 1 : 0;
  }
  return result;
}

// Return the automatic section sizes of `data` with the `averageSize`, which
// have to be valid.
Sizes automaticSizes(const Bytes& data, uint64_t averageSize,
                     const Sizes& fixedSizes = {}) {
  auto sizes = chooseSectionSizes(data, ChunkingOptions{averageSize},
                                  Span<const uint64_t>{fixedSizes});
  EXPECT_TRUE(hasValue(sizes));
  return std::move(sizes).value();
}

// Return a sorted array of 64-bit integers below 2^32 (as bytes), which never
// repeats with a period of 4 bytes (see `IndependentUnit.h`).
Bytes sortedIntegers(size_t numIntegers) {
  Bytes result;
  uint64_t value = 1'000'000;
  for (size_t i = 0; i < numIntegers; ++i) {
    value += 1 + (i * 7919) % 61;
    for (size_t k = 0; k < 8; ++k) {
      result.push_back(static_cast<char>(value >> (8 * k)));
    }
  }
  return result;
}

}  // namespace

// _____________________________________________________________________________
TEST(Chunking, parameters) {
  EXPECT_TRUE(isError(chunkingParameters(ChunkingOptions{4095}),
                      ErrorCode::InvalidArgument, "at least 4096"));
  auto parameters = chunkingParameters(ChunkingOptions{1 << 20});
  ASSERT_TRUE(hasValue(parameters));
  EXPECT_EQ(parameters->minSize_, 1u << 18);
  EXPECT_EQ(parameters->maxSize_, 1u << 22);
  EXPECT_EQ(parameters->minSize_ + parameters->candidateDistance_, 1u << 20);
  EXPECT_LE(parameters->maxTail_, 256u);
  EXPECT_TRUE(isError(chooseSectionSizes({}, ChunkingOptions{0})));
}

// The sizes add up to the size of the data, each section (except for the last
// one) has between the minimum and the maximum size, the average is roughly
// the requested one, and the result is deterministic.
TEST(Chunking, sizes) {
  EXPECT_TRUE(automaticSizes({}, 4096).empty());
  EXPECT_EQ(automaticSizes(binaryLike(1000, 1), 4096), Sizes{1000});
  auto data = binaryLike(4'000'000, 2);
  for (uint64_t averageSize : {4096u, 16384u, 65536u}) {
    auto parameters = chunkingParameters(ChunkingOptions{averageSize}).value();
    auto sizes = automaticSizes(data, averageSize);
    EXPECT_EQ(std::accumulate(sizes.begin(), sizes.end(), uint64_t{0}),
              data.size());
    for (size_t i = 0; i + 1 < sizes.size(); ++i) {
      EXPECT_GE(sizes[i], parameters.minSize_);
      EXPECT_LE(sizes[i], parameters.maxSize_);
    }
    const double average =
        static_cast<double>(data.size()) / static_cast<double>(sizes.size());
    EXPECT_GT(average, 0.7 * static_cast<double>(averageSize));
    EXPECT_LT(average, 1.5 * static_cast<double>(averageSize));
    EXPECT_EQ(automaticSizes(data, averageSize), sizes);
  }
}

// Binary data with runs of zeros has many positions where a unit can end in
// the start state, so each automatic section is an independent unit of its
// own.
TEST(Chunking, sectionsAreIndependentUnits) {
  auto data = binaryLike(2'000'000, 3);
  auto frame = compressWithAutomaticSections(data, ChunkingOptions{16384}, 1);
  ASSERT_TRUE(hasValue(frame));
  auto sectioned = SectionedFrame::read(frame.value());
  ASSERT_TRUE(hasValue(sectioned));
  EXPECT_GT(sectioned->numSections(), 80u);
  EXPECT_EQ(sectioned->numUnits(), sectioned->numSections());
  EXPECT_EQ(plainDecompress(frame.value()), data);
  // The overhead compared to an ordinary compression is small.
  EXPECT_LT(frame->size(), compress(data, 1).size() * 21 / 20);
}

// After insertions and deletions, all sections except for the ones around the
// changes are the same.
TEST(Chunking, boundariesAreContentDefined) {
  auto data = binaryLike(4'000'000, 4);
  auto edited = data;
  // Insert at the beginning, delete in the middle, and change at the end.
  edited.insert(edited.begin(), 100, 'x');
  edited.erase(edited.begin() + 2'000'000, edited.begin() + 2'000'013);
  edited[3'900'000] ^= 1;
  for (uint64_t averageSize : {4096u, 65536u}) {
    auto sizes = automaticSizes(data, averageSize);
    auto editedSizes = automaticSizes(edited, averageSize);
    auto common =
        numCommonSections(edited, editedSizes, sectionsOf(data, sizes));
    // Each change affects at most a few sections.
    EXPECT_GE(common + 8, editedSizes.size()) << averageSize;
  }
}

// Data without the repetitions that a unit needs to end in the start state
// still has content-defined sections, but their units are merged. This must
// not be slow (every section that is added to a chain of merged sections must
// not compress the whole chain again).
TEST(Chunking, dataWithoutRepetitions) {
  auto data = sortedIntegers(500'000);
  auto sizes = automaticSizes(data, 4096);
  EXPECT_GT(sizes.size(), 500u);
  auto frame = compressSectioned(data, sizes, 1);
  ASSERT_TRUE(hasValue(frame));
  auto sectioned = SectionedFrame::read(frame.value());
  ASSERT_TRUE(hasValue(sectioned));
  EXPECT_EQ(sectioned->numSections(), sizes.size());
  EXPECT_LT(sectioned->numUnits(), sizes.size() / 20);
  EXPECT_EQ(plainDecompress(frame.value()), data);

  // Inserting values in the middle only changes the sections around them.
  auto edited = data;
  edited.insert(edited.begin() + 2'000'000, data.begin() + 1000,
                data.begin() + 1080);
  auto editedSizes = automaticSizes(edited, 4096);
  EXPECT_GE(numCommonSections(edited, editedSizes, sectionsOf(data, sizes)) + 4,
            editedSizes.size());
}

// Random data has no repetitions, but is stored in raw blocks, which always
// end in the start state.
TEST(Chunking, randomData) {
  auto data = randomBytes(1'000'000, 5);
  auto parameters = chunkingParameters(ChunkingOptions{16384}).value();
  auto sizes = automaticSizes(data, 16384);
  // Without repetitions, the sections end at the first candidate after the
  // minimum size.
  for (size_t i = 0; i + 1 < sizes.size(); ++i) {
    EXPECT_GE(sizes[i], parameters.minSize_);
  }
  auto frame = compressSectioned(data, sizes, 1);
  ASSERT_TRUE(hasValue(frame));
  EXPECT_EQ(SectionedFrame::read(frame.value())->numUnits(), sizes.size());
}

// Fixed sections are split further, and their boundaries are kept.
TEST(Chunking, fixedSections) {
  auto data = binaryLike(1'000'000, 6);
  Sizes fixed{100'000, 0, 3, 600'000, 299'997};
  auto sizes = automaticSizes(data, 16384, fixed);
  EXPECT_GT(sizes.size(), fixed.size() + 30);
  // Every fixed boundary is a boundary of the result.
  std::set<uint64_t> boundaries;
  uint64_t end = 0;
  for (uint64_t size : sizes) {
    end += size;
    boundaries.insert(end);
  }
  EXPECT_EQ(end, data.size());
  end = 0;
  for (uint64_t size : fixed) {
    end += size;
    EXPECT_EQ(boundaries.count(end), 1u) << end;
  }
  // The empty fixed section is kept as an empty section.
  EXPECT_NE(std::find(sizes.begin(), sizes.end(), 0u), sizes.end());

  EXPECT_TRUE(
      isError(chooseSectionSizes(data, ChunkingOptions{16384}, Sizes{100, 200}),
              ErrorCode::InvalidArgument, "add up"));
  EXPECT_TRUE(isError(
      chooseSectionSizes(data, ChunkingOptions{16384}, Sizes{2'000'000}),
      ErrorCode::InvalidArgument, "add up"));
  EXPECT_TRUE(
      isError(compressWithAutomaticSections(data, ChunkingOptions{16384}, 1,
                                            nullptr, Sizes{2'000'000}),
              ErrorCode::InvalidArgument, "add up"));
}

// Compressing with automatic sections and a reusable base gives the same
// result as compressing from scratch, and the diff between two versions
// copies almost everything.
TEST(Chunking, diffsOfAutomaticSections) {
  auto data = binaryLike(3'000'000, 7);
  auto edited = data;
  edited.insert(edited.begin() + 1'000'000, 1000, 'y');
  edited.erase(edited.begin() + 2'500'000, edited.begin() + 2'500'500);
  const ChunkingOptions options{16384};
  auto base = compressWithAutomaticSections(data, options, 1).value();
  auto baseFrame = SectionedFrame::read(base).value();
  auto target = compressWithAutomaticSections(edited, options, 1).value();
  auto reused =
      compressWithAutomaticSections(edited, options, 1, &baseFrame).value();
  EXPECT_EQ(reused, target);

  auto diff = computeDiff(base, target);
  ASSERT_TRUE(hasValue(diff));
  auto summary = describeDiff(diff.value()).value();
  EXPECT_LE(summary.numPatches_, 2u);
  EXPECT_GT(summary.copiedBytes_, edited.size() * 95 / 100);
  EXPECT_LT(diff->size(), 25'000u);
  auto applied = applyDiff(base, diff.value());
  ASSERT_TRUE(hasValue(applied));
  EXPECT_EQ(applied.value(), target);
}

// A fixed section that is not split automatically stays a single section (and
// a unit of its own), while the other fixed sections are split. A diff copies
// the unsplit section as a whole when only the other sections change.
TEST(Chunking, fixedSectionsThatAreNotSplit) {
  auto dictionary = binaryLike(1'000'000, 8);
  auto payload = binaryLike(1'000'000, 9);
  auto concatenate = [](const Bytes& a, const Bytes& b) {
    Bytes result = a;
    result.insert(result.end(), b.begin(), b.end());
    return result;
  };
  auto data = concatenate(dictionary, payload);
  const std::vector<FixedSection> fixed{{16, false},
                                        {dictionary.size() - 16, false},
                                        {0, true},
                                        {payload.size(), true}};
  auto sizes = chooseSectionSizes(data, ChunkingOptions{16384},
                                  Span<const FixedSection>{fixed});
  ASSERT_TRUE(hasValue(sizes));
  ASSERT_GT(sizes->size(), 30u);
  EXPECT_EQ(sizes.value()[0], 16u);
  EXPECT_EQ(sizes.value()[1], dictionary.size() - 16);
  EXPECT_EQ(sizes.value()[2], 0u);
  EXPECT_EQ(std::accumulate(sizes->begin(), sizes->end(), uint64_t{0}),
            data.size());

  // The same result via the overload with the `ChunkingParameters`.
  auto parameters = chunkingParameters(ChunkingOptions{16384}).value();
  EXPECT_EQ(
      chooseSectionSizes(data, parameters, Span<const FixedSection>{fixed})
          .value(),
      sizes.value());

  // All fixed sections unsplit: exactly the fixed sizes.
  std::vector<FixedSection> unsplit{{data.size() / 3, false},
                                    {data.size() - data.size() / 3, false}};
  EXPECT_EQ(chooseSectionSizes(data, ChunkingOptions{16384},
                               Span<const FixedSection>{unsplit})
                .value(),
            (Sizes{data.size() / 3, data.size() - data.size() / 3}));

  // Errors: the sizes do not add up, or the options are invalid.
  std::vector<FixedSection> tooShort{{100, false}};
  std::vector<FixedSection> tooLong{{3'000'000, false}};
  EXPECT_TRUE(isError(chooseSectionSizes(data, ChunkingOptions{16384},
                                         Span<const FixedSection>{tooShort}),
                      ErrorCode::InvalidArgument, "add up"));
  EXPECT_TRUE(isError(chooseSectionSizes(data, ChunkingOptions{16384},
                                         Span<const FixedSection>{tooLong}),
                      ErrorCode::InvalidArgument, "add up"));
  EXPECT_TRUE(isError(chooseSectionSizes(data, ChunkingOptions{0},
                                         Span<const FixedSection>{fixed}),
                      ErrorCode::InvalidArgument));
  EXPECT_TRUE(isError(
      compressWithAutomaticSections(data, ChunkingOptions{16384}, 1, nullptr,
                                    Span<const FixedSection>{tooShort}),
      ErrorCode::InvalidArgument, "add up"));

  // Compress, change the payload, and diff. The unsplit section is a unit of
  // its own.
  auto base =
      compressWithAutomaticSections(data, ChunkingOptions{16384}, 1, nullptr,
                                    Span<const FixedSection>{fixed})
          .value();
  auto baseFrame = SectionedFrame::read(base).value();
  EXPECT_EQ(baseFrame.section(1).size_, dictionary.size() - 16);
  size_t dictionaryUnit = baseFrame.unitOfSection(1).value();
  EXPECT_EQ(baseFrame.firstSectionOfUnit(dictionaryUnit), 1u);
  EXPECT_EQ(baseFrame.firstSectionOfUnit(dictionaryUnit + 1), 2u);

  auto editedPayload = payload;
  editedPayload.insert(editedPayload.begin() + 500'000, 100, 'z');
  auto edited = concatenate(dictionary, editedPayload);
  std::vector<FixedSection> editedFixed = fixed;
  editedFixed.back().size_ = editedPayload.size();
  auto target = compressWithAutomaticSections(
                    edited, ChunkingOptions{16384}, 1, &baseFrame,
                    Span<const FixedSection>{editedFixed})
                    .value();
  auto diff = computeDiff(base, target);
  ASSERT_TRUE(hasValue(diff));
  auto summary = describeDiff(diff.value()).value();
  EXPECT_EQ(summary.numPatches_, 1u);
  EXPECT_GT(summary.copiedBytes_, edited.size() * 95 / 100);
  auto applied = applyDiff(base, diff.value());
  ASSERT_TRUE(hasValue(applied));
  EXPECT_EQ(applied.value(), target);
}

// If the last section of a fixed section cannot end in the start state, then
// it is split at the last position where it can, so that the large first part
// is still a unit of its own (instead of being merged with the next section).
TEST(Chunking, lastSectionOfFixedSectionSnapsToPossibleEnd) {
  // Zeros followed by random bytes: the last possible end is close to the end
  // of the zeros.
  auto dictionary = compressibleWithoutFinalMatches(10);
  auto payload = binaryLike(500'000, 11);
  auto data = concat(dictionary, payload);
  for (bool split : {false, true}) {
    const std::vector<FixedSection> fixed{{dictionary.size(), split},
                                          {payload.size(), true}};
    auto sizes = chooseSectionSizes(data, ChunkingOptions{1 << 20},
                                    Span<const FixedSection>{fixed})
                     .value();
    // The fixed boundary is still a boundary.
    uint64_t end = 0;
    size_t numDictionarySections = 0;
    while (end < dictionary.size()) {
      end += sizes.at(numDictionarySections++);
    }
    EXPECT_EQ(end, dictionary.size());
    ASSERT_GE(numDictionarySections, 2u);
    const uint64_t snapped = sizes[numDictionarySections - 1];
    EXPECT_GE(dictionary.size() - snapped, 399'000u);
    EXPECT_LE(dictionary.size() - snapped, 400'000u);

    auto compressed =
        compressWithAutomaticSections(data, ChunkingOptions{1 << 20}, 1,
                                      nullptr, Span<const FixedSection>{fixed})
            .value();
    auto frame = SectionedFrame::read(compressed).value();
    // The section before the snapped rest is a unit that ends in the start
    // state and contains no section of the payload.
    const size_t unit = frame.unitOfSection(numDictionarySections - 2).value();
    EXPECT_TRUE(frame.unit(unit).endsInStartState_);
    EXPECT_LE(frame.firstSectionOfUnit(unit + 1), numDictionarySections);
    EXPECT_EQ(plainDecompress(compressed), data);
  }

  // The last fixed section is never snapped (the last unit of a frame does not
  // need to end in the start state), and neither is a fixed section whose end
  // already allows it.
  const std::vector<FixedSection> lastOnly{{data.size(), false}};
  EXPECT_EQ(chooseSectionSizes(data, ChunkingOptions{1 << 20},
                               Span<const FixedSection>{lastOnly})
                .value(),
            Sizes{data.size()});
  auto zeros = Bytes(100'000, '\0');
  auto zerosFirst = concat(zeros, payload);
  const std::vector<FixedSection> zerosFixed{{zeros.size(), false},
                                             {payload.size(), false}};
  EXPECT_EQ(chooseSectionSizes(zerosFirst, ChunkingOptions{1 << 20},
                               Span<const FixedSection>{zerosFixed})
                .value(),
            (Sizes{zeros.size(), payload.size()}));
}
