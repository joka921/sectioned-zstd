// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_SECTIONEDDIFF_H
#define SECTIONED_ZSTD_SECTIONEDDIFF_H

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// A SECTIONED DIFF turns a sectioned frame `base` into a sectioned frame
// `target` (see `SectionedFrame.h`) section by section:
//
//   base:    [ section 0 ][ section 1  ][ section 2  ]
//                │ copy        │ patch        │ patch
//   target:  [ section 0 ][ section 1' ][ section 2' ][ section 3 ]
//                                                         │ patch (no
//                                                         reference)
//
// Each section of the `target` is either a COPY of a section of the `base`
// with the same content (size and SHA-256 hash), or a PATCH: the content of
// the section, compressed with ZSTD relative to the section of the `base` at
// the same position as a reference (see `PatchFrom.h`), or without a reference
// if the base has no section at that position.
//
// When the diff is applied (`applyDiff`), the copied sections are neither
// decompressed nor compressed again: the compressed blocks of their units are
// copied from the `base` to the result. Only the base sections that are
// references of patches are decompressed (only their units), and only the
// patched sections are compressed. The identity of the base and the
// correctness of the result are verified via the hashes of the sections: the
// hashes of the copied sections are compared with the hashes in the index of
// the base, and the patched sections are hashed after they are decompressed.
//
// The result of `applyDiff` is the `target` byte for byte if the applier uses
// the same version of ZSTD as the producer of the target (the compression
// level is stored in the diff). With another version of ZSTD, the result has
// the same content and the same sections (which is verified), but its
// compressed bytes may differ.
//
// The file format of a diff is described in `docs/format.md`.
namespace sectioned_zstd {

// The ZSTD compression level of the patches in a diff by default. Diffs are
// typically computed once and applied many times, so a high level pays off.
constexpr int defaultPatchCompressionLevel = 19;

// Return true iff `diff` starts with the magic bytes and the version of a
// sectioned diff (the rest is not validated).
bool isSectionedDiff(ConstBytes diff);

// Compute the diff that turns the sectioned frame `compressedBase` into the
// sectioned frame `compressedTarget`. The patches are compressed with the
// `patchCompressionLevel`. Return an error if one of the frames is not a valid
// sectioned frame, or if ZSTD fails. This decompresses both frames completely,
// so it is much more expensive than applying the diff.
Expected<std::vector<char>> computeDiff(
    ConstBytes compressedBase, ConstBytes compressedTarget,
    int patchCompressionLevel = defaultPatchCompressionLevel);

// Apply the `diff` to the sectioned frame `compressedBase` and return the
// sectioned target frame (see above). Return an error if the `diff` is invalid
// or corrupted (`InvalidFormat`), if it does not belong to the
// `compressedBase` (`WrongBase`), if the `compressedBase` is not a valid
// sectioned frame or corrupted (`InvalidFormat`), if the target would be larger
// than `maxTargetSize` (`LimitExceeded`), or if ZSTD fails (`ZstdFailure`).
Expected<std::vector<char>> applyDiff(
    ConstBytes compressedBase, ConstBytes diff,
    uint64_t maxTargetSize = std::numeric_limits<uint64_t>::max());

// Statistics about a diff (see `describeDiff`).
struct DiffSummary {
  // The size of the diff in bytes.
  uint64_t diffSize_ = 0;
  // The (decompressed) size of the target.
  uint64_t targetSize_ = 0;
  // The number of sections of the target, and how many of them are copied.
  uint64_t numSections_ = 0;
  uint64_t numCopiedSections_ = 0;
  // The (decompressed) size of the copied sections.
  uint64_t copiedBytes_ = 0;
  // The total size of the patches.
  uint64_t patchBytes_ = 0;

  // Return a one-line human-readable description.
  std::string toString() const;
};

// Return the `DiffSummary` of the `diff`, or an error if it is invalid.
Expected<DiffSummary> describeDiff(ConstBytes diff);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_SECTIONEDDIFF_H
