// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_SECTIONEDFRAME_H
#define SECTIONED_ZSTD_SECTIONEDFRAME_H

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "sectioned_zstd/Buffer.h"
#include "sectioned_zstd/Chunking.h"
#include "sectioned_zstd/ContentHash.h"
#include "sectioned_zstd/Expected.h"
#include "sectioned_zstd/Span.h"

// A SECTIONED ZSTD FRAME is an ordinary ZSTD frame (which every ZSTD
// decompressor reads) whose content is divided into SECTIONS, followed by a
// skippable frame (which every ZSTD decompressor ignores) with a
// `SectionIndex`:
//
//   ┌────────┬────────────────┬────────────────┬─────┬──────────────────────┐
//   │ frame  │ unit 0         │ unit 1         │ ... │ skippable frame with │
//   │ header │ (sections 0,1) │ (section 2)    │     │ the `SectionIndex`   │
//   └────────┴────────────────┴────────────────┴─────┴──────────────────────┘
//
// The sections are chosen by the writer, typically along the natural parts of
// the data, or automatically by content-defined chunking (see `Chunking.h` and
// `compressWithAutomaticSections` below). Their compressed blocks form
// INDEPENDENT UNITS (see `IndependentUnit.h`): each unit can be decompressed on
// its own, and the compressed blocks of a unit can be copied verbatim into
// another sectioned frame. Ideally, each section is a unit of its own. A
// section is merged with the following section(s) into one unit if its
// compression cannot end in the start state of the decoder, which depends on
// the data near its end (see `IndependentUnit.h` and "Limitations" in
// `README.md`; short, empty, and random sections are stored uncompressed
// instead, and are always units of their own). The index stores the size and
// the SHA-256 hash of the content of each section, so it can be determined
// without decompression whether a unit of one frame can be reused for another
// frame with partially the same content. The file format is described in
// `docs/format.md`.
//
// Everything only uses the stable API of ZSTD that exists in all supported
// versions. Nothing throws for invalid input or if ZSTD fails; errors are
// reported via `Expected` (see `Expected.h`).
namespace sectioned_zstd {

// A section of a sectioned frame (see above).
struct SectionInfo {
  // The size of the (decompressed) content of the section.
  uint64_t size_ = 0;
  // The SHA-256 hash of the content of the section (see `ContentHash.h`).
  ContentHash hash_{};

  bool operator==(const SectionInfo& other) const {
    return size_ == other.size_ && hash_ == other.hash_;
  }
  bool operator!=(const SectionInfo& other) const { return !(*this == other); }
};

// An independent unit of a sectioned frame (see above).
struct UnitInfo {
  // The number of sections of the unit. The units consist of consecutive
  // sections, in order.
  uint64_t numSections_ = 0;
  // The size of the compressed blocks of the unit. The blocks of the units
  // follow each other directly after the frame header.
  uint64_t compressedSize_ = 0;
  // True iff the decoder is in the start state after the unit, so that any
  // unit may follow it (see `IndependentUnit.h`). This can only be false
  // for the last unit of a frame (if its content does not allow it).
  bool endsInStartState_ = false;
};

// The index of a sectioned frame.
struct SectionIndex {
  // All sections of the frame, in the order of their content.
  std::vector<SectionInfo> sections_;
  // All units of the frame, in order. Each unit consists of the next
  // `numSections_` sections.
  std::vector<UnitInfo> units_;
  // The ZSTD compression level with which the units that were not copied from
  // another frame were compressed. A diff uses it to compress the sections of
  // the target that it does not copy, such that the result is the target byte
  // for byte (see `SectionedDiff.h`).
  int compressionLevel_ = 0;
  // True iff all units are ENTRY INDEPENDENT (version 2 of the index, see
  // `EntryIndependence.h`): they can be copied to any position of another such
  // frame. Otherwise (version 1), a unit can only follow a unit that ends in
  // the start state.
  bool entryIndependent_ = false;
};

// A view of a sectioned frame together with its parsed and validated index.
class SectionedFrame {
 private:
  ConstBytes compressed_;
  SectionIndex index_;
  // The decompressed offset at which each section begins, followed by the
  // total size of the content.
  std::vector<uint64_t> sectionBegins_;
  // The offset in `compressed_` at which the blocks of each unit begin,
  // followed by the end of the blocks of the last unit.
  std::vector<uint64_t> unitBegins_;
  // The index of the first section of each unit, followed by the number of
  // sections.
  std::vector<size_t> unitFirstSections_;
  // The offset of the header of the last block of each unit (relative to the
  // start of the unit).
  std::vector<size_t> unitLastBlockHeaders_;

 public:
  // Parse the index of the sectioned frame `compressed` (which must stay
  // valid as long as the result is used) and check that it is consistent with
  // the frame. Return an error if `compressed` is not a valid sectioned frame
  // (for example, an ordinary ZSTD frame without an index).
  static Expected<SectionedFrame> read(ConstBytes compressed);

  // Return a view of an ORDINARY ZSTD frame `compressed` (for example, one
  // written by `ZSTD_compress`, optionally followed by skippable frames, which
  // are ignored) as a sectioned frame with a single section and a single unit
  // that does not end in the start state. This allows a diff from an ordinary
  // frame to a sectioned frame (see `SectionedDiff.h`), for example to switch
  // existing ZSTD files to sectioned frames with a diff. The frame has to store
  // its content size, which must be at most `maxContentSize`. Unlike `read`,
  // this decompresses the whole frame (to compute the hash of its content).
  // Return an error if `compressed` does not start with a valid ZSTD frame, if
  // its content size is unknown or too large, or if it is corrupted.
  static Expected<SectionedFrame> fromOrdinaryFrame(
      ConstBytes compressed, uint64_t maxContentSize = UINT64_MAX);

  // Return `read(compressed)` if `compressed` ends with the index of a
  // sectioned frame, else `fromOrdinaryFrame(compressed, maxContentSize)`.
  // A sectioned frame with a corrupted index is thus reported as an error, and
  // not silently treated as an ordinary frame.
  static Expected<SectionedFrame> readSectionedOrOrdinary(
      ConstBytes compressed, uint64_t maxContentSize = UINT64_MAX);

  const SectionIndex& index() const { return index_; }
  size_t numSections() const { return index_.sections_.size(); }
  size_t numUnits() const { return index_.units_.size(); }
  // The size of the compressed frame (including the index).
  size_t compressedSize() const { return compressed_.size(); }
  const SectionInfo& section(size_t i) const { return index_.sections_.at(i); }
  const UnitInfo& unit(size_t u) const { return index_.units_.at(u); }

  // The decompressed offset of section `i` (or the total size of the content
  // for `i == numSections()`).
  uint64_t sectionBegin(size_t i) const { return sectionBegins_.at(i); }

  // The index of the first section of unit `u` (or `numSections()` for
  // `u == numUnits()`).
  size_t firstSectionOfUnit(size_t u) const { return unitFirstSections_.at(u); }

  // The index of the unit that contains section `i`. Return an error if there
  // is no section `i`.
  Expected<size_t> unitOfSection(size_t i) const;

  // The compressed blocks of unit `u` (with the last-block flag as it is in the
  // frame), and the offset of the header of its last block within them.
  ConstBytes unitBlocks(size_t u) const;
  size_t unitLastBlockHeader(size_t u) const {
    return unitLastBlockHeaders_.at(u);
  }

  // Decompress unit `u` (only that unit). Return an error if its blocks are
  // corrupted.
  Expected<UninitializedBuffer> decompressUnit(size_t u) const;

  // Decompress section `i` (only the unit that contains it, see
  // `unitOfSection`). Return an error if there is no section `i` or if its unit
  // is corrupted.
  Expected<UninitializedBuffer> decompressSection(size_t i) const;
};

// Decompress `compressed`, which has to consist of a single ZSTD frame that
// stores its content size (for example, a sectioned frame, or a frame written
// by `ZSTD_compress`), optionally followed by skippable frames. This is what
// every reader of a sectioned frame can do, with every version of ZSTD (the
// index is not needed). Return an error if the data is corrupted or if its
// content size is larger than `maxContentSize`.
Expected<UninitializedBuffer> decompressAll(
    ConstBytes compressed, uint64_t maxContentSize = UINT64_MAX);

// Build a sectioned frame section by section, either from the content of a
// section (which is compressed) or by copying a unit of another sectioned
// frame (which is not decompressed).
class SectionedFrameBuilder {
 private:
  int compressionLevel_;
  // True iff the frame consists of entry-independent units (version 2, see
  // `EntryIndependence.h`). Then the pending sections are only compressed by
  // `endUnit` (or `copyUnit` or `finish`), as a single unit.
  bool entryIndependent_ = false;
  // The frame header (whose content size is written by `finish`), followed by
  // the blocks of the units so far.
  std::vector<char> frame_;
  SectionIndex index_;
  uint64_t contentSize_ = 0;
  // The offset in `frame_` of the header of the last block so far.
  std::optional<size_t> lastBlockHeader_;
  // False after a unit was copied that does not end in the start state.
  bool canAppend_ = true;
  // The sections that were added, but are not compressed yet: The most recent
  // section is only compressed when the next section is added (or by
  // `finish`), because only the last unit of a frame may fail to end in the
  // start state. If a unit cannot end in the start state, the following
  // sections are added to the same unit.
  std::vector<ConstBytes> pendingParts_;
  std::vector<SectionInfo> pendingSections_;
  // The storage for the pending parts that are owned by the builder (see
  // `copyUnit`).
  std::vector<UninitializedBuffer> ownedParts_;

 public:
  // The fresh units are compressed with the given ZSTD `compressionLevel`.
  // If `entryIndependent` is true, the frame consists of entry-independent
  // units (version 2, see above).
  explicit SectionedFrameBuilder(int compressionLevel,
                                 bool entryIndependent = false);

  // Only for entry-independent units: compress the sections that were added
  // since the last unit as a single unit. Return an error if ZSTD fails to
  // compress. Does nothing for frames of version 1 (whose units are chosen
  // automatically) or if there are no such sections.
  Expected<void> endUnit();

  // Reserve memory for a frame of `numBytes` compressed bytes. This only
  // avoids the reallocations (and the page faults of fresh memory) while
  // the frame grows, which dominate the cost of copying many units.
  void reserve(size_t numBytes) { frame_.reserve(numBytes); }

  // Append a section with the given `content`, which has to stay valid until
  // `finish` is called. If the `hash` of the content is known, it can be
  // passed to avoid computing it again. Return an error if nothing can be
  // appended anymore (see `copyUnit`), or if ZSTD fails to compress.
  Expected<void> addSection(ConstBytes content,
                            std::optional<ContentHash> hash = std::nullopt);

  // Passing a temporary would leave the builder with a dangling view of the
  // content (see above), so this is a compile-time error for the common cases.
  Expected<void> addSection(std::vector<char>&& content,
                            std::optional<ContentHash> hash = std::nullopt) =
      delete;
  Expected<void> addSection(UninitializedBuffer&& content,
                            std::optional<ContentHash> hash = std::nullopt) =
      delete;

  // Append the sections of unit `u` of the `base` frame by copying its
  // compressed blocks. If that unit does not end in the start state, then
  // nothing can be appended afterwards. In the rare case that the previous
  // section cannot end in the start state, the unit is decompressed instead and
  // added to the unit of the previous section. Return an error if nothing can
  // be appended anymore, if that decompression fails, or if ZSTD fails to
  // compress.
  Expected<void> copyUnit(const SectionedFrame& base, size_t u);

  // Return the complete sectioned frame, or an error if ZSTD fails to compress.
  Expected<std::vector<char>> finish() &&;

 private:
  // Compress the pending sections as one unit that ends in the start state.
  // If that is not possible, then nothing happens and false is returned,
  // unless `isLast` is true, in which case the unit is compressed regularly.
  // Return an error if ZSTD fails to compress.
  Expected<bool> tryToCompressPending(bool isLast);

  // Append the `blocks` of a unit, the header of whose last block is at
  // `lastBlockHeader`, with the given `info` and `sections`.
  void appendUnit(ConstBytes blocks, size_t lastBlockHeader, UnitInfo info,
                  Span<const SectionInfo> sections);
};

// How `compressSectioned` forms the units of a frame.
struct UnitOptions {
  // If true, the frame consists of entry-independent units (version 2, see
  // `EntryIndependence.h`).
  bool entryIndependent_ = false;
  // Only for `entryIndependent_` frames, and only if the `reusableBase` is
  // such a frame as well: consecutive NEW sections, whose content the base
  // does not have, are merged into units of at most this size (a single
  // section can be larger). Every other section that cannot be copied is a
  // unit of its own; in particular, when one section of a merged unit
  // changes, its other sections become units of their own again, so that a
  // merged unit is compressed again at most once. 0 disables the merging,
  // then each section is a unit of its own.
  uint64_t maxMergedUnitSize_ = 0;
};

// Compress `data` as a sectioned frame with the ZSTD `compressionLevel`. The
// sections have the given `sectionSizes`, whose sum must be `data.size()`. If a
// `reusableBase` frame is given, then each of its units whose sections have the
// same content as consecutive sections of `data` is copied instead of
// compressing these sections again (a unit that does not end in the start
// state only at the end of the new frame). The result is deterministic for the
// same version of ZSTD, and copying a unit yields the same result as
// compressing it again. Return an error if the `sectionSizes` do not add up to
// `data.size()`, or if ZSTD fails to compress. The `unitOptions` decide how
// the sections are grouped into units (see `UnitOptions`); a unit of the
// `reusableBase` is only copied if both frames have the same version.
Expected<std::vector<char>> compressSectioned(
    ConstBytes data, Span<const uint64_t> sectionSizes, int compressionLevel,
    const SectionedFrame* reusableBase = nullptr,
    const UnitOptions& unitOptions = {});

// Compress `data` as a sectioned frame with AUTOMATIC SECTIONS: the sections
// are chosen by content-defined chunking with the `options` (see
// `Chunking.h`), so the sections of two versions of some data that only differ
// by a few insertions, deletions, or changes are mostly the same, and a diff
// between the two frames (see `SectionedDiff.h`) copies them. If
// `fixedSectionSizes` are given, these sections are split further (each of
// their boundaries is also a boundary of the result), which is useful to align
// the sections with the natural parts of the data. The `reusableBase` is used
// as in `compressSectioned`; it should have been compressed with the same
// `options`, otherwise its units cannot be reused. Return an error if the
// `options` are invalid, if the `fixedSectionSizes` do not add up to
// `data.size()`, or if ZSTD fails to compress.
Expected<std::vector<char>> compressWithAutomaticSections(
    ConstBytes data, const ChunkingOptions& options, int compressionLevel,
    const SectionedFrame* reusableBase = nullptr,
    Span<const uint64_t> fixedSectionSizes = {});

// Same as above, but each of the `fixedSections` is either split further or
// kept as a single section (see `FixedSection` in `Chunking.h`). For example, a
// large dictionary that only changes as a whole can be kept as a single
// section, while the payload after it is split into automatic sections.
Expected<std::vector<char>> compressWithAutomaticSections(
    ConstBytes data, const ChunkingOptions& options, int compressionLevel,
    const SectionedFrame* reusableBase, Span<const FixedSection> fixedSections);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_SECTIONEDFRAME_H
