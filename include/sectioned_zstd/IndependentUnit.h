// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_INDEPENDENTUNIT_H
#define SECTIONED_ZSTD_INDEPENDENTUNIT_H

#include <cstddef>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// An "independent unit" is a sequence of ZSTD blocks that encodes some data
// such that the blocks can be put into any ZSTD frame at any position where
// the decoder is in the state of a frame start, and also be decompressed on
// their own (see `SingleSegmentFrame::decompressBlocks` in
// `FrameBlocks.h`).
//
// A compressed block of a ZSTD frame may depend on the state of the decoder
// after the previous blocks: (1) the window of the previous output, (2) the
// entropy tables of the previous block, and (3) the three "repeat offsets". The
// blocks of a fresh ZSTD compressor only refer to data that the compressor has
// compressed itself (1), never reuse the entropy tables in their first block
// (2), and assume the repeat offsets of a frame start, namely `{1, 4, 8}` (3).
// A unit therefore always starts with the blocks of a fresh compressor.
//
// If a unit additionally ENDS IN THE START STATE, then any unit can follow it.
// This is achieved by ending the unit with three matches with the explicit
// offsets 8, 4, and 1, followed only by uncompressed literals: afterwards the
// repeat offsets are `{1, 4, 8}` again, no matter what the blocks before were.
// The three matches are written by hand (see `HandWrittenBlocks.h`), and
// everything before them is compressed by an ordinary ZSTD compressor, so only
// the stable API of ZSTD is used. This requires that the data contains such
// matches close to its end: everything after the first of them is stored
// uncompressed, which is only accepted if it is at most 4 KiB or 5 % of the
// compressed size of the unit. Such repetitions are common in binary data
// with runs of zero bytes, but rare in text, in random or already compressed
// data, and in sorted arrays of 64-bit integers (see "Limitations" in
// `README.md`).
//
// Data without such matches can still end in the start state if it is stored
// uncompressed in RAW BLOCKS, which are part of the standard ZSTD format and
// neither use nor change the repeat offsets or the entropy tables. This is
// done if it costs at most a little more than an ordinary compression, which
// is the case for short, empty, random, or already compressed data.
//
// The hand-written end of a unit is verified by decoding it (see
// `checkEndsInStartState` in `IndependentUnit.cpp`). If a future version of
// ZSTD decodes it differently, the unit is treated like data without the three
// matches, so the result is always correct.
namespace sectioned_zstd {

// A compressed unit: its blocks (without a frame header, and with the
// last-block flag cleared), and whether it ends in the start state (see
// above).
struct CompressedUnit {
  // The compressed blocks of the unit, each with its block header.
  std::vector<char> blocks_;
  // True iff the decoder is in the start state after the blocks (see above).
  bool endsInStartState_ = false;
};

// Compress `data` as an independent unit with the ZSTD `compressionLevel`. If
// `endInStartState` is false, the blocks are those of an ordinary compression.
// If it is true, the unit ends in the start state, unless this is not possible
// for the `data` without a significantly worse compression (see above). In
// that case, the blocks of an ordinary compression are returned, and their
// `endsInStartState_` is false. Return an error if ZSTD fails to compress (for
// example, because memory cannot be allocated).
Expected<CompressedUnit> compressIndependentUnit(ConstBytes data,
                                                 int compressionLevel,
                                                 bool endInStartState);

// Return true iff `end`, the last bytes of some data with `totalSize` bytes,
// contains the three matches that `compressIndependentUnit` needs to end a
// compressed unit of the data in the start state (see above), without
// referring to the bytes before `end`. This is a cheap necessary condition
// that is used to avoid compressing data that most likely cannot end in the
// start state (see `SectionedFrameBuilder`); `compressIndependentUnit` may
// still fail (if the end is not cheap), or succeed with matches that partially
// lie before `end` or with raw blocks.
bool hasFinalMatchesNearEnd(ConstBytes end, size_t totalSize);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_INDEPENDENTUNIT_H
