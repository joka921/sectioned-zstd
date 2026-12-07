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

#include "sectioned_zstd/IndependentUnit.h"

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

// Track the 3-byte repetitions with the periods 1, 4, and 8 in some data, to
// find the positions after which a unit can end in the start state (see
// `Chunking.h` and `IndependentUnit.h`): right after a repetition with period
// 1 that follows a repetition with period 4 that follows a repetition with
// period 8 (in this order, not overlapping), the first of which starts at most
// `maxTail` bytes before the end.
class RepetitionTracker {
 private:
  const unsigned char* bytes_;
  // The repetitions only refer to bytes at or after `begin_`.
  uint64_t begin_;
  // The lengths of the current runs of bytes that are equal to the byte 1,
  // 4, and 8 positions earlier. A 3-byte repetition with period `p` ends at
  // position `j` iff the run for `p` at `j` is at least 3 long.
  uint64_t run1_ = 0;
  uint64_t run4_ = 0;
  uint64_t run8_ = 0;
  // The start of the last repetition with period 8 that ends at or before
  // the current position, and the start of the repetition with period 8 of
  // the last pair of repetitions with periods 8 and 4 (in this order, not
  // overlapping) whose second repetition ends at or before the current
  // position. Both also for the last 4 positions `j`, at index `j % 4`,
  // because a repetition that starts at `j - 2` can only follow repetitions
  // that end at or before `j - 3`.
  uint64_t last8_ = none;
  uint64_t lastPair_ = none;
  std::array<uint64_t, 4> last8History_;
  std::array<uint64_t, 4> lastPairHistory_;
  // The start of the pair that a repetition with period 1 that ends at the
  // current position can follow.
  uint64_t lastPairThreeBefore_ = none;

 public:
  RepetitionTracker(ConstBytes data, uint64_t begin)
      : bytes_{reinterpret_cast<const unsigned char*>(data.data())},
        begin_{begin} {
    last8History_.fill(none);
    lastPairHistory_.fill(none);
  }

  // Process position `j` (the positions have to be processed in order).
  // Return the byte at `j`.
  unsigned char step(uint64_t j) {
    const uint64_t offset = j - begin_;
    const unsigned char byte = bytes_[j];
    run1_ = offset >= 1 && byte == bytes_[j - 1] ? run1_ + 1 : 0;
    run4_ = offset >= 4 && byte == bytes_[j - 4] ? run4_ + 1 : 0;
    run8_ = offset >= 8 && byte == bytes_[j - 8] ? run8_ + 1 : 0;
    // The index of `j - 3` in the histories (`j + 1` modulo 4).
    const size_t threeBefore = (j + 1) % 4;
    const uint64_t last8ThreeBefore = last8History_[threeBefore];
    lastPairThreeBefore_ = lastPairHistory_[threeBefore];
    if (run8_ >= 3) {
      last8_ = j - 2;
    }
    if (run4_ >= 3 && last8ThreeBefore != none) {
      lastPair_ = last8ThreeBefore;
    }
    last8History_[j % 4] = last8_;
    lastPairHistory_[j % 4] = lastPair_;
    return byte;
  }

  // Return true iff a unit can end in the start state after the position `j`
  // that was processed last (see above).
  bool canEndAfter(uint64_t j, uint64_t maxTail) const {
    return run1_ >= 3 && lastPairThreeBefore_ != none &&
           j + 1 - lastPairThreeBefore_ <= maxTail;
  }
};

// The repetitions of a possible end start at most `maxTail` bytes before it
// and refer to at most 8 bytes before them, and the hash depends on the last
// 64 bytes. So a scan for the possible ends and the candidates from `j` on can
// start this many bytes before `j` with the same result.
uint64_t scanContext(uint64_t maxTail) { return maxTail + 64 + 8; }

// Return the last position `end` in `(0, data.size()]` after which a unit with
// the content `data.first(end)` can end in the start state (see
// `RepetitionTracker`), or `none` if there is no such position.
uint64_t lastPossibleEnd(ConstBytes data, uint64_t maxTail) {
  const uint64_t size = data.size();
  // Search windows of growing size at the end of the data, such that the
  // typical case (a possible end close to the end) is cheap.
  for (uint64_t window = 4096;; window *= 16) {
    const uint64_t from = size > window ? size - window : 0;
    const uint64_t context = scanContext(maxTail);
    const uint64_t scanBegin = from > context ? from - context : 0;
    RepetitionTracker tracker{data, 0};
    uint64_t result = none;
    for (uint64_t j = scanBegin; j < size; ++j) {
      tracker.step(j);
      if (j >= from && tracker.canEndAfter(j, maxTail)) {
        result = j + 1;
      }
    }
    if (result != none || from == 0) {
      return result;
    }
  }
}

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
    if (parameters_.anyEnd_) {
      // The first candidate of the hash after the minimum size (the hash only
      // depends on the last 64 bytes).
      const auto* bytes = reinterpret_cast<const unsigned char*>(data_.data());
      uint64_t hash = 0;
      const uint64_t from = minEnd > begin + 64 ? minEnd - 64 : begin;
      for (uint64_t j = from; j < maxEnd; ++j) {
        hash = (hash << 1) + gearTable[bytes[j]];
        if (j + 1 >= minEnd && hash <= threshold_) {
          return j + 1;
        }
      }
      return maxEnd;
    }
    RepetitionTracker tracker{data_, begin};
    uint64_t hash = 0;
    // The first candidate of the hash, and the last position where the section
    // can end with the three repetitions.
    uint64_t candidate = none;
    uint64_t lastPossibleEnd = none;
    // Before `minEnd`, only the state matters (see `scanContext`).
    const uint64_t skip = scanContext(parameters_.maxTail_);
    const uint64_t scanBegin = minEnd > begin + skip ? minEnd - skip : begin;
    for (uint64_t j = scanBegin; j < maxEnd; ++j) {
      const unsigned char byte = tracker.step(j);
      hash = (hash << 1) + gearTable[byte];
      if (j + 1 < minEnd) {
        continue;
      }
      if (candidate == none && hash <= threshold_) {
        candidate = j;
      }
      if (tracker.canEndAfter(j, parameters_.maxTail_)) {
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

// If the last section in `result`, which ends at the end of `data`, cannot end
// in the start state, but it could end in the start state at an earlier
// position, then split it there (see `FixedSection` in `Chunking.h`).
void snapLastSectionToPossibleEnd(std::vector<uint64_t>& result,
                                  ConstBytes data,
                                  const ChunkingParameters& parameters) {
  if (result.empty() || result.back() == 0) {
    return;
  }
  auto last = data.last(result.back());
  // The section can end in the start state if the three final matches are
  // close to its end, such that the uncompressed tail after them is always
  // cheap (see `IndependentUnit.h`, which accepts tails up to 4 KiB).
  constexpr size_t alwaysCheapTail = 4096;
  if (hasFinalMatchesNearEnd(
          last.last(std::min<size_t>(last.size(), alwaysCheapTail)),
          last.size())) {
    return;
  }
  const uint64_t end = lastPossibleEnd(last, parameters.maxTail_);
  if (end != none && end < last.size()) {
    result.back() = end;
    result.push_back(last.size() - end);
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
  parameters.anyEnd_ = options.entryIndependentUnits_;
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
    auto content = data.subspan(begin, section.size_);
    if (section.size_ == 0 || !section.splitAutomatically_) {
      result.push_back(section.size_);
    } else {
      appendSectionSizes(result, content, parameters);
    }
    begin += section.size_;
    // Only the last unit of a frame may fail to end in the start state, so
    // the end of the data needs no possible end.
    if (begin < data.size() && !parameters.anyEnd_) {
      snapLastSectionToPossibleEnd(result, content, parameters);
    }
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
