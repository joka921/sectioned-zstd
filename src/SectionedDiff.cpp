// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/SectionedDiff.h"

#include <array>
#include <map>
#include <optional>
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
//   8 bytes   the number of sections of the target
//   for each section of the target (57 bytes each):
//     8 bytes   the size of the section
//     32 bytes  the SHA-256 hash of the section
//     1 byte    the kind: 0 for a copy, 1 for a patch
//     8 bytes   the index of the copied section in the base, or the index of
//               the reference section for a patch (`noReference` for none)
//     8 bytes   the size of the payload (0 for a copy)
//   the payloads of the patches, in the order of the sections
constexpr std::array<char, 8> diffMagic{'S', 'Z', 'S', 'T', 'D', 'I', 'F', 'F'};
constexpr uint64_t diffVersion = 1;
constexpr size_t headerSize = diffMagic.size() + 2 + 4 + 8;
constexpr size_t entrySize = 8 + sizeof(ContentHash) + 1 + 8 + 8;

// The reference of a patch whose section is compressed without a reference.
constexpr uint64_t noReference = std::numeric_limits<uint64_t>::max();

// Where the content of a section of the target comes from.
struct SectionSource {
  enum class Kind : uint8_t { Copy = 0, Patch = 1 };
  Kind kind_ = Kind::Copy;
  // The copied section of the base, or the reference of a patch.
  uint64_t baseSection_ = noReference;
  // The size of the patch (0 for a copy).
  uint64_t payloadSize_ = 0;
};

// The parsed content of a diff.
struct ParsedDiff {
  // The compression level of the target.
  int compressionLevel_ = 0;
  // The sections of the target and where they come from.
  std::vector<SectionInfo> sections_;
  std::vector<SectionSource> sources_;
  // The payload of each section (empty for copies), views into the diff.
  std::vector<ConstBytes> payloads_;
  // The total size of the target.
  uint64_t targetSize_ = 0;
};

// Return an error with the `code` and the `message`.
Error makeError(ErrorCode code, std::string message) {
  return Error{std::move(message), code};
}

// Parse and validate the `diff` (see the format above). Do not throw for any
// input.
Expected<ParsedDiff> parseDiff(ConstBytes diff, uint64_t maxTargetSize) {
  if (!isSectionedDiff(diff)) {
    return makeError(ErrorCode::InvalidFormat,
                     "The data is not a sectioned diff (wrong magic bytes or "
                     "version)");
  }
  if (diff.size() < headerSize) {
    return makeError(ErrorCode::InvalidFormat, "The diff is truncated");
  }
  detail::ByteReader reader{diff.subspan(diffMagic.size() + 2)};
  uint64_t compressionLevel = 0;
  uint64_t numSections = 0;
  // The size was checked above, so these reads cannot fail.
  SZ_ASSERT(reader.read<4>(compressionLevel) && reader.read<8>(numSections));
  ParsedDiff result;
  result.compressionLevel_ =
      static_cast<int32_t>(static_cast<uint32_t>(compressionLevel));
  // Check the number before anything is allocated (it might be huge).
  if (numSections > reader.remaining() / entrySize) {
    return makeError(ErrorCode::InvalidFormat, "The diff is truncated");
  }
  result.sections_.resize(numSections);
  result.sources_.resize(numSections);
  for (size_t i = 0; i < numSections; ++i) {
    auto& section = result.sections_[i];
    auto& source = result.sources_[i];
    ConstBytes hash;
    uint64_t kind = 0;
    // The size was checked above, so these reads cannot fail.
    SZ_ASSERT(reader.read<8>(section.size_) &&
              reader.readBytes(section.hash_.size(), hash) &&
              reader.read<1>(kind) && reader.read<8>(source.baseSection_) &&
              reader.read<8>(source.payloadSize_));
    std::copy(hash.begin(), hash.end(), section.hash_.begin());
    if (kind > 1) {
      return makeError(ErrorCode::InvalidFormat,
                       "The diff is corrupted: invalid kind of a section");
    }
    source.kind_ = static_cast<SectionSource::Kind>(kind);
  }
  // The payloads follow the entries, check that their sizes add up.
  for (size_t i = 0; i < numSections; ++i) {
    const auto& source = result.sources_[i];
    ConstBytes payload;
    if (!reader.readBytes(source.payloadSize_, payload) ||
        (source.kind_ == SectionSource::Kind::Copy &&
         source.payloadSize_ != 0)) {
      return makeError(ErrorCode::InvalidFormat,
                       "The diff is truncated or corrupted");
    }
    result.payloads_.push_back(payload);
    if (result.sections_[i].size_ > maxTargetSize - result.targetSize_) {
      return makeError(ErrorCode::LimitExceeded,
                       "The target of the diff is larger than the maximum "
                       "target size of " +
                           std::to_string(maxTargetSize) + " bytes");
    }
    result.targetSize_ += result.sections_[i].size_;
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

 public:
  explicit DecompressedUnits(const SectionedFrame& frame) : frame_{frame} {}

  // Return the content of section `i`, or an error if its unit is corrupted.
  Expected<ConstBytes> section(size_t i) {
    auto u = frame_.unitOfSection(i);
    if (!u.hasValue()) {
      return std::move(u).error();
    }
    auto it = units_.find(u.value());
    if (it == units_.end()) {
      auto unit = frame_.decompressUnit(u.value());
      if (!unit.hasValue()) {
        return std::move(unit).error();
      }
      it = units_.emplace(u.value(), std::move(unit).value()).first;
    }
    const uint64_t offset =
        frame_.sectionBegin(i) -
        frame_.sectionBegin(frame_.firstSectionOfUnit(u.value()));
    return ConstBytes{it->second}.subspan(offset, frame_.section(i).size_);
  }
};

// Return the number of sections starting at section `i` of the target that
// can be produced by copying the unit of the `base` that contains the source
// of section `i`, or 0 if this is not possible. This requires that the
// sections of the unit are copied in order and completely, and that the unit
// ends in the start state unless it is copied to the end of the target.
size_t numSectionsOfCopyableUnit(const ParsedDiff& diff, size_t i,
                                 const SectionedFrame& base) {
  const size_t first = diff.sources_[i].baseSection_;
  // The sources were checked by `checkSources`, so the section exists.
  const size_t u = base.unitOfSection(first).value();
  const size_t numSections = base.unit(u).numSections_;
  const size_t numTargetSections = diff.sections_.size();
  if (base.firstSectionOfUnit(u) != first ||
      numSections > numTargetSections - i ||
      (!base.unit(u).endsInStartState_ &&
       i + numSections != numTargetSections)) {
    return 0;
  }
  for (size_t k = 0; k < numSections; ++k) {
    const auto& source = diff.sources_[i + k];
    if (source.kind_ != SectionSource::Kind::Copy ||
        source.baseSection_ != first + k) {
      return 0;
    }
  }
  return numSections;
}

// Return the error for a diff that does not belong to the base.
Error wrongBaseError(const std::string& reason) {
  return makeError(
      ErrorCode::WrongBase,
      "The diff does not belong to the given base (" + reason + ")");
}

// Check that the sources of the `diff` refer to existing sections of the
// `base`, and that the copied sections have the expected content. Return an
// error otherwise.
Expected<void> checkSources(const ParsedDiff& diff,
                            const SectionedFrame& base) {
  for (size_t i = 0; i < diff.sections_.size(); ++i) {
    const auto& source = diff.sources_[i];
    const bool isCopy = source.kind_ == SectionSource::Kind::Copy;
    if ((isCopy || source.baseSection_ != noReference) &&
        source.baseSection_ >= base.numSections()) {
      return wrongBaseError("a section of the base is missing");
    }
    if (isCopy && base.section(source.baseSection_) != diff.sections_[i]) {
      return wrongBaseError(
          "a copied section of the base has a different hash");
    }
  }
  return {};
}

// Return the error for a base whose units cannot be decompressed.
Error corruptedBaseError(const Error& cause) {
  return makeError(ErrorCode::InvalidFormat,
                   "The base is corrupted: " + cause.message_);
}

// Apply the parsed `diff` to the `base` (see `applyDiff`), whose sources have
// already been checked by `checkSources`.
Expected<std::vector<char>> applyParsedDiff(const ParsedDiff& diff,
                                            const SectionedFrame& base) {
  SectionedFrameBuilder builder{diff.compressionLevel_};
  DecompressedUnits baseUnits{base};
  // The decompressed patched sections, which have to stay alive until the
  // builder is finished (the builder only keeps views of them).
  std::vector<UninitializedBuffer> patchedSections;
  patchedSections.reserve(diff.sections_.size());
  for (size_t i = 0; i < diff.sections_.size();) {
    const auto& expected = diff.sections_[i];
    const auto& source = diff.sources_[i];
    Expected<void> appended;
    if (source.kind_ == SectionSource::Kind::Copy) {
      // Copy a complete unit if possible, otherwise decompress the section.
      if (size_t n = numSectionsOfCopyableUnit(diff, i, base); n > 0) {
        appended = builder.copyUnit(
            base, base.unitOfSection(source.baseSection_).value());
        i += n;
      } else {
        auto content = baseUnits.section(source.baseSection_);
        if (!content.hasValue()) {
          return corruptedBaseError(content.error());
        }
        if (hashOfContent(content.value()) != expected.hash_) {
          return makeError(ErrorCode::InvalidFormat,
                           "The base is corrupted: a section does not match "
                           "the hash in its index");
        }
        appended = builder.addSection(content.value(), expected.hash_);
        ++i;
      }
    } else {
      // A patch, relative to the reference section of the base (if any).
      ConstBytes reference;
      if (source.baseSection_ != noReference) {
        auto content = baseUnits.section(source.baseSection_);
        if (!content.hasValue()) {
          return corruptedBaseError(content.error());
        }
        reference = content.value();
      }
      auto& target = patchedSections.emplace_back(expected.size_);
      auto size = decompressWithReference(reference, diff.payloads_[i], target);
      if (!size.hasValue() || size.value() != target.size() ||
          hashOfContent(target) != expected.hash_) {
        return makeError(ErrorCode::InvalidFormat,
                         "A patched section of the diff cannot be "
                         "decompressed or has the wrong hash (the diff is "
                         "corrupted or does not belong to the base)");
      }
      appended = builder.addSection(target, expected.hash_);
      ++i;
    }
    if (!appended.hasValue()) {
      return std::move(appended).error();
    }
  }
  return std::move(builder).finish();
}

}  // namespace

// _____________________________________________________________________________
bool isSectionedDiff(ConstBytes diff) {
  return diff.size() >= diffMagic.size() + 2 &&
         std::equal(diffMagic.begin(), diffMagic.end(), diff.begin()) &&
         detail::readLittleEndian<2>(diff.subspan(diffMagic.size())) ==
             diffVersion;
}

// _____________________________________________________________________________
Expected<std::vector<char>> computeDiff(ConstBytes compressedBase,
                                        ConstBytes compressedTarget,
                                        int patchCompressionLevel) {
  auto base = SectionedFrame::read(compressedBase);
  if (!base.hasValue()) {
    return makeError(
        ErrorCode::InvalidArgument,
        "The base is not a valid sectioned frame: " + base.error().message_);
  }
  auto target = SectionedFrame::read(compressedTarget);
  if (!target.hasValue()) {
    return makeError(ErrorCode::InvalidArgument,
                     "The target is not a valid sectioned frame: " +
                         target.error().message_);
  }
  auto baseContent = decompressAll(compressedBase);
  if (!baseContent.hasValue()) {
    return std::move(baseContent).error();
  }
  auto targetContent = decompressAll(compressedTarget);
  if (!targetContent.hasValue()) {
    return std::move(targetContent).error();
  }
  // Return the content of section `i` of the `frame`, whose complete content
  // is `content`.
  auto sectionContent = [](const SectionedFrame& frame,
                           const UninitializedBuffer& content, size_t i) {
    return ConstBytes{content}.subspan(frame.sectionBegin(i),
                                       frame.section(i).size_);
  };

  // The first section of the base with a given content.
  std::map<std::pair<uint64_t, ContentHash>, size_t> baseSections;
  for (size_t i = base->numSections(); i-- > 0;) {
    baseSections[{base->section(i).size_, base->section(i).hash_}] = i;
  }
  // Return the section of the base that has the same content as section `i`
  // of the target. Prefer the section that follows the previously copied
  // section, and then the section at the same position, such that complete
  // units of the base can be copied.
  std::optional<size_t> previousCopy;
  auto findCopy = [&base, &target, &baseSections,
                   &previousCopy](size_t i) -> std::optional<size_t> {
    const auto& section = target->section(i);
    std::optional<size_t> candidates[] = {
        previousCopy.has_value() ? std::optional{previousCopy.value() + 1}
                                 : std::nullopt,
        std::optional{i}};
    for (auto candidate : candidates) {
      if (candidate.has_value() && candidate.value() < base->numSections() &&
          base->section(candidate.value()) == section) {
        return candidate;
      }
    }
    auto it = baseSections.find({section.size_, section.hash_});
    return it == baseSections.end() ? std::nullopt : std::optional{it->second};
  };

  std::vector<char> result{diffMagic.begin(), diffMagic.end()};
  appendLittleEndian<2>(result, diffVersion);
  appendLittleEndian<4>(
      result, static_cast<uint32_t>(target->index().compressionLevel_));
  appendLittleEndian<8>(result, target->numSections());
  std::vector<std::vector<char>> payloads;
  for (size_t i = 0; i < target->numSections(); ++i) {
    SectionSource source;
    previousCopy = findCopy(i);
    if (previousCopy.has_value()) {
      source.baseSection_ = previousCopy.value();
    } else {
      // Patch the section with the section of the base at the same position
      // as the reference.
      source.kind_ = SectionSource::Kind::Patch;
      ConstBytes reference;
      if (i < base->numSections()) {
        source.baseSection_ = i;
        reference = sectionContent(base.value(), baseContent.value(), i);
      }
      auto payload = compressWithReference(
          reference, sectionContent(target.value(), targetContent.value(), i),
          patchCompressionLevel);
      if (!payload.hasValue()) {
        return std::move(payload).error();
      }
      source.payloadSize_ = payload->size();
      payloads.push_back(std::move(payload).value());
    }
    const auto& section = target->section(i);
    appendLittleEndian<8>(result, section.size_);
    result.insert(result.end(), section.hash_.begin(), section.hash_.end());
    appendLittleEndian<1>(result, static_cast<uint8_t>(source.kind_));
    appendLittleEndian<8>(result, source.baseSection_);
    appendLittleEndian<8>(result, source.payloadSize_);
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
  auto base = SectionedFrame::read(compressedBase);
  if (!base.hasValue()) {
    return makeError(ErrorCode::WrongBase,
                     "A sectioned diff can only be applied to a sectioned "
                     "frame, but the given base is not one (or corrupted): " +
                         base.error().message_);
  }
  if (auto checked = checkSources(parsed.value(), base.value());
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
  summary.numSections_ = parsed->sections_.size();
  for (size_t i = 0; i < parsed->sections_.size(); ++i) {
    if (parsed->sources_[i].kind_ == SectionSource::Kind::Copy) {
      ++summary.numCopiedSections_;
      summary.copiedBytes_ += parsed->sections_[i].size_;
    }
    summary.patchBytes_ += parsed->payloads_[i].size();
  }
  return summary;
}

// _____________________________________________________________________________
std::string DiffSummary::toString() const {
  return "Sectioned diff of " + std::to_string(diffSize_) +
         " bytes: target of " + std::to_string(targetSize_) +
         " bytes (decompressed) in " + std::to_string(numSections_) +
         " sections, " + std::to_string(numCopiedSections_) + " of which (" +
         std::to_string(copiedBytes_) + " bytes) are copied from the base, " +
         std::to_string(numSections_ - numCopiedSections_) + " are patched (" +
         std::to_string(patchBytes_) + " bytes of patches)";
}

}  // namespace sectioned_zstd
