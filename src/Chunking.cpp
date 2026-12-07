// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/Chunking.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <string>

namespace sectioned_zstd {

namespace {

constexpr uint64_t none = std::numeric_limits<uint64_t>::max();

// The table of the gear hash: 256 pseudo-random 64-bit numbers (from
// SplitMix64 with a fixed seed). NOTE: Changing the table or the algorithm
// changes the boundaries of the automatic sections. This does not affect the
// correctness, but a diff between two frames whose sections were chosen
// differently copies (almost) nothing.
constexpr std::array<uint64_t, 256> makeGearTable() {
  std::array<uint64_t, 256> table{};
  uint64_t state = 0x5ec710ed25d0ULL;
  for (auto& entry : table) {
    state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    entry = z ^ (z >> 31);
  }
  return table;
}
constexpr std::array<uint64_t, 256> gearTable = makeGearTable();

// Find the ends of the automatic sections of some data (see `Chunking.h`).
class SectionEndFinder {
 private:
  ConstBytes data_;
  const ChunkingParameters& parameters_;
  // A position is a candidate iff the hash is at most this threshold.
  uint64_t threshold_;

 public:
  SectionEndFinder(ConstBytes data, const ChunkingParameters& parameters)
      : data_{data},
        parameters_{parameters},
        threshold_{none /
                   std::max<uint64_t>(parameters.candidateDistance_, 1)} {}

  // Return the end of the section that starts at `begin`. The state is reset
  // for each section, so the result only depends on the data from `begin` on
  // (and not on the data before), and the boundaries resynchronize after a
  // change in the data at the first boundary that is unaffected by it.
  uint64_t findEnd(uint64_t begin) const {
    const uint64_t size = data_.size();
    if (size - begin <= parameters_.minSize_) {
      return size;
    }
    const uint64_t maxEnd = std::min(size, begin + parameters_.maxSize_);
    const uint64_t minEnd = begin + parameters_.minSize_;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data_.data());
    uint64_t hash = 0;
    // The lengths of the current runs of bytes that are equal to the byte 1,
    // 4, and 8 positions earlier. A 3-byte repetition with period `p` ends at
    // position `j` iff the run for `p` at `j` is at least 3 long.
    uint64_t run1 = 0;
    uint64_t run4 = 0;
    uint64_t run8 = 0;
    // The start of the last repetition with period 8 that ends at or before
    // the current position, and the start of the repetition with period 8 of
    // the last pair of repetitions with periods 8 and 4 (in this order, not
    // overlapping) whose second repetition ends at or before the current
    // position. Both also for the last 4 positions `j`, at index `j % 4`,
    // because a repetition that starts at `j - 2` can only follow repetitions
    // that end at or before `j - 3`.
    uint64_t last8 = none;
    uint64_t lastPair = none;
    std::array<uint64_t, 4> last8History;
    std::array<uint64_t, 4> lastPairHistory;
    last8History.fill(none);
    lastPairHistory.fill(none);
    // The first candidate of the hash, and the last position where the section
    // can end with the three repetitions.
    uint64_t candidate = none;
    uint64_t lastPossibleEnd = none;
    // Before `minEnd`, only the state matters: the hash depends on the last 64
    // bytes, and the repetitions of a possible end start at most `maxTail_`
    // bytes before it (and refer to at most 8 bytes before them). So the scan
    // can start shortly before `minEnd` with the same result.
    const uint64_t skip = parameters_.maxTail_ + 64 + 8;
    const uint64_t scanBegin = minEnd > begin + skip ? minEnd - skip : begin;
    for (uint64_t j = scanBegin; j < maxEnd; ++j) {
      const uint64_t offset = j - begin;
      const unsigned char byte = bytes[j];
      run1 = offset >= 1 && byte == bytes[j - 1] ? run1 + 1 : 0;
      run4 = offset >= 4 && byte == bytes[j - 4] ? run4 + 1 : 0;
      run8 = offset >= 8 && byte == bytes[j - 8] ? run8 + 1 : 0;
      // The index of `j - 3` in the histories (`j + 1` modulo 4).
      const size_t threeBefore = (j + 1) % 4;
      const uint64_t last8ThreeBefore = last8History[threeBefore];
      const uint64_t lastPairThreeBefore = lastPairHistory[threeBefore];
      if (run8 >= 3) {
        last8 = j - 2;
      }
      if (run4 >= 3 && last8ThreeBefore != none) {
        lastPair = last8ThreeBefore;
      }
      last8History[j % 4] = last8;
      lastPairHistory[j % 4] = lastPair;
      hash = (hash << 1) + gearTable[byte];
      if (j + 1 < minEnd) {
        continue;
      }
      if (candidate == none && hash <= threshold_) {
        candidate = j;
      }
      // The section can end after `j` if a repetition with period 1 ends at
      // `j` and follows a pair of repetitions that starts close enough to the
      // end.
      if (run1 >= 3 && lastPairThreeBefore != none &&
          j + 1 - lastPairThreeBefore <= parameters_.maxTail_) {
        if (candidate != none) {
          return j + 1;
        }
        lastPossibleEnd = j + 1;
      }
    }
    if (maxEnd == size) {
      return size;
    }
    // There is no position after the candidate where the section can end.
    // Ending at the candidate keeps the boundary content-defined (but the unit
    // of the section will be merged with the next one).
    if (candidate != none) {
      return candidate + 1;
    }
    return lastPossibleEnd != none ? lastPossibleEnd : maxEnd;
  }
};

// Append the sizes of the automatic sections of `data` to `result`.
void appendSectionSizes(std::vector<uint64_t>& result, ConstBytes data,
                        const ChunkingParameters& parameters) {
  SectionEndFinder finder{data, parameters};
  for (uint64_t begin = 0; begin < data.size();) {
    const uint64_t end = finder.findEnd(begin);
    result.push_back(end - begin);
    begin = end;
  }
}

}  // namespace

// _____________________________________________________________________________
Expected<ChunkingParameters> chunkingParameters(
    const ChunkingOptions& options) {
  const uint64_t average = options.averageSectionSize_;
  if (average < minAverageSectionSize ||
      average > std::numeric_limits<uint64_t>::max() / 4) {
    return Error{"The average section size must be at least " +
                     std::to_string(minAverageSectionSize),
                 ErrorCode::InvalidArgument};
  }
  ChunkingParameters parameters{};
  parameters.minSize_ = average / 4;
  parameters.candidateDistance_ = average - average / 4;
  parameters.maxSize_ = average * 4;
  parameters.maxTail_ = std::min<uint64_t>(average / 64, 256);
  return parameters;
}

// _____________________________________________________________________________
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingParameters& parameters,
    Span<const FixedSection> fixedSections) {
  std::vector<uint64_t> result;
  uint64_t begin = 0;
  for (const FixedSection& section : fixedSections) {
    if (section.size_ > data.size() - begin) {
      return Error{
          "The fixed section sizes must add up to the size of the data",
          ErrorCode::InvalidArgument};
    }
    if (section.size_ == 0 || !section.splitAutomatically_) {
      result.push_back(section.size_);
    } else {
      appendSectionSizes(result, data.subspan(begin, section.size_),
                         parameters);
    }
    begin += section.size_;
  }
  if (begin != data.size()) {
    return Error{"The fixed section sizes must add up to the size of the data",
                 ErrorCode::InvalidArgument};
  }
  return result;
}

// _____________________________________________________________________________
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingParameters& parameters,
    Span<const uint64_t> fixedSectionSizes) {
  if (fixedSectionSizes.empty()) {
    std::vector<uint64_t> result;
    appendSectionSizes(result, data, parameters);
    return result;
  }
  std::vector<FixedSection> fixedSections;
  fixedSections.reserve(fixedSectionSizes.size());
  for (uint64_t size : fixedSectionSizes) {
    fixedSections.push_back(FixedSection{size, true});
  }
  return chooseSectionSizes(data, parameters,
                            Span<const FixedSection>{fixedSections});
}

// _____________________________________________________________________________
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingOptions& options,
    Span<const FixedSection> fixedSections) {
  auto parameters = chunkingParameters(options);
  if (!parameters.hasValue()) {
    return std::move(parameters).error();
  }
  return chooseSectionSizes(data, parameters.value(), fixedSections);
}

// _____________________________________________________________________________
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingOptions& options,
    Span<const uint64_t> fixedSectionSizes) {
  auto parameters = chunkingParameters(options);
  if (!parameters.hasValue()) {
    return std::move(parameters).error();
  }
  return chooseSectionSizes(data, parameters.value(), fixedSectionSizes);
}

}  // namespace sectioned_zstd
