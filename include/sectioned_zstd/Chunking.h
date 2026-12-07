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
  // If true, the frame consists of ENTRY-INDEPENDENT units (version 2, see
  // `EntryIndependence.h`): a section can then end anywhere, so the sections
  // are chosen by the rolling hash alone (and their sizes follow the average
  // size closely), and each section is a unit of its own (see
  // `maxMergedUnitSize_`).
  bool entryIndependentUnits_ = false;
  // Only for `entryIndependentUnits_`, and only if a reusable base is given
  // (see `compressSectioned`): consecutive NEW sections (whose content the
  // base does not have) are MERGED into units of at most this size, which
  // saves the overhead of compressing many small units one by one (see
  // `UnitOptions` for the details). 0 disables the merging. Measured on real
  // data, a cap of about twice the average section size works best: larger
  // merged units cost more in the next version in which one of their
  // sections changes.
  uint64_t maxMergedUnitSize_ = 0;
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
  // If true, a section can end anywhere (see
  // `ChunkingOptions::entryIndependentUnits_`).
  bool anyEnd_ = false;
};

// Return the `ChunkingParameters` for the `options`, or an error if the
// options are invalid.
Expected<ChunkingParameters> chunkingParameters(const ChunkingOptions& options);

// A FIXED SECTION is a natural part of the data that is given by the user to
// align the automatic sections with it (see `chooseSectionSizes`): each of its
// boundaries is also a boundary of the automatic sections.
struct FixedSection {
  // The size of the section.
  uint64_t size_ = 0;
  // If true, the section is split further into automatic sections. If false,
  // it stays a single section, no matter how large it is. This is useful for a
  // large part of the data that is expected to either stay the same as a whole
  // or to change completely (for example a dictionary that is only rebuilt
  // from scratch): as a single section, it is a single unit that is copied by
  // a diff with almost no overhead (one hash and one unit in the index), and
  // its compression does not lose the matches across the boundaries of
  // automatic sections.
  //
  // NOTE: If the data of a fixed section (that is not at the end of the data)
  // does not allow its last section to end in the start state (see above),
  // then that section would be merged with the next one into a single unit,
  // which could then only be copied together. Instead, the last section is
  // split at the last position where it can end in the start state, if there
  // is one, and the (typically short) rest becomes a section of its own. This
  // also applies to a fixed section that is not split automatically, which
  // thus becomes up to two sections: a large one that is a unit of its own,
  // and the short rest.
  bool splitAutomatically_ = true;
};

// Split `data` into automatic sections with the given `parameters` and return
// their sizes, which add up to `data.size()` (the result is empty for empty
// `data`). If `fixedSections` are given (their sizes have to add up to
// `data.size()`), then each of them is either split further or kept as a
// single section (see `FixedSection`, also for the exception of its NOTE),
// such that each fixed boundary is also a boundary of the result. A fixed
// section of size zero is kept as an empty section. Return an error if the
// sizes of the `fixedSections` do not add up to `data.size()`.
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingParameters& parameters,
    Span<const FixedSection> fixedSections);

// Same as above, but with fixed sections of the given sizes, all of which are
// split further (or without fixed sections if `fixedSectionSizes` is empty).
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingParameters& parameters,
    Span<const uint64_t> fixedSectionSizes = {});

// Same as the two functions above, but with the parameters for the `options`.
// Return an error if the `options` are invalid.
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingOptions& options,
    Span<const FixedSection> fixedSections);
Expected<std::vector<uint64_t>> chooseSectionSizes(
    ConstBytes data, const ChunkingOptions& options,
    Span<const uint64_t> fixedSectionSizes = {});

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_CHUNKING_H
