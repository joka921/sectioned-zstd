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
//   base:    [ A ][ B  ][ C  ][ D ][ E ]
//              │ copy  ╲    ╱       │ copy
//              │      patch 0       │
//   target:  [ A ][ B' ][ X ][ C' ][ E ][ F ]
//                                        │ patch 1 (no reference)
//
// Each section of the `target` is either a COPY of a section of the `base`
// with the same content (size and SHA-256 hash), or a part of a PATCH: the
// content of one or more consecutive changed sections, compressed with ZSTD
// relative to a range of sections of the base as a reference (see
// `PatchFrom.h`), namely the sections between the copies before and after
// the changed sections. With automatic sections (see `Chunking.h`), an edit
// of the data typically changes one or two sections, and the boundaries of
// all other sections stay the same, so the diff of a few edits is a few small
// patches and copies of everything else.
//
// When the diff is applied (`applyDiff`), the copied sections are neither
// decompressed nor compressed again: the compressed blocks of their units are
// copied from the `base` to the result. Only the base sections that are
// references of patches are decompressed (only their units), and only the
// patched sections are compressed. (A copied section whose unit in the base
// also contains other sections that are not copied along with it is
// decompressed and compressed again.) The identity of the base and the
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
// The base may also be an ORDINARY ZSTD frame (without an index, for example
// written by `ZSTD_compress`), which is then treated as a sectioned frame with
// a single section (see `SectionedFrame::fromOrdinaryFrame`). This allows to
// switch existing ZSTD files to sectioned frames with a diff: all sections of
// the target are then patches relative to the content of the ordinary frame,
// which is decompressed by `computeDiff` and by `applyDiff`.
//
// The file format of a diff is described in `docs/format.md`.
namespace sectioned_zstd {

// The ZSTD compression level of the patches in a diff by default. Diffs are
// typically computed once and applied many times, so a high level pays off.
constexpr int defaultPatchCompressionLevel = 19;

// Return true iff `diff` starts with the magic bytes and the version of a
// sectioned diff (the rest is not validated).
bool isSectionedDiff(ConstBytes diff);

// The options of `computeDiff`.
struct DiffOptions {
  // The ZSTD compression level of the patches.
  int patchCompressionLevel_ = defaultPatchCompressionLevel;
  // A patch contains consecutive changed sections of the target with at most
  // this many bytes (or a single larger section).
  uint64_t maxPatchSize_ = uint64_t{16} << 20;
  // The reference of a patch is at most this large (unless the sections of
  // the base that correspond to a single section of the target are larger).
  // The memory that is needed to compute or apply a patch, and the window size
  // of the patch, are proportional to the size of the patch plus the size of
  // its reference.
  uint64_t maxReferenceSize_ = uint64_t{64} << 20;
};

// Compute the diff that turns the sectioned (or ordinary, see above) frame
// `compressedBase` into the sectioned frame `compressedTarget` (see above).
// The sections of the target that also occur in the base are copies, all
// others are patches: each run of
// consecutive changed sections is split into patches of at most
// `options.maxPatchSize_` bytes, whose reference is the sections of the base
// between the copies before and after the run (where the content of the run
// most likely comes from): the corresponding sections if this gap has as many
// sections as the run, otherwise the whole gap, or if it is larger than
// `options.maxReferenceSize_`, the part of it at the same relative position.
// Return an error if the base is neither a valid sectioned frame nor a valid
// ordinary frame, if the target is not a valid sectioned frame, or if ZSTD
// fails. This decompresses the patched sections of the target and their
// references in the base, and compresses the patches at a high level, so it is
// much more expensive than applying the diff.
Expected<std::vector<char>> computeDiff(ConstBytes compressedBase,
                                        ConstBytes compressedTarget,
                                        const DiffOptions& options);

// Same as above, with the default options and the given
// `patchCompressionLevel`.
Expected<std::vector<char>> computeDiff(
    ConstBytes compressedBase, ConstBytes compressedTarget,
    int patchCompressionLevel = defaultPatchCompressionLevel);

// Apply the `diff` to the sectioned (or ordinary, see above) frame
// `compressedBase` and return the sectioned target frame (see above). Return
// an error if the `diff` is invalid or corrupted (`InvalidFormat`), if it does
// not belong to the `compressedBase`, or if the `compressedBase` is neither a
// valid sectioned frame nor a valid ordinary frame (`WrongBase`), if the
// `compressedBase` is corrupted (`InvalidFormat` or `ZstdFailure`), if the
// target would be larger than `maxTargetSize` (`LimitExceeded`), or if ZSTD
// fails (`ZstdFailure`).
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
  // The number of patches, and their total size.
  uint64_t numPatches_ = 0;
  uint64_t patchBytes_ = 0;

  // Return a one-line human-readable description.
  std::string toString() const;
};

// Return the `DiffSummary` of the `diff`, or an error if it is invalid.
Expected<DiffSummary> describeDiff(ConstBytes diff);

// The work of applying a diff to its base (see `costOfApplyingDiff`). All sizes
// are decompressed sizes in bytes.
struct DiffApplicationCost {
  // The size of the content of the base and of the target.
  uint64_t baseSize_ = 0;
  uint64_t targetSize_ = 0;
  // The total size of the units of the base that have to be decompressed: the
  // units that contain the references of the patches, and the units of copied
  // sections that cannot be copied as complete units.
  uint64_t decompressedBaseBytes_ = 0;
  // The size of the sections of the target that are copied as complete units
  // (neither decompressed nor compressed).
  uint64_t copiedTargetBytes_ = 0;
  // The size of the sections of the target that have to be compressed: the
  // patched sections, and the copied sections that cannot be copied as
  // complete units.
  uint64_t compressedTargetBytes_ = 0;

  // Return a one-line human-readable description.
  std::string toString() const;
};

// Return the `DiffApplicationCost` of applying the `diff` to the
// `compressedBase` (without applying it, nothing is decompressed). Return an
// error like `applyDiff` if the `diff` is invalid or does not belong to the
// `compressedBase`. In rare cases (a copied unit after a section that could
// not end in the start state, see `SectionedFrameBuilder::copyUnit`),
// `applyDiff` decompresses and compresses a little more than reported.
Expected<DiffApplicationCost> costOfApplyingDiff(ConstBytes compressedBase,
                                                 ConstBytes diff);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_SECTIONEDDIFF_H
