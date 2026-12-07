// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_ENTRYINDEPENDENCE_H
#define SECTIONED_ZSTD_ENTRYINDEPENDENCE_H

#include <cstddef>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/IndependentUnit.h"
#include "sectioned_zstd/Span.h"

// ENTRY-INDEPENDENT UNITS: compressed blocks that decode to the same content
// no matter in which state the decoder is before them, so they can be placed
// anywhere in a frame (and in any order), and they can end anywhere.
//
// The blocks of a fresh ZSTD compressor (`ZSTD_compress`) already have almost
// all of these properties: the first block never repeats entropy tables of
// earlier blocks, and no match refers to data before the first block. The only
// dependence on the state of the decoder are the REPEAT OFFSETS: a fresh
// compressor assumes the repeat offsets `{1, 4, 8}` of the start state, and
// may use them as repcodes before its own matches have replaced them.
//
// `makeEntryIndependent` removes this dependence by TRANSCODING the sequence
// sections of the first block(s): it decodes the sequences, and encodes each
// match that refers to one of the three inherited repeat offsets with an
// explicit offset instead (and every following repcode against the changed
// history) until the history of the rewritten blocks is the same as that of the
// original blocks, without any inherited value. Everything after that point is
// copied verbatim (also the bits of the sequence bitstream of the first block
// after the last changed sequence, see the implementation). The literals are
// never changed. If an offset code is not representable by the FSE table of the
// block, a new table is written (or the predefined one). Because the sequences
// are not changed, only their encoding, the compression ratio is the same as
// that of `ZSTD_compress` (within a few bytes per unit).
//
// The units of the frames of version 2 (see `SectionedFrame.h`) are entry
// independent, while the units of version 1 have to end in the start state
// (see `IndependentUnit.h`), which needs repetitions with the periods 8, 4,
// and 1 near their end.
namespace sectioned_zstd {

// Return the `blocks` (block headers and contents, as in a frame written by a
// fresh ZSTD compressor) as entry-independent blocks (see above). The last-
// block flags are kept. Return an error if the blocks are malformed or use a
// feature that the transcoder does not support (then `compressEntryIndependent
// Unit` falls back to raw blocks).
Expected<std::vector<char>> makeEntryIndependent(ConstBytes blocks);

// Compress `data` like `ZSTD_compress` with the given `compressionLevel` and
// make the blocks entry independent. The `endsInStartState_` of the result is
// true (it can be followed by any entry-independent unit). If the transcoding
// fails, which should not happen for blocks written by ZSTD, the data is
// stored in raw blocks, which are always entry independent. Return an error if
// ZSTD fails to compress.
Expected<CompressedUnit> compressEntryIndependentUnit(ConstBytes data,
                                                      int compressionLevel);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_ENTRYINDEPENDENCE_H
