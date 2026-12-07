// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/SectionedDiff.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

#include "sectioned_zstd/PatchFrom.h"
#include "sectioned_zstd/SectionedFrame.h"
#include "sectioned_zstd/detail/LittleEndian.h"

namespace sectioned_zstd {

namespace {

using detail::appendLittleEndian;

// The format of a diff (see `docs/format.md`, all integers little endian):
//   8 bytes   the magic bytes `SZSTDIFF`
//   2 bytes   the format version
//   4 bytes   the ZSTD compression level of the target (signed)
//   32 bytes  the fingerprint of the base (see `fingerprintOfSections`)
//   8 bytes   the number of entries
//   the entries, each of which produces one or more consecutive sections of
//   the target, in order:
//     1 byte    the kind: 0 for a copy, 1 for a patch
//     a copy (24 more bytes):
//       8 bytes   the index of the first copied section of the base
//       8 bytes   the number of copied (consecutive) sections of the base
//       8 bytes   the total size of the copied sections
//     a patch (32 more bytes, plus 40 bytes per section):
//       8 bytes   the index of the first section of the base in the reference
//       8 bytes   the number of sections of the base in the reference (0 for
//                 no reference)
//       8 bytes   the number of sections of the target in the patch
//       8 bytes   the size of the payload
//       for each section of the target in the patch: its size (8 bytes) and
//       its SHA-256 hash (32 bytes)
//   the payloads of the patches, in the order of the entries
// Version 2 is for targets with entry-independent units (see
// `EntryIndependence.h`). It differs in two ways: each copy consists of
// complete units of the base, which are also complete units of the target,
// and each patch consists of complete units of the target: each of its
// sections has a 41st byte that is 1 iff a unit of the target ends with it
// (in particular, the last section of a patch).
constexpr std::array<char, 8> diffMagic{'S', 'Z', 'S', 'T', 'D', 'I', 'F', 'F'};
constexpr uint64_t diffVersion = 1;
constexpr uint64_t diffVersionEntryIndependent = 2;
constexpr size_t headerSize =
    diffMagic.size() + 2 + 4 + sizeof(ContentHash) + 8;
constexpr size_t copyEntrySize = 1 + 3 * 8;
constexpr size_t patchEntrySize = 1 + 4 * 8;
constexpr size_t patchSectionSize = 8 + sizeof(ContentHash);

// An entry of a diff: a COPY of consecutive sections of the base, or a PATCH
// with the content of consecutive sections of the target, compressed relative
// to the content of consecutive sections of the base (the reference, see
// `PatchFrom.h`).
struct DiffEntry {
  enum class Kind : uint8_t { Copy = 0, Patch = 1 };
  Kind kind_ = Kind::Copy;
  // The copied sections of the base, or the sections of the reference.
  uint64_t firstBaseSection_ = 0;
  uint64_t numBaseSections_ = 0;
  // For a copy: the total size of the copied sections.
  uint64_t copiedSize_ = 0;
  // For a patch: the sections of the target, and the compressed content (a
  // view into the diff when parsed).
  std::vector<SectionInfo> sections_;
  ConstBytes payload_;
  // Only for a patch of version 2: for each of the `sections_`, whether a unit
  // of the target ends with it.
  std::vector<bool> endsUnit_;

  // The number of sections of the target that the entry produces.
  uint64_t numTargetSections() const {
    return kind_ == Kind::Copy ? numBaseSections_ : sections_.size();
  }
};

// The parsed content of a diff.
struct ParsedDiff {
  // The compression level of the target.
  int compressionLevel_ = 0;
  // True iff the diff has version 2 (its target has entry-independent units).
  bool entryIndependent_ = false;
  // The fingerprint of the base.
  ContentHash baseFingerprint_{};
  std::vector<DiffEntry> entries_;
  // The total size and the number of sections of the target.
  uint64_t targetSize_ = 0;
  uint64_t numSections_ = 0;
};

// Return the FINGERPRINT of the sections of a sectioned frame: the SHA-256
// hash of the sizes (8 bytes, little endian) and the hashes of all its
// sections. It identifies the content of the frame and its division into
// sections, which is all that a diff relies on.
ContentHash fingerprintOfSections(const SectionedFrame& frame) {
  std::vector<char> serialized;
  serialized.reserve(frame.numSections() * patchSectionSize);
  for (const auto& section : frame.index().sections_) {
    appendLittleEndian<8>(serialized, section.size_);
    serialized.insert(serialized.end(), section.hash_.begin(),
                      section.hash_.end());
  }
  return hashOfContent(serialized);
}

// Return an error with the `code` and the `message`.
Error makeError(ErrorCode code, std::string message) {
  return Error{std::move(message), code};
}

// Return the error for a truncated diff.
Error truncatedError() {
  return makeError(ErrorCode::InvalidFormat, "The diff is truncated");
}

// Add `value` to `sum` if the result is at most `max`, otherwise return false.
bool addAtMost(uint64_t& sum, uint64_t value, uint64_t max) {
  if (value > max || sum > max - value) {
    return false;
  }
  sum += value;
  return true;
}

// Parse and validate the `diff` (see the format above). Do not throw or
// allocate unbounded memory for any input.
Expected<ParsedDiff> parseDiff(ConstBytes diff, uint64_t maxTargetSize) {
  if (!isSectionedDiff(diff)) {
    return makeError(ErrorCode::InvalidFormat,
                     "The data is not a sectioned diff (wrong magic bytes or "
                     "version)");
  }
  if (diff.size() < headerSize) {
    return truncatedError();
  }
  const bool entryIndependent =
      detail::readLittleEndian<2>(diff.subspan(diffMagic.size())) ==
      diffVersionEntryIndependent;
  const size_t sectionSize = patchSectionSize + (entryIndependent ? 1 : 0);
  detail::ByteReader reader{diff.subspan(diffMagic.size() + 2)};
  uint64_t compressionLevel = 0;
  ConstBytes fingerprint;
  uint64_t numEntries = 0;
  // The size was checked above, so these reads cannot fail.
  SZ_ASSERT(reader.read<4>(compressionLevel) &&
            reader.readBytes(sizeof(ContentHash), fingerprint) &&
            reader.read<8>(numEntries));
  ParsedDiff result;
  result.entryIndependent_ = entryIndependent;
  result.compressionLevel_ =
      static_cast<int32_t>(static_cast<uint32_t>(compressionLevel));
  std::copy(fingerprint.begin(), fingerprint.end(),
            result.baseFingerprint_.begin());
  // Check the number before anything is allocated (it might be huge). A copy
  // is the smallest entry.
  static_assert(copyEntrySize < patchEntrySize);
  if (numEntries > reader.remaining() / copyEntrySize) {
    return truncatedError();
  }
  result.entries_.resize(numEntries);
  std::vector<uint64_t> payloadSizes;
  const Error tooLarge = makeError(
      ErrorCode::LimitExceeded,
      "The target of the diff is larger than the maximum target size of " +
          std::to_string(maxTargetSize) + " bytes");
  for (auto& entry : result.entries_) {
    uint64_t kind = 0;
    if (!reader.read<1>(kind) || !reader.read<8>(entry.firstBaseSection_) ||
        !reader.read<8>(entry.numBaseSections_)) {
      return truncatedError();
    }
    if (kind == 0) {
      entry.kind_ = DiffEntry::Kind::Copy;
      if (!reader.read<8>(entry.copiedSize_)) {
        return truncatedError();
      }
      if (entry.numBaseSections_ == 0) {
        return makeError(ErrorCode::InvalidFormat,
                         "The diff is corrupted: a copy without sections");
      }
      if (!addAtMost(result.targetSize_, entry.copiedSize_, maxTargetSize)) {
        return tooLarge;
      }
    } else if (kind == 1) {
      entry.kind_ = DiffEntry::Kind::Patch;
      uint64_t numSections = 0;
      uint64_t& payloadSize = payloadSizes.emplace_back();
      if (!reader.read<8>(numSections) || !reader.read<8>(payloadSize)) {
        return truncatedError();
      }
      // Check the number before anything is allocated (it might be huge).
      if (numSections > reader.remaining() / sectionSize) {
        return truncatedError();
      }
      if (numSections == 0) {
        return makeError(ErrorCode::InvalidFormat,
                         "The diff is corrupted: a patch without sections");
      }
      entry.sections_.resize(numSections);
      for (auto& section : entry.sections_) {
        ConstBytes hash;
        // The size was checked above, so these reads cannot fail.
        SZ_ASSERT(reader.read<8>(section.size_) &&
                  reader.readBytes(section.hash_.size(), hash));
        std::copy(hash.begin(), hash.end(), section.hash_.begin());
        if (entryIndependent) {
          uint64_t endsUnit = 0;
          SZ_ASSERT(reader.read<1>(endsUnit));
          if (endsUnit > 1) {
            return makeError(ErrorCode::InvalidFormat,
                             "The diff is corrupted: invalid end of a unit");
          }
          entry.endsUnit_.push_back(endsUnit == 1);
        }
        if (!addAtMost(result.targetSize_, section.size_, maxTargetSize)) {
          return tooLarge;
        }
      }
      if (entryIndependent && !entry.endsUnit_.back()) {
        return makeError(ErrorCode::InvalidFormat,
                         "The diff is corrupted: a patch that does not end a "
                         "unit");
      }
    } else {
      return makeError(ErrorCode::InvalidFormat,
                       "The diff is corrupted: invalid kind of an entry");
    }
    // The number of sections is bounded by the size of the diff for patches,
    // but not for copies.
    if (!addAtMost(result.numSections_, entry.numTargetSections(),
                   std::numeric_limits<uint64_t>::max())) {
      return makeError(ErrorCode::InvalidFormat,
                       "The diff is corrupted: too many sections");
    }
  }
  // The payloads follow the entries, check that their sizes add up.
  size_t patchIndex = 0;
  for (auto& entry : result.entries_) {
    if (entry.kind_ == DiffEntry::Kind::Patch &&
        !reader.readBytes(payloadSizes[patchIndex++], entry.payload_)) {
      return truncatedError();
    }
  }
  if (reader.remaining() != 0) {
    return makeError(ErrorCode::InvalidFormat, "The diff has trailing bytes");
  }
  return result;
}

// The decompressed units of a base frame, which are decompressed on demand
// and then kept.
class DecompressedUnits {
 private:
  const SectionedFrame& frame_;
  std::map<size_t, UninitializedBuffer> units_;
  // The storage for references that span more than one unit.
  std::vector<UninitializedBuffer> concatenations_;

 public:
  explicit DecompressedUnits(const SectionedFrame& frame) : frame_{frame} {}

  // Return the content of section `i`, or an error if its unit is corrupted.
  Expected<ConstBytes> section(size_t i) { return sections(i, 1); }

  // Return the content of the `num` sections starting at section `first` (at
  // least one), or an error if one of their units is corrupted. The result
  // stays valid as long as this object exists.
  Expected<ConstBytes> sections(size_t first, size_t num) {
    SZ_ASSERT(num > 0);
    auto firstUnit = unit(first);
    if (!firstUnit.hasValue()) {
      return std::move(firstUnit).error();
    }
    const uint64_t begin = frame_.sectionBegin(first);
    const uint64_t size = frame_.sectionBegin(first + num) - begin;
    // If all sections are in the same unit, return a view of it.
    const size_t u = firstUnit.value().first;
    const uint64_t unitBegin =
        frame_.sectionBegin(frame_.firstSectionOfUnit(u));
    if (first + num <= frame_.firstSectionOfUnit(u + 1)) {
      return ConstBytes{*firstUnit.value().second}.subspan(begin - unitBegin,
                                                           size);
    }
    // Otherwise, concatenate the sections unit by unit.
    UninitializedBuffer concatenation;
    concatenation.reserve(size);
    for (size_t i = first; i < first + num;) {
      auto current = unit(i);
      if (!current.hasValue()) {
        return std::move(current).error();
      }
      const size_t currentUnit = current.value().first;
      const size_t end =
          std::min(first + num, frame_.firstSectionOfUnit(currentUnit + 1));
      const uint64_t offset =
          frame_.sectionBegin(i) -
          frame_.sectionBegin(frame_.firstSectionOfUnit(currentUnit));
      auto part = ConstBytes{*current.value().second}.subspan(
          offset, frame_.sectionBegin(end) - frame_.sectionBegin(i));
      concatenation.insert(concatenation.end(), part.begin(), part.end());
      i = end;
    }
    concatenations_.push_back(std::move(concatenation));
    return ConstBytes{concatenations_.back()};
  }

 private:
  // Return the index and the content of the unit that contains section `i`,
  // or an error if the unit is corrupted.
  Expected<std::pair<size_t, const UninitializedBuffer*>> unit(size_t i) {
    auto u = frame_.unitOfSection(i);
    if (!u.hasValue()) {
      return std::move(u).error();
    }
    auto it = units_.find(u.value());
    if (it == units_.end()) {
      auto content = frame_.decompressUnit(u.value());
      if (!content.hasValue()) {
        return std::move(content).error();
      }
      it = units_.emplace(u.value(), std::move(content).value()).first;
    }
    return std::pair<size_t, const UninitializedBuffer*>{u.value(),
                                                         &it->second};
  }
};

// Return the error for a diff that does not belong to the base.
Error wrongBaseError(const std::string& reason) {
  return makeError(
      ErrorCode::WrongBase,
      "The diff does not belong to the given base (" + reason + ")");
}

// Check that the `diff` belongs to the `base` (via the fingerprint), and that
// its entries refer to existing sections of the `base`. Return an error
// otherwise.
Expected<void> checkBase(const ParsedDiff& diff, const SectionedFrame& base) {
  if (fingerprintOfSections(base) != diff.baseFingerprint_) {
    return wrongBaseError("the fingerprint of the base is different");
  }
  // The diff belongs to the base, so wrong indices mean that it is corrupted.
  for (const auto& entry : diff.entries_) {
    if (entry.firstBaseSection_ > base.numSections() ||
        entry.numBaseSections_ > base.numSections() - entry.firstBaseSection_ ||
        (entry.kind_ == DiffEntry::Kind::Copy &&
         base.sectionBegin(entry.firstBaseSection_ + entry.numBaseSections_) -
                 base.sectionBegin(entry.firstBaseSection_) !=
             entry.copiedSize_)) {
      return makeError(ErrorCode::InvalidFormat,
                       "The diff is corrupted: it refers to sections that "
                       "the base does not have");
    }
    if (diff.entryIndependent_ && entry.kind_ == DiffEntry::Kind::Copy) {
      const size_t end = entry.firstBaseSection_ + entry.numBaseSections_;
      const size_t firstUnit =
          base.unitOfSection(entry.firstBaseSection_).value();
      const size_t lastUnit = base.unitOfSection(end - 1).value();
      if (!base.index().entryIndependent_ ||
          base.firstSectionOfUnit(firstUnit) != entry.firstBaseSection_ ||
          base.firstSectionOfUnit(lastUnit + 1) != end) {
        return makeError(ErrorCode::InvalidFormat,
                         "The diff is corrupted: it copies sections that are "
                         "not complete entry-independent units of the base");
      }
    }
  }
  return {};
}

// Return the error for a base whose units cannot be decompressed.
Error corruptedBaseError(const Error& cause) {
  return makeError(ErrorCode::InvalidFormat,
                   "The base is corrupted: " + cause.message_);
}

// Append the sections `[first, end)` of the `base` to the `builder` (see
// `applyDiff`): the complete units among them are copied, the other sections
// are decompressed and compressed again. If `isEndOfTarget` is true, then
// these are the last sections of the target (so the last unit may be copied
// even if it does not end in the start state).
Expected<void> appendCopiedSections(SectionedFrameBuilder& builder,
                                    const SectionedFrame& base,
                                    DecompressedUnits& baseUnits, size_t first,
                                    size_t end, bool isEndOfTarget) {
  for (size_t i = first; i < end;) {
    // The indices were checked by `checkBase`.
    const size_t u = base.unitOfSection(i).value();
    const size_t unitEnd = base.firstSectionOfUnit(u + 1);
    if (base.firstSectionOfUnit(u) == i && unitEnd <= end &&
        (base.unit(u).endsInStartState_ || (isEndOfTarget && unitEnd == end))) {
      if (auto copied = builder.copyUnit(base, u); !copied.hasValue()) {
        return std::move(copied).error();
      }
      i = unitEnd;
      continue;
    }
    auto content = baseUnits.section(i);
    if (!content.hasValue()) {
      return corruptedBaseError(content.error());
    }
    if (hashOfContent(content.value()) != base.section(i).hash_) {
      return makeError(ErrorCode::InvalidFormat,
                       "The base is corrupted: a section does not match the "
                       "hash in its index");
    }
    if (auto added = builder.addSection(content.value(), base.section(i).hash_);
        !added.hasValue()) {
      return std::move(added).error();
    }
    ++i;
  }
  return {};
}

// Apply the parsed `diff` to the `base` (see `applyDiff`), which has already
// been checked by `checkBase`.
Expected<std::vector<char>> applyParsedDiff(const ParsedDiff& diff,
                                            const SectionedFrame& base) {
  SectionedFrameBuilder builder{diff.compressionLevel_, diff.entryIndependent_};
  // The target is typically about as large as the base.
  builder.reserve(base.compressedSize() + base.compressedSize() / 8);
  DecompressedUnits baseUnits{base};
  // The decompressed patches, which have to stay alive until the builder is
  // finished (the builder only keeps views of them).
  std::vector<UninitializedBuffer> patchedContents;
  for (size_t e = 0; e < diff.entries_.size(); ++e) {
    const auto& entry = diff.entries_[e];
    if (entry.kind_ == DiffEntry::Kind::Copy && diff.entryIndependent_) {
      // The copy consists of complete units (checked by `checkBase`).
      const size_t end = entry.firstBaseSection_ + entry.numBaseSections_;
      for (size_t i = entry.firstBaseSection_; i < end;) {
        const size_t u = base.unitOfSection(i).value();
        if (auto copied = builder.copyUnit(base, u); !copied.hasValue()) {
          return std::move(copied).error();
        }
        i = base.firstSectionOfUnit(u + 1);
      }
      continue;
    }
    if (entry.kind_ == DiffEntry::Kind::Copy) {
      auto copied = appendCopiedSections(
          builder, base, baseUnits, entry.firstBaseSection_,
          entry.firstBaseSection_ + entry.numBaseSections_,
          e + 1 == diff.entries_.size());
      if (!copied.hasValue()) {
        return std::move(copied).error();
      }
      continue;
    }
    // A patch, relative to its reference in the base (if any).
    ConstBytes reference;
    if (entry.numBaseSections_ > 0) {
      auto content =
          baseUnits.sections(entry.firstBaseSection_, entry.numBaseSections_);
      if (!content.hasValue()) {
        return corruptedBaseError(content.error());
      }
      reference = content.value();
    }
    uint64_t size = 0;
    for (const auto& section : entry.sections_) {
      size += section.size_;
    }
    auto& target = patchedContents.emplace_back(size);
    auto decompressed =
        decompressWithReference(reference, entry.payload_, target);
    const Error patchError = makeError(
        ErrorCode::InvalidFormat,
        "A patch of the diff cannot be decompressed or has the wrong hash "
        "(the diff is corrupted)");
    if (!decompressed.hasValue() || decompressed.value() != size) {
      return patchError;
    }
    uint64_t offset = 0;
    for (size_t k = 0; k < entry.sections_.size(); ++k) {
      const auto& section = entry.sections_[k];
      auto content = ConstBytes{target}.subspan(offset, section.size_);
      offset += section.size_;
      if (hashOfContent(content) != section.hash_) {
        return patchError;
      }
      if (auto added = builder.addSection(content, section.hash_);
          !added.hasValue()) {
        return std::move(added).error();
      }
      if (diff.entryIndependent_ && entry.endsUnit_[k]) {
        if (auto ended = builder.endUnit(); !ended.hasValue()) {
          return std::move(ended).error();
        }
      }
    }
  }
  return std::move(builder).finish();
}

// Return the index of the section of the `frame` that contains the
// (decompressed) `offset`, which must be less than the size of the content.
size_t sectionAtOffset(const SectionedFrame& frame, uint64_t offset) {
  size_t low = 0;
  size_t high = frame.numSections();
  // Invariant: `sectionBegin(low) <= offset < sectionBegin(high)`.
  while (high - low > 1) {
    const size_t middle = low + (high - low) / 2;
    if (frame.sectionBegin(middle) <= offset) {
      low = middle;
    } else {
      high = middle;
    }
  }
  return low;
}

// Return the reference (a range of sections of the `base`) for the patch with
// the target sections `[first, end)`, which is a part of a run of changed
// sections `[runFirst, runEnd)` of the `target`. The sections of the base
// between the copies before and after the run (the "gap") are where the
// content of the run most likely comes from. If the gap has as many sections
// as the run (the sections were modified, but not split or merged), the
// corresponding sections of the gap are used. Otherwise, the whole gap is
// used, or if it is larger than `maxReferenceSize`, the part of the gap at the
// same relative position as the patch in the run, extended by the size of the
// patch on both sides.
std::pair<uint64_t, uint64_t> referenceOfPatch(
    uint64_t maxReferenceSize, const SectionedFrame& base,
    const SectionedFrame& target,
    const std::vector<std::optional<size_t>>& copies, size_t runFirst,
    size_t runEnd, size_t first, size_t end) {
  // The gap is the sections of the base after the copy before the run and
  // before the copy after the run. If the sections were reordered (or there
  // are no copies around the run), use the sections at the same positions as
  // the run instead.
  uint64_t gapFirst = runFirst > 0 ? copies[runFirst - 1].value() + 1 : 0;
  uint64_t gapEnd =
      runEnd < copies.size() ? copies[runEnd].value() : base.numSections();
  if (gapFirst > gapEnd) {
    gapFirst = std::min<uint64_t>(runFirst, base.numSections());
    gapEnd = std::min<uint64_t>(runEnd, base.numSections());
  }
  if (gapEnd - gapFirst == runEnd - runFirst) {
    return {gapFirst + (first - runFirst), end - first};
  }
  const uint64_t gapBegin = base.sectionBegin(gapFirst);
  const uint64_t gapSize = base.sectionBegin(gapEnd) - gapBegin;
  if (gapSize <= maxReferenceSize) {
    return {gapFirst, gapEnd - gapFirst};
  }
  const uint64_t runBegin = target.sectionBegin(runFirst);
  if (target.sectionBegin(runEnd) == runBegin) {
    // The run is empty, so it needs no reference.
    return {gapFirst, 0};
  }
  // The relative position of the patch in the run, mapped to the gap.
  const double runSize =
      static_cast<double>(target.sectionBegin(runEnd) - runBegin);
  const uint64_t patchBegin = target.sectionBegin(first) - runBegin;
  const uint64_t patchSize =
      target.sectionBegin(end) - target.sectionBegin(first);
  auto mapToGap = [gapSize, runSize](double offset) {
    return static_cast<uint64_t>(static_cast<double>(gapSize) * offset /
                                 runSize);
  };
  const uint64_t margin = std::min(patchSize, maxReferenceSize / 4);
  const uint64_t center = mapToGap(static_cast<double>(patchBegin) +
                                   0.5 * static_cast<double>(patchSize));
  const uint64_t halfSize =
      std::min(patchSize / 2 + margin, maxReferenceSize / 2);
  const uint64_t low = center > halfSize ? center - halfSize : 0;
  const uint64_t high = std::min(gapSize, center + halfSize);
  const size_t referenceFirst = sectionAtOffset(base, gapBegin + low);
  const size_t referenceEnd =
      high == gapSize ? gapEnd : sectionAtOffset(base, gapBegin + high) + 1;
  return {referenceFirst, referenceEnd - referenceFirst};
}

// Return the entries of a diff of version 2 (see above) from the `base` to the
// `target`, which has entry-independent units. The `copies` are the sections
// of the base with the same content as the sections of the target (see
// `computeDiff`). A unit of the target is copied iff the base has a unit with
// the same sections (which requires that the base has entry-independent units
// as well). The other units are patched, in patches of complete units of at
// most `options.maxPatchSize_` bytes (or single larger units).
std::vector<DiffEntry> entriesOfEntryIndependentTarget(
    const DiffOptions& options, const SectionedFrame& base,
    const SectionedFrame& target,
    const std::vector<std::optional<size_t>>& copies) {
  // The units of the base by their first section.
  std::map<std::pair<uint64_t, ContentHash>, std::vector<size_t>> baseUnits;
  if (base.index().entryIndependent_) {
    for (size_t u = 0; u < base.numUnits(); ++u) {
      if (base.unit(u).numSections_ > 0) {
        const auto& first = base.section(base.firstSectionOfUnit(u));
        baseUnits[{first.size_, first.hash_}].push_back(u);
      }
    }
  }
  // Return the unit of the base with the same sections as unit `u` of the
  // target, if any. Prefer `preferred` (the unit after the previously copied
  // one).
  auto copyOfUnit =
      [&base, &target, &baseUnits](
          size_t u, std::optional<size_t> preferred) -> std::optional<size_t> {
    const size_t first = target.firstSectionOfUnit(u);
    const size_t num = target.unit(u).numSections_;
    if (num == 0) {
      return std::nullopt;
    }
    auto isSame = [&](size_t b) {
      if (b >= base.numUnits() || base.unit(b).numSections_ != num) {
        return false;
      }
      const size_t baseFirst = base.firstSectionOfUnit(b);
      for (size_t k = 0; k < num; ++k) {
        if (base.section(baseFirst + k) != target.section(first + k)) {
          return false;
        }
      }
      return true;
    };
    if (preferred.has_value() && isSame(preferred.value())) {
      return preferred;
    }
    const auto& section = target.section(first);
    auto candidates = baseUnits.find({section.size_, section.hash_});
    if (candidates != baseUnits.end()) {
      for (size_t b : candidates->second) {
        if (isSame(b)) {
          return b;
        }
      }
    }
    return std::nullopt;
  };
  const size_t numUnits = target.numUnits();
  std::vector<std::optional<size_t>> unitCopies(numUnits);
  // The `copies` of the sections, but only those of the copied units (which
  // is what `referenceOfPatch` expects around a run of patched units).
  std::vector<std::optional<size_t>> sectionCopies(copies.size());
  for (size_t u = 0; u < numUnits; ++u) {
    std::optional<size_t> preferred;
    if (u > 0 && unitCopies[u - 1].has_value()) {
      preferred = unitCopies[u - 1].value() + 1;
    }
    unitCopies[u] = copyOfUnit(u, preferred);
    if (unitCopies[u].has_value()) {
      const size_t first = target.firstSectionOfUnit(u);
      const size_t baseFirst = base.firstSectionOfUnit(unitCopies[u].value());
      for (size_t k = 0; k < target.unit(u).numSections_; ++k) {
        sectionCopies[first + k] = baseFirst + k;
      }
    }
  }
  std::vector<DiffEntry> entries;
  for (size_t u = 0; u < numUnits;) {
    const size_t first = target.firstSectionOfUnit(u);
    if (target.unit(u).numSections_ == 0) {
      // Only the empty unit of an empty frame, which needs no entry.
      ++u;
      continue;
    }
    if (unitCopies[u].has_value()) {
      size_t end = u + 1;
      while (end < numUnits && unitCopies[end].has_value() &&
             unitCopies[end].value() == unitCopies[end - 1].value() + 1) {
        ++end;
      }
      DiffEntry copy;
      copy.firstBaseSection_ = base.firstSectionOfUnit(unitCopies[u].value());
      copy.numBaseSections_ = target.firstSectionOfUnit(end) - first;
      copy.copiedSize_ = target.sectionBegin(target.firstSectionOfUnit(end)) -
                         target.sectionBegin(first);
      entries.push_back(std::move(copy));
      u = end;
      continue;
    }
    size_t runEnd = u;
    while (runEnd < numUnits && !unitCopies[runEnd].has_value()) {
      ++runEnd;
    }
    const size_t runFirstSection = first;
    const size_t runEndSection = target.firstSectionOfUnit(runEnd);
    for (size_t patchFirst = u; patchFirst < runEnd;) {
      size_t patchEnd = patchFirst + 1;
      const uint64_t patchBegin =
          target.sectionBegin(target.firstSectionOfUnit(patchFirst));
      while (patchEnd < runEnd &&
             target.sectionBegin(target.firstSectionOfUnit(patchEnd + 1)) -
                     patchBegin <=
                 options.maxPatchSize_) {
        ++patchEnd;
      }
      const size_t firstSection = target.firstSectionOfUnit(patchFirst);
      const size_t endSection = target.firstSectionOfUnit(patchEnd);
      DiffEntry patch;
      patch.kind_ = DiffEntry::Kind::Patch;
      std::tie(patch.firstBaseSection_, patch.numBaseSections_) =
          referenceOfPatch(options.maxReferenceSize_, base, target,
                           sectionCopies, runFirstSection, runEndSection,
                           firstSection, endSection);
      for (size_t k = patchFirst; k < patchEnd; ++k) {
        const size_t unitFirst = target.firstSectionOfUnit(k);
        for (size_t i = unitFirst; i < target.firstSectionOfUnit(k + 1); ++i) {
          patch.sections_.push_back(target.section(i));
          patch.endsUnit_.push_back(i + 1 == target.firstSectionOfUnit(k + 1));
        }
      }
      entries.push_back(std::move(patch));
      patchFirst = patchEnd;
    }
    u = runEnd;
  }
  return entries;
}

}  // namespace

// _____________________________________________________________________________
bool isSectionedDiff(ConstBytes diff) {
  return diff.size() >= diffMagic.size() + 2 &&
         std::equal(diffMagic.begin(), diffMagic.end(), diff.begin()) &&
         (detail::readLittleEndian<2>(diff.subspan(diffMagic.size())) ==
              diffVersion ||
          detail::readLittleEndian<2>(diff.subspan(diffMagic.size())) ==
              diffVersionEntryIndependent);
}

// _____________________________________________________________________________
Expected<std::vector<char>> computeDiff(ConstBytes compressedBase,
                                        ConstBytes compressedTarget,
                                        int patchCompressionLevel) {
  DiffOptions options;
  options.patchCompressionLevel_ = patchCompressionLevel;
  return computeDiff(compressedBase, compressedTarget, options);
}

// _____________________________________________________________________________
Expected<std::vector<char>> computeDiff(ConstBytes compressedBase,
                                        ConstBytes compressedTarget,
                                        const DiffOptions& options) {
  auto base = SectionedFrame::readSectionedOrOrdinary(compressedBase);
  if (!base.hasValue()) {
    return makeError(ErrorCode::InvalidArgument,
                     "The base is neither a valid sectioned frame nor a valid "
                     "ordinary ZSTD frame: " +
                         base.error().message_);
  }
  auto target = SectionedFrame::read(compressedTarget);
  if (!target.hasValue()) {
    return makeError(ErrorCode::InvalidArgument,
                     "The target is not a valid sectioned frame: " +
                         target.error().message_);
  }
  // The first section of the base with a given content.
  std::map<std::pair<uint64_t, ContentHash>, size_t> baseSections;
  for (size_t i = base->numSections(); i-- > 0;) {
    baseSections[{base->section(i).size_, base->section(i).hash_}] = i;
  }
  // For each section of the target, the section of the base with the same
  // content, if any. Prefer the section that follows the previously copied
  // section, and then the section at the same position, such that runs of
  // consecutive sections (and complete units) of the base are copied.
  const size_t numSections = target->numSections();
  std::vector<std::optional<size_t>> copies(numSections);
  for (size_t i = 0; i < numSections; ++i) {
    const auto& section = target->section(i);
    std::optional<size_t> candidates[] = {
        i > 0 && copies[i - 1].has_value()
            ? std::optional{copies[i - 1].value() + 1}
            : std::nullopt,
        std::optional{i}};
    for (auto candidate : candidates) {
      if (candidate.has_value() && candidate.value() < base->numSections() &&
          base->section(candidate.value()) == section) {
        copies[i] = candidate;
        break;
      }
    }
    if (!copies[i].has_value()) {
      auto it = baseSections.find({section.size_, section.hash_});
      if (it != baseSections.end()) {
        copies[i] = it->second;
      }
    }
  }

  // The entries: each run of copies of consecutive sections of the base is a
  // copy, and each maximal run of changed sections is split into patches of
  // at most `options.maxPatchSize_` bytes (or single larger sections).
  const bool entryIndependent = target->index().entryIndependent_;
  std::vector<DiffEntry> entries;
  if (entryIndependent) {
    entries = entriesOfEntryIndependentTarget(options, base.value(),
                                              target.value(), copies);
  }
  for (size_t i = 0; !entryIndependent && i < numSections;) {
    if (copies[i].has_value()) {
      size_t end = i + 1;
      while (end < numSections && copies[end].has_value() &&
             copies[end].value() == copies[end - 1].value() + 1) {
        ++end;
      }
      DiffEntry copy;
      copy.firstBaseSection_ = copies[i].value();
      copy.numBaseSections_ = end - i;
      copy.copiedSize_ = target->sectionBegin(end) - target->sectionBegin(i);
      entries.push_back(std::move(copy));
      i = end;
      continue;
    }
    size_t runEnd = i;
    while (runEnd < numSections && !copies[runEnd].has_value()) {
      ++runEnd;
    }
    for (size_t first = i; first < runEnd;) {
      size_t end = first + 1;
      while (end < runEnd &&
             target->sectionBegin(end + 1) - target->sectionBegin(first) <=
                 options.maxPatchSize_) {
        ++end;
      }
      DiffEntry patch;
      patch.kind_ = DiffEntry::Kind::Patch;
      std::tie(patch.firstBaseSection_, patch.numBaseSections_) =
          referenceOfPatch(options.maxReferenceSize_, base.value(),
                           target.value(), copies, i, runEnd, first, end);
      for (size_t k = first; k < end; ++k) {
        patch.sections_.push_back(target->section(k));
      }
      entries.push_back(std::move(patch));
      first = end;
    }
    i = runEnd;
  }

  // Compute the payloads of the patches. Only the units that are needed are
  // decompressed (of the target: the patched sections, of the base: the
  // references).
  DecompressedUnits baseUnits{base.value()};
  DecompressedUnits targetUnits{target.value()};
  std::vector<std::vector<char>> payloads;
  size_t targetSection = 0;
  for (const auto& entry : entries) {
    const size_t numTargetSections = entry.numTargetSections();
    targetSection += numTargetSections;
    if (entry.kind_ == DiffEntry::Kind::Copy) {
      continue;
    }
    ConstBytes reference;
    if (entry.numBaseSections_ > 0) {
      auto content =
          baseUnits.sections(entry.firstBaseSection_, entry.numBaseSections_);
      if (!content.hasValue()) {
        return std::move(content).error();
      }
      reference = content.value();
    }
    auto content = targetUnits.sections(targetSection - numTargetSections,
                                        numTargetSections);
    if (!content.hasValue()) {
      return std::move(content).error();
    }
    auto payload = compressWithReference(reference, content.value(),
                                         options.patchCompressionLevel_);
    if (!payload.hasValue()) {
      return std::move(payload).error();
    }
    payloads.push_back(std::move(payload).value());
  }

  std::vector<char> result{diffMagic.begin(), diffMagic.end()};
  appendLittleEndian<2>(
      result, entryIndependent ? diffVersionEntryIndependent : diffVersion);
  appendLittleEndian<4>(
      result, static_cast<uint32_t>(target->index().compressionLevel_));
  const auto fingerprint = fingerprintOfSections(base.value());
  result.insert(result.end(), fingerprint.begin(), fingerprint.end());
  appendLittleEndian<8>(result, entries.size());
  size_t patchIndex = 0;
  for (const auto& entry : entries) {
    appendLittleEndian<1>(result, static_cast<uint8_t>(entry.kind_));
    appendLittleEndian<8>(result, entry.firstBaseSection_);
    appendLittleEndian<8>(result, entry.numBaseSections_);
    if (entry.kind_ == DiffEntry::Kind::Copy) {
      appendLittleEndian<8>(result, entry.copiedSize_);
      continue;
    }
    appendLittleEndian<8>(result, entry.sections_.size());
    appendLittleEndian<8>(result, payloads[patchIndex++].size());
    for (size_t k = 0; k < entry.sections_.size(); ++k) {
      const auto& section = entry.sections_[k];
      appendLittleEndian<8>(result, section.size_);
      result.insert(result.end(), section.hash_.begin(), section.hash_.end());
      if (entryIndependent) {
        appendLittleEndian<1>(result, entry.endsUnit_[k] ? 1 : 0);
      }
    }
  }
  for (const auto& payload : payloads) {
    result.insert(result.end(), payload.begin(), payload.end());
  }
  return result;
}

// _____________________________________________________________________________
Expected<std::vector<char>> applyDiff(ConstBytes compressedBase,
                                      ConstBytes diff, uint64_t maxTargetSize) {
  auto parsed = parseDiff(diff, maxTargetSize);
  if (!parsed.hasValue()) {
    return std::move(parsed).error();
  }
  auto base = SectionedFrame::readSectionedOrOrdinary(compressedBase);
  if (!base.hasValue()) {
    return makeError(ErrorCode::WrongBase,
                     "A sectioned diff can only be applied to a sectioned "
                     "frame or an ordinary ZSTD frame, but the given base is "
                     "neither (or corrupted): " +
                         base.error().message_);
  }
  if (auto checked = checkBase(parsed.value(), base.value());
      !checked.hasValue()) {
    return std::move(checked).error();
  }
  return applyParsedDiff(parsed.value(), base.value());
}

// _____________________________________________________________________________
Expected<DiffSummary> describeDiff(ConstBytes diff) {
  auto parsed = parseDiff(diff, std::numeric_limits<uint64_t>::max());
  if (!parsed.hasValue()) {
    return std::move(parsed).error();
  }
  DiffSummary summary;
  summary.diffSize_ = diff.size();
  summary.targetSize_ = parsed->targetSize_;
  summary.numSections_ = parsed->numSections_;
  for (const auto& entry : parsed->entries_) {
    if (entry.kind_ == DiffEntry::Kind::Copy) {
      summary.numCopiedSections_ += entry.numBaseSections_;
      summary.copiedBytes_ += entry.copiedSize_;
    } else {
      ++summary.numPatches_;
      summary.patchBytes_ += entry.payload_.size();
    }
  }
  return summary;
}

// _____________________________________________________________________________
Expected<DiffApplicationCost> costOfApplyingDiff(ConstBytes compressedBase,
                                                 ConstBytes diff) {
  auto parsed = parseDiff(diff, std::numeric_limits<uint64_t>::max());
  if (!parsed.hasValue()) {
    return std::move(parsed).error();
  }
  auto base = SectionedFrame::readSectionedOrOrdinary(compressedBase);
  if (!base.hasValue()) {
    return makeError(ErrorCode::WrongBase,
                     "The base is neither a valid sectioned frame nor a valid "
                     "ordinary ZSTD frame: " +
                         base.error().message_);
  }
  if (auto checked = checkBase(parsed.value(), base.value());
      !checked.hasValue()) {
    return std::move(checked).error();
  }
  const SectionedFrame& frame = base.value();
  DiffApplicationCost cost;
  cost.baseSize_ = frame.sectionBegin(frame.numSections());
  cost.targetSize_ = parsed->targetSize_;
  std::set<size_t> decompressedUnits;
  // Mark the units of the sections `[first, end)` of the base as decompressed.
  auto decompress = [&frame, &decompressedUnits](size_t first, size_t end) {
    for (size_t i = first; i < end;) {
      const size_t u = frame.unitOfSection(i).value();
      decompressedUnits.insert(u);
      i = frame.firstSectionOfUnit(u + 1);
    }
  };
  const auto& entries = parsed->entries_;
  for (size_t e = 0; e < entries.size(); ++e) {
    const auto& entry = entries[e];
    const size_t first = entry.firstBaseSection_;
    const size_t end = first + entry.numBaseSections_;
    if (entry.kind_ == DiffEntry::Kind::Patch) {
      decompress(first, end);
      for (const auto& section : entry.sections_) {
        cost.compressedTargetBytes_ += section.size_;
      }
      continue;
    }
    if (parsed->entryIndependent_) {
      cost.copiedTargetBytes_ += entry.copiedSize_;
      continue;
    }
    // The same decisions as in `appendCopiedSections`.
    const bool isEndOfTarget = e + 1 == entries.size();
    for (size_t i = first; i < end;) {
      const size_t u = frame.unitOfSection(i).value();
      const size_t unitEnd = frame.firstSectionOfUnit(u + 1);
      if (frame.firstSectionOfUnit(u) == i && unitEnd <= end &&
          (frame.unit(u).endsInStartState_ ||
           (isEndOfTarget && unitEnd == end))) {
        cost.copiedTargetBytes_ +=
            frame.sectionBegin(unitEnd) - frame.sectionBegin(i);
        i = unitEnd;
        continue;
      }
      decompress(i, i + 1);
      cost.compressedTargetBytes_ += frame.section(i).size_;
      ++i;
    }
  }
  for (size_t u : decompressedUnits) {
    cost.decompressedBaseBytes_ +=
        frame.sectionBegin(frame.firstSectionOfUnit(u + 1)) -
        frame.sectionBegin(frame.firstSectionOfUnit(u));
  }
  return cost;
}

// _____________________________________________________________________________
std::string DiffApplicationCost::toString() const {
  auto percent = [](uint64_t part, uint64_t whole) {
    return std::to_string(whole == 0 ? 0 : (part * 1000 / whole + 5) / 10) +
           " %";
  };
  return "Applying the diff decompresses " +
         std::to_string(decompressedBaseBytes_) + " of " +
         std::to_string(baseSize_) + " bytes of the base (" +
         percent(decompressedBaseBytes_, baseSize_) + "), compresses " +
         std::to_string(compressedTargetBytes_) + " and copies " +
         std::to_string(copiedTargetBytes_) + " of " +
         std::to_string(targetSize_) + " bytes of the target (" +
         percent(compressedTargetBytes_, targetSize_) + " compressed)";
}

// _____________________________________________________________________________
std::string DiffSummary::toString() const {
  return "Sectioned diff of " + std::to_string(diffSize_) +
         " bytes: target of " + std::to_string(targetSize_) +
         " bytes (decompressed) in " + std::to_string(numSections_) +
         " sections, " + std::to_string(numCopiedSections_) + " of which (" +
         std::to_string(copiedBytes_) + " bytes) are copied from the base, " +
         std::to_string(numSections_ - numCopiedSections_) + " are patched (" +
         std::to_string(numPatches_) + " patches, " +
         std::to_string(patchBytes_) + " bytes)";
}

}  // namespace sectioned_zstd
