// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_CHUNKING_H
#define SECTIONED_ZSTD_CHUNKING_H

#include <cstdint>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// AUTOMATIC SECTIONS: content-defined chunking of data into sections of a
// given average size, such that
//
// 1. the boundaries only depend on the data close to them, so an insertion or
//    deletion only changes the one or two sections around it, and all other
//    sections keep their content (they only move), and
// 2. each section can be compressed as an independent unit that ends in the
//    start state of the decoder (see `IndependentUnit.h`), so that its
//    compressed blocks can be copied on their own.
//
// The boundaries are chosen like in other content-defined chunkers (rsync,
// restic, FastCDC): after a minimum size, a rolling "gear" hash over the last
// 64 bytes marks the first CANDIDATE, with a probability per byte that yields
// the average size. Unlike in other chunkers, the section does not end exactly
// at the candidate, but at the first position after it where a unit can end
// in the start state: right after three 3-byte repetitions with the periods 8,
// 4, and 1 (in this order, not overlapping), the first of which starts at most
// `maxTail_` bytes before the end of the section (see `IndependentUnit.h`).
// This position also only depends on the data close to it. If there is no
// such position until the maximum size of a section, the section ends right
// after the candidate (its unit will then be merged with the next one, unless
// the data is incompressible), or if there is no candidate, at the last
// position where a unit can end in the start state, or at the maximum size.
//
// How well this works depends on how often the data has such repetitions,
// see "Automatic sections" in `README.md` for measurements on different kinds
// of data. If they are rare, the sections are larger than the average size,
// and if there are none, the sections are still content-defined (so a diff
// can identify unchanged sections), but their units are merged.
namespace sectioned_zstd {

// The smallest supported average size of automatic sections. Smaller sections
// cost too much compression (see `README.md`: already at this size, the index
// alone costs up to 14 % for well-compressible data).
constexpr uint64_t minAverageSectionSize = 4096;

// The options of the automatic sections.
struct ChunkingOptions {
  // The average size of a section (the actual sizes vary between a quarter of
  // it and four times of it, and are larger on average if the data has few
  // positions where a unit can end in the start state). Must be at least
  // `minAverageSectionSize`. Smaller sections make applying a diff cheaper
  // (only the changed sections are compressed again), but cost more
  // compression: each section costs 57 bytes in the index, and loses the
  // matches into the previous sections. The default of 64 KiB costs at most
  // about 1.5 % for the data in the measurements in `README.md`; for text,
  // 16 KiB already costs about 8 %, for binary data about 1-2 %.
  uint64_t averageSectionSize_ = 64 * 1024;
};

// The parameters of the chunking algorithm (see above). They are derived from
// the `ChunkingOptions` by `chunkingParameters`, and only exposed for tests
// and measurements.
struct ChunkingParameters {
  // A section is at least `minSize_` bytes large, except for the last one.
  uint64_t minSize_;
  // The expected distance of the first candidate of the rolling hash from the
  // minimum size.
  uint64_t candidateDistance_;
  // A section is at most `maxSize_` bytes large.
  uint64_t maxSize_;
  // The three repetitions start at most this many bytes before the end of a
  // section (see above).
  uint64_t maxTail_;
};

// Return the `ChunkingParameters` for the `options`, or an error if the
// options are invalid.
Expected<ChunkingParameters> chunkingParameters(const ChunkingOptions& options);

// Split `data` into automatic sections with the given `parameters` and return
// their sizes, which add up to `data.size()` (the result is empty for empty
// `data`). If `fixedSectionSizes` are given (they have to add up to
// `data.size()`), then these sections are split further, such that each fixed
// boundary is also a boundary of the result. This can be used to align
// sections with the natural parts of the data. Return an error if the
// `fixedSectionSizes` do not add up to `data.size()`.
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingParameters& parameters,
    Span<const uint64_t> fixedSectionSizes = {});

// Same as above, but with the parameters for the `options`. Return an error if
// the `options` are invalid.
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingOptions& options,
    Span<const uint64_t> fixedSectionSizes = {});

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_CHUNKING_H
