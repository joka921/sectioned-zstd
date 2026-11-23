// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// End-to-end tests of the use case that sectioned-zstd was written for: a
// PRODUCER publishes a large compressed file ("blob") that changes a little
// from version to version, and CONSUMERS keep their copy up to date by
// applying small diffs instead of downloading the complete blob again. The
// blob consists of a few natural sections (a small header, a large and rarely
// changing dictionary, and a frequently changing payload), which are arrays of
// 64-bit integers, as is typical for binary data structures.

#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <random>
#include <vector>

#include "TestHelpers.h"
#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"
#include "sectioned_zstd/detail/LittleEndian.h"

using namespace sectioned_zstd;
using namespace testHelpers;

namespace {

// Return the little-endian bytes of the `values`.
Bytes toBytes(const std::vector<uint64_t>& values) {
  Bytes result;
  for (uint64_t value : values) {
    detail::appendLittleEndian<8>(result, value);
  }
  return result;
}

// The content of one version of the blob, as arrays of integers.
struct Version {
  // A small header with a format version.
  std::vector<uint64_t> header_{0x424c4f42, 1};
  // A large sorted array (like the dictionary of a database), which rarely
  // changes.
  std::vector<uint64_t> dictionary_;
  // A large array of references into the dictionary, which changes often.
  std::vector<uint64_t> payload_;
  // Additional sections, which are appended in later versions.
  std::vector<std::vector<uint64_t>> extra_;

  // Return the sections of the blob as bytes.
  std::vector<Bytes> sections() const {
    std::vector<Bytes> result{toBytes(header_), toBytes(dictionary_),
                              toBytes(payload_)};
    for (const auto& extra : extra_) {
      result.push_back(toBytes(extra));
    }
    return result;
  }
};

// Return the first version of the blob.
Version initialVersion() {
  std::mt19937_64 generator{42};
  Version version;
  uint64_t value = 0;
  for (size_t i = 0; i < 200'000; ++i) {
    value += 1 + generator() % 8;
    version.dictionary_.push_back(value);
  }
  for (size_t i = 0; i < 300'000; ++i) {
    version.payload_.push_back(version.dictionary_[generator() % 200'000]);
  }
  return version;
}

// Insert `count` random values at random positions of `values` and erase
// `count` values at random positions (the typical change of an array: a few
// inserts and deletes, and long unchanged runs in between).
void insertAndErase(std::vector<uint64_t>& values, size_t count,
                    unsigned seed) {
  std::mt19937_64 generator{seed};
  for (size_t i = 0; i < count; ++i) {
    values.insert(values.begin() + generator() % values.size(), generator());
    values.erase(values.begin() + generator() % values.size());
  }
}

// The producer: compresses each version of the blob as a sectioned frame (one
// section per section of the blob, or automatic sections within these
// sections), reusing the compressed units of the previous version, and
// computes the diff to the previous version.
class Producer {
 private:
  Bytes current_;
  std::optional<ChunkingOptions> automaticSections_;

 public:
  // The compression level of the blob.
  static constexpr int level = 3;

  Producer() = default;
  explicit Producer(ChunkingOptions automaticSections)
      : automaticSections_{automaticSections} {}

  // Compress the `content` with the `sections` (see above).
  Expected<Bytes> compressBlob(const Bytes& content, const Sizes& sections,
                               const SectionedFrame* previous) const {
    if (automaticSections_.has_value()) {
      return compressWithAutomaticSections(content, automaticSections_.value(),
                                           level, previous, sections);
    }
    return compressSectioned(content, sections, level, previous);
  }

  // Publish the `version` and return the compressed blob and the diff from
  // the previous version (empty for the first version).
  std::pair<Bytes, Bytes> publish(const Version& version) {
    auto sections = version.sections();
    auto content = concat(sections);
    std::optional<SectionedFrame> previous;
    if (!current_.empty()) {
      previous = SectionedFrame::read(current_).value();
    }
    auto compressed = compressBlob(content, sizesOf(sections),
                                   previous ? &previous.value() : nullptr);
    EXPECT_TRUE(hasValue(compressed));
    // Reusing the units of the previous version gives the same result as
    // compressing from scratch.
    EXPECT_EQ(compressed.value(),
              compressBlob(content, sizesOf(sections), nullptr).value());
    Bytes diff;
    if (!current_.empty()) {
      auto computed = computeDiff(current_, compressed.value());
      EXPECT_TRUE(hasValue(computed));
      diff = std::move(computed).value();
    }
    current_ = compressed.value();
    return {std::move(compressed).value(), std::move(diff)};
  }
};

// Check that `blob` is a valid blob of the `version`: a reader that knows
// nothing about sectioned frames (only `ZSTD_decompress`) reads the content,
// and each section can also be read on its own.
void expectValidBlob(const Bytes& blob, const Version& version) {
  auto sections = version.sections();
  EXPECT_EQ(plainDecompress(blob), concat(sections));
  auto frame = SectionedFrame::read(blob);
  ASSERT_TRUE(hasValue(frame));
  if (frame->numSections() != sections.size()) {
    // Automatic sections, whose content is checked above.
    return;
  }
  for (size_t i = 0; i < sections.size(); ++i) {
    auto section = frame->decompressSection(i);
    ASSERT_TRUE(hasValue(section));
    EXPECT_TRUE(rangesEqual(section.value(), sections[i])) << i;
  }
}

}  // namespace

// A sequence of versions with typical changes. The consumer starts with the
// first blob and only applies the diffs; after each diff its blob is exactly
// the producer's blob, and the diffs are small compared to the blobs.
TEST(EndToEnd, weeklyUpdates) {
  Producer producer;
  Version version = initialVersion();
  auto [blob, noDiff] = producer.publish(version);
  EXPECT_TRUE(noDiff.empty());
  expectValidBlob(blob, version);
  Bytes consumerBlob = blob;

  // Each step changes the `version`, publishes it, and checks the number of
  // sections that the diff copies (without decompressing them).
  auto step = [&producer, &version, &consumerBlob](size_t expectedCopies) {
    auto [newBlob, diff] = producer.publish(version);
    auto summary = describeDiff(diff);
    ASSERT_TRUE(hasValue(summary));
    EXPECT_EQ(summary->numCopiedSections_, expectedCopies)
        << summary->toString();
    // The diff is much smaller than the blob.
    EXPECT_LT(diff.size(), newBlob.size() / 20) << summary->toString();
    auto applied = applyDiff(consumerBlob, diff);
    ASSERT_TRUE(hasValue(applied));
    EXPECT_EQ(applied.value(), newBlob);
    consumerBlob = std::move(applied).value();
    expectValidBlob(consumerBlob, version);
  };

  // Week 1: some inserts and deletes in the payload.
  insertAndErase(version.payload_, 20, 1);
  step(2);
  // Week 2: new words in the dictionary (which shifts all later values), and
  // more changes of the payload.
  for (uint64_t word : {17ull, 123'456ull, 777'777ull}) {
    version.dictionary_.insert(
        std::lower_bound(version.dictionary_.begin(), version.dictionary_.end(),
                         word),
        word);
  }
  insertAndErase(version.payload_, 20, 2);
  step(1);
  // Week 3: a new format version in the header only.
  version.header_[1] = 2;
  step(2);
  // Week 4: nothing changes.
  step(3);
  // Week 5: a new section is appended, and the payload shrinks.
  version.extra_.push_back(std::vector<uint64_t>(10'000, 5));
  version.payload_.resize(250'000);
  step(2);
  // Week 6: the new section is removed again.
  version.extra_.clear();
  step(3);
}

// The same use case with automatic sections within the natural sections of the
// blob: a change of the payload or the dictionary only patches the automatic
// sections around the changes, and all other sections are copied.
TEST(EndToEnd, weeklyUpdatesWithAutomaticSections) {
  Producer producer{ChunkingOptions{16384}};
  Version version = initialVersion();
  auto [blob, noDiff] = producer.publish(version);
  expectValidBlob(blob, version);
  const size_t numSections = SectionedFrame::read(blob)->numSections();
  EXPECT_GT(numSections, 150u);
  Bytes consumerBlob = blob;

  // Each step changes the `version`, publishes it, and checks that the diff
  // has at most `maxPatches` patches and copies most of the content.
  auto step = [&producer, &version, &consumerBlob](size_t maxPatches) {
    auto [newBlob, diff] = producer.publish(version);
    auto summary = describeDiff(diff);
    ASSERT_TRUE(hasValue(summary));
    EXPECT_LE(summary->numPatches_, maxPatches) << summary->toString();
    EXPECT_GT(summary->copiedBytes_, summary->targetSize_ * 9 / 10)
        << summary->toString();
    EXPECT_LT(diff.size(), newBlob.size() / 20) << summary->toString();
    auto applied = applyDiff(consumerBlob, diff);
    ASSERT_TRUE(hasValue(applied));
    EXPECT_EQ(applied.value(), newBlob);
    consumerBlob = std::move(applied).value();
    expectValidBlob(consumerBlob, version);
  };

  // Week 1: some inserts and deletes in the payload, each of which changes
  // one or two sections.
  insertAndErase(version.payload_, 5, 1);
  step(10);
  // Week 2: new words in the dictionary (whose sections are merged into a few
  // units, because a sorted array has no repetitions with a period of 4 bytes,
  // see `Chunking.h`).
  for (uint64_t word : {17ull, 777'777ull}) {
    version.dictionary_.insert(
        std::lower_bound(version.dictionary_.begin(), version.dictionary_.end(),
                         word),
        word);
  }
  step(2);
  // Week 3: nothing changes.
  step(0);
  // Week 4: a new section is appended.
  version.extra_.push_back(std::vector<uint64_t>(10'000, 5));
  step(1);
}

// A diff can only be applied to the version that it was computed from; a
// consumer that skipped a version gets an error and keeps its blob.
TEST(EndToEnd, diffsMustBeAppliedInOrder) {
  Producer producer;
  Version version = initialVersion();
  auto [blob0, noDiff] = producer.publish(version);
  insertAndErase(version.dictionary_, 5, 3);
  auto [blob1, diff1] = producer.publish(version);
  insertAndErase(version.dictionary_, 5, 4);
  auto [blob2, diff2] = producer.publish(version);
  // `diff2` belongs to `blob1`, not to `blob0`.
  EXPECT_TRUE(isError(applyDiff(blob0, diff2)));
  EXPECT_EQ(applyDiff(blob0, diff1).value(), blob1);
  EXPECT_EQ(applyDiff(blob1, diff2).value(), blob2);
}

// The blobs are ordinary ZSTD frames, which also a reader that only uses
// `ZSTD_decompress` with the content size of the frame reads, and the
// compression costs little compared to compressing the whole content at once.
TEST(EndToEnd, blobsAreOrdinaryZstdFrames) {
  Version version = initialVersion();
  auto sections = version.sections();
  auto content = concat(sections);
  auto blob = compressSectioned(content, sizesOf(sections), 3).value();
  EXPECT_EQ(plainDecompress(blob), content);
  EXPECT_EQ(ZSTD_getFrameContentSize(blob.data(), blob.size()), content.size());
  auto regular = compress(content, 3);
  EXPECT_LT(blob.size(), regular.size() + regular.size() / 50);
  // `decompressAll` reads both.
  EXPECT_TRUE(rangesEqual(decompressAll(blob).value(), content));
  EXPECT_TRUE(rangesEqual(decompressAll(regular).value(), content));
  EXPECT_TRUE(isError(decompressAll(blob, content.size() - 1),
                      ErrorCode::LimitExceeded));
  EXPECT_TRUE(isError(decompressAll(Bytes(10, 'x'))));
}
