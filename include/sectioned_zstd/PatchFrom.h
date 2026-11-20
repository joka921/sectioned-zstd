// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_PATCHFROM_H
#define SECTIONED_ZSTD_PATCHFROM_H

#include <cstddef>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// Compression of data relative to a REFERENCE, like `zstd --patch-from`: the
// reference is logically placed directly before the data, so the compressor
// can encode the parts of the data that also occur in the reference as matches
// into the reference. If the data is a modified version of the reference, the
// result is tiny (roughly proportional to the size of the modifications). The
// same reference is needed for the decompression. This is the "patch" of a
// section in a diff (see `SectionedDiff.h`).
//
// Only the stable API of ZSTD (>= 1.4.0) is used (`ZSTD_CCtx_refPrefix`,
// `ZSTD_DCtx_refPrefix`, and the advanced parameters).
namespace sectioned_zstd {

// Compress `data` relative to the `reference` with the given ZSTD
// `compressionLevel` (see above). The result is a regular ZSTD frame that
// stores the size and a checksum of `data`; the window of the frame covers the
// reference and the data. The high levels (19 and above) give noticeably
// smaller results for this use case and are still fast enough for data in the
// range of a few hundred megabytes. Return an error if ZSTD fails.
Expected<std::vector<char>> compressWithReference(ConstBytes reference,
                                                  ConstBytes data,
                                                  int compressionLevel);

// Decompress a frame that was written by `compressWithReference` with the same
// `reference` into `out`, which has to have room for the decompressed data.
// Return the number of decompressed bytes, or an error if the frame is
// corrupted, if `out` is too small, or if the `reference` is not the one that
// was used for the compression (detected via the checksum of the frame, which
// is only 32 bits long, so in very rare cases a wrong reference is not
// detected; `SectionedDiff.h` additionally checks the SHA-256 hash of the
// result).
Expected<size_t> decompressWithReference(ConstBytes reference,
                                         ConstBytes compressed,
                                         MutableBytes out);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_PATCHFROM_H
