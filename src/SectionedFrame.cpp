// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/SectionedFrame.h"

#include <zstd.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include "sectioned_zstd/EntryIndependence.h"
#include "sectioned_zstd/FrameBlocks.h"
#include "sectioned_zstd/FrameHeader.h"
#include "sectioned_zstd/IndependentUnit.h"
#include "sectioned_zstd/SkippableFrame.h"
#include "sectioned_zstd/detail/Assert.h"
#include "sectioned_zstd/detail/LittleEndian.h"

namespace sectioned_zstd {

namespace {

// The `SectionIndex` is stored in a trailing skippable frame (see
// `SkippableFrame.h`) with this magic variant (one of 16). Its content is
// (all integers little endian, see `docs/format.md`):
//   8 bytes   the magic bytes `SZSTDIDX`
//   2 bytes   the version of the index format
//   8 bytes   the number of sections
//   8 bytes   the number of units
//   4 bytes   the ZSTD compression level (a signed 32-bit integer)
//   for each section (40 bytes): its size (8 bytes) and its hash (32 bytes)
//   for each unit (17 bytes): its number of sections (8 bytes), its
//             compressed size (8 bytes), and its `endsInStartState_` flag
//             (1 byte, 0 or 1)
constexpr auto indexMagicVariant = SkippableMagicVariant::make<0xB>();
constexpr std::array<char, 8> indexMagic{'S', 'Z', 'S', 'T',
                                         'D', 'I', 'D', 'X'};
constexpr uint64_t indexVersion = 1;
// The version of the index of frames with entry-independent units.
constexpr uint64_t indexVersionEntryIndependent = 2;
constexpr size_t indexHeaderSize = indexMagic.size() + 2 + 2 * 8 + 4;
constexpr size_t serializedSectionSize = 8 + sizeof(ContentHash);
constexpr size_t serializedUnitSize = 2 * 8 + 1;

// Append the skippable frame with the `index` to `out`. Return an error if the
// index is too large for a skippable frame.
Expected<void> appendIndexFrame(std::vector<char>& out,
                                const SectionIndex& index) {
  using detail::appendLittleEndian;
  std::vector<char> content;
  content.insert(content.end(), indexMagic.begin(), indexMagic.end());
  appendLittleEndian<2>(content, index.entryIndependent_
                                     ? indexVersionEntryIndependent
                                     : indexVersion);
  appendLittleEndian<8>(content, index.sections_.size());
  appendLittleEndian<8>(content, index.units_.size());
  appendLittleEndian<4>(content,
                        static_cast<uint32_t>(index.compressionLevel_));
  for (const auto& section : index.sections_) {
    appendLittleEndian<8>(content, section.size_);
    content.insert(content.end(), section.hash_.begin(), section.hash_.end());
  }
  for (const auto& unit : index.units_) {
    appendLittleEndian<8>(content, unit.numSections_);
    appendLittleEndian<8>(content, unit.compressedSize_);
    appendLittleEndian<1>(content, unit.endsInStartState_ ? 1 : 0);
  }
  return appendTrailingSkippableFrame(out, indexMagicVariant, content);
}

// Parse the content of the skippable frame with the index. Return an error if
// it is malformed.
Expected<SectionIndex> parseIndex(ConstBytes content) {
  if (content.size() < indexHeaderSize) {
    return Error{"The index of a sectioned ZSTD frame is truncated"};
  }
  if (!std::equal(indexMagic.begin(), indexMagic.end(), content.begin())) {
    return Error{"The index of a sectioned ZSTD frame has wrong magic bytes"};
  }
  detail::ByteReader reader{content.subspan(indexMagic.size())};
  uint64_t version = 0;
  uint64_t numSections = 0;
  uint64_t numUnits = 0;
  uint64_t compressionLevel = 0;
  // The size was checked above, so these reads cannot fail.
  SZ_ASSERT(reader.read<2>(version) && reader.read<8>(numSections) &&
            reader.read<8>(numUnits) && reader.read<4>(compressionLevel));
  if (version != indexVersion && version != indexVersionEntryIndependent) {
    return Error{
        "The index of a sectioned ZSTD frame has the unsupported version " +
        std::to_string(version)};
  }
  // Check the size before anything is allocated (the numbers might be huge).
  const size_t remaining = reader.remaining();
  if (numSections > remaining / serializedSectionSize ||
      numUnits > remaining / serializedUnitSize ||
      numSections * serializedSectionSize + numUnits * serializedUnitSize !=
          remaining) {
    return Error{
        "The size of the index of a sectioned ZSTD frame does not match the "
        "number of its sections and units"};
  }
  // From here on, the reads cannot fail because of the size check above.
  SectionIndex index;
  index.compressionLevel_ =
      static_cast<int32_t>(static_cast<uint32_t>(compressionLevel));
  index.entryIndependent_ = version == indexVersionEntryIndependent;
  index.sections_.resize(numSections);
  index.units_.resize(numUnits);
  for (auto& section : index.sections_) {
    ConstBytes hash;
    SZ_ASSERT(reader.read<8>(section.size_) &&
              reader.readBytes(section.hash_.size(), hash));
    std::copy(hash.begin(), hash.end(), section.hash_.begin());
  }
  for (auto& unit : index.units_) {
    uint64_t flag = 0;
    SZ_ASSERT(reader.read<8>(unit.numSections_) &&
              reader.read<8>(unit.compressedSize_) && reader.read<1>(flag));
    if (flag > 1) {
      return Error{"Invalid flag in the index of a sectioned ZSTD frame"};
    }
    unit.endsInStartState_ = flag == 1;
  }
  return index;
}

// The error that is returned when a unit or section is appended to a
// `SectionedFrameBuilder` after a unit that does not end in the start state.
Error cannotAppendError() {
  return Error{
      "Nothing can be appended to a sectioned ZSTD frame after a unit that "
      "does not end in the start state",
      ErrorCode::InvalidArgument};
}

// Add `value` to `sum`. Return false if this overflows.
bool addWithoutOverflow(uint64_t& sum, uint64_t value) {
  if (sum + value < sum) {
    return false;
  }
  sum += value;
  return true;
}

}  // namespace

// _____________________________________________________________________________
Expected<SectionedFrame> SectionedFrame::read(ConstBytes compressed) {
  auto indexContent = readTrailingSkippableFrame(compressed, indexMagicVariant);
  if (!indexContent.hasValue()) {
    return std::move(indexContent).error();
  }
  auto index = parseIndex(indexContent.value());
  if (!index.hasValue()) {
    return std::move(index).error();
  }
  if (index->units_.empty()) {
    return Error{"A sectioned ZSTD frame must have at least one unit"};
  }
  SectionedFrame result;
  result.index_ = std::move(index.value());
  const auto& sections = result.index_.sections_;
  const auto& units = result.index_.units_;

  // The frame before the index.
  const size_t frameEnd = compressed.size() - indexContent->size() -
                          skippableFrameHeaderSize - sizeof(uint32_t);
  auto frame = compressed.first(frameEnd);
  auto header = parseFrameHeader(frame);
  if (!header.hasValue()) {
    return std::move(header).error();
  }
  // The frames that are assembled by `SectionedFrameBuilder` never have a
  // checksum (see `SingleSegmentFrame`).
  if (header->hasChecksum_ ||
      ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frameEnd) {
    return Error{
        "The data before the index of a sectioned ZSTD frame is not exactly "
        "one ZSTD frame without a checksum"};
  }
  result.compressed_ = frame;

  // The offsets of the sections.
  uint64_t contentSize = 0;
  for (const auto& section : sections) {
    result.sectionBegins_.push_back(contentSize);
    if (!addWithoutOverflow(contentSize, section.size_)) {
      return Error{
          "The sizes of the sections of a sectioned ZSTD frame overflow"};
    }
  }
  result.sectionBegins_.push_back(contentSize);
  if (ZSTD_getFrameContentSize(frame.data(), frame.size()) != contentSize) {
    return Error{
        "The content size of a sectioned ZSTD frame does not match the sizes "
        "of its sections"};
  }

  // The units and their blocks.
  uint64_t blockBegin = header->headerSize_;
  uint64_t firstSection = 0;
  for (size_t u = 0; u < units.size(); ++u) {
    const auto& unit = units[u];
    result.unitBegins_.push_back(blockBegin);
    result.unitFirstSections_.push_back(firstSection);
    // All units except the last have to end in the start state.
    const bool isLastUnit = u + 1 == units.size();
    if (!addWithoutOverflow(firstSection, unit.numSections_) ||
        firstSection > sections.size() ||
        (!isLastUnit && !unit.endsInStartState_) || unit.compressedSize_ == 0 ||
        unit.compressedSize_ > frameEnd - blockBegin) {
      return Error{"Unit " + std::to_string(u) +
                   " of a sectioned ZSTD frame is invalid"};
    }
    auto blocks = frame.subspan(blockBegin, unit.compressedSize_);
    blockBegin += unit.compressedSize_;
    // Only the last block of the last unit is the last block of the frame.
    auto lastHeader = lastBlockHeaderOffset(blocks);
    if (!lastHeader.hasValue()) {
      return std::move(lastHeader).error();
    }
    if (BlockHeader::read(blocks.subspan(lastHeader.value()))->isLast_ !=
        isLastUnit) {
      return Error{
          "Only the last unit of a sectioned ZSTD frame may end "
          "with the last block of the frame"};
    }
    result.unitLastBlockHeaders_.push_back(lastHeader.value());
  }
  result.unitBegins_.push_back(blockBegin);
  result.unitFirstSections_.push_back(firstSection);
  if (blockBegin != frameEnd || firstSection != sections.size()) {
    return Error{
        "The units of a sectioned ZSTD frame do not cover the whole frame and "
        "all its sections"};
  }
  return result;
}

// _____________________________________________________________________________
Expected<SectionedFrame> SectionedFrame::fromOrdinaryFrame(
    ConstBytes compressed, uint64_t maxContentSize) {
  auto header = parseFrameHeader(compressed);
  if (!header.hasValue()) {
    return std::move(header).error();
  }
  const size_t frameSize =
      ZSTD_findFrameCompressedSize(compressed.data(), compressed.size());
  const size_t checksumSize = header->hasChecksum_ ? 4 : 0;
  if (ZSTD_isError(frameSize) ||
      frameSize < header->headerSize_ + checksumSize) {
    return Error{"The data does not start with a complete ZSTD frame"};
  }
  auto frame = compressed.first(frameSize);
  // This checks the content size and decompresses the whole frame, which also
  // validates its blocks.
  auto content = decompressAll(frame, maxContentSize);
  if (!content.hasValue()) {
    return std::move(content).error();
  }
  auto blocks = frame.subspan(header->headerSize_,
                              frameSize - header->headerSize_ - checksumSize);
  auto lastHeader = lastBlockHeaderOffset(blocks);
  if (!lastHeader.hasValue()) {
    return std::move(lastHeader).error();
  }

  SectionedFrame result;
  result.compressed_ = frame;
  result.index_.sections_.push_back(
      SectionInfo{content->size(), hashOfContent(content.value())});
  result.index_.units_.push_back(UnitInfo{1, blocks.size(), false});
  // The compression level of an ordinary frame is unknown. It is not needed:
  // the level of a sectioned frame is only used for the target of a diff.
  result.index_.compressionLevel_ = 0;
  result.sectionBegins_ = {0, content->size()};
  result.unitBegins_ = {header->headerSize_,
                        header->headerSize_ + blocks.size()};
  result.unitFirstSections_ = {0, 1};
  result.unitLastBlockHeaders_ = {lastHeader.value()};
  return result;
}

// _____________________________________________________________________________
Expected<SectionedFrame> SectionedFrame::readSectionedOrOrdinary(
    ConstBytes compressed, uint64_t maxContentSize) {
  if (readTrailingSkippableFrame(compressed, indexMagicVariant).hasValue()) {
    return read(compressed);
  }
  return fromOrdinaryFrame(compressed, maxContentSize);
}

// _____________________________________________________________________________
Expected<size_t> SectionedFrame::unitOfSection(size_t i) const {
  if (i >= numSections()) {
    return Error{"Section " + std::to_string(i) +
                     " does not exist in a sectioned ZSTD frame with " +
                     std::to_string(numSections()) + " sections",
                 ErrorCode::InvalidArgument};
  }
  // The last unit whose first section is at most `i`.
  auto it = std::upper_bound(unitFirstSections_.begin(),
                             unitFirstSections_.end() - 1, i);
  return static_cast<size_t>(it - unitFirstSections_.begin()) - 1;
}

// _____________________________________________________________________________
ConstBytes SectionedFrame::unitBlocks(size_t u) const {
  return compressed_.subspan(unitBegins_.at(u),
                             unitBegins_.at(u + 1) - unitBegins_.at(u));
}

// _____________________________________________________________________________
Expected<UninitializedBuffer> SectionedFrame::decompressUnit(size_t u) const {
  if (u >= numUnits()) {
    return Error{"Unit " + std::to_string(u) +
                     " does not exist in a sectioned ZSTD frame",
                 ErrorCode::InvalidArgument};
  }
  const uint64_t size = sectionBegin(firstSectionOfUnit(u + 1)) -
                        sectionBegin(firstSectionOfUnit(u));
  UninitializedBuffer result(size);
  auto decompressed =
      SingleSegmentFrame::decompressBlocks(unitBlocks(u), size, result);
  if (!decompressed.hasValue()) {
    return std::move(decompressed).error();
  }
  return result;
}

// _____________________________________________________________________________
Expected<UninitializedBuffer> SectionedFrame::decompressSection(
    size_t i) const {
  auto u = unitOfSection(i);
  if (!u.hasValue()) {
    return std::move(u).error();
  }
  auto unit = decompressUnit(u.value());
  if (!unit.hasValue()) {
    return std::move(unit).error();
  }
  // The section is a part of its unit.
  const uint64_t offset =
      sectionBegin(i) - sectionBegin(firstSectionOfUnit(u.value()));
  auto begin = unit->begin() + static_cast<ptrdiff_t>(offset);
  return UninitializedBuffer(begin,
                             begin + static_cast<ptrdiff_t>(section(i).size_));
}

// _____________________________________________________________________________
Expected<UninitializedBuffer> decompressAll(ConstBytes compressed,
                                            uint64_t maxContentSize) {
  const uint64_t contentSize =
      ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (contentSize == ZSTD_CONTENTSIZE_ERROR ||
      contentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
    return Error{
        "The data does not start with a ZSTD frame that stores its content "
        "size"};
  }
  if (contentSize > maxContentSize) {
    return Error{"The content size " + std::to_string(contentSize) +
                     " is larger than the maximum of " +
                     std::to_string(maxContentSize),
                 ErrorCode::LimitExceeded};
  }
  UninitializedBuffer result(contentSize);
  const size_t size = ZSTD_decompress(result.data(), result.size(),
                                      compressed.data(), compressed.size());
  if (ZSTD_isError(size) || size != contentSize) {
    return Error{std::string{"ZSTD decompression failed: "} +
                     (ZSTD_isError(size) ? ZSTD_getErrorName(size)
                                         : "wrong content size"),
                 ErrorCode::ZstdFailure};
  }
  return result;
}

// _____________________________________________________________________________
SectionedFrameBuilder::SectionedFrameBuilder(int compressionLevel,
                                             bool entryIndependent)
    : compressionLevel_{compressionLevel}, entryIndependent_{entryIndependent} {
  index_.compressionLevel_ = compressionLevel;
  index_.entryIndependent_ = entryIndependent;
  // The content size is not known yet, it is written by `finish`.
  SingleSegmentFrame::appendHeader(frame_, 0);
}

// _____________________________________________________________________________
Expected<void> SectionedFrameBuilder::addSection(
    ConstBytes content, std::optional<ContentHash> hash) {
  if (!canAppend_) {
    return cannotAppendError();
  }
  // If the pending sections cannot end in the start state, they stay pending
  // and the new section is added to their unit.
  if (!entryIndependent_) {
    auto compressed = tryToCompressPending(false);
    if (!compressed.hasValue()) {
      return std::move(compressed).error();
    }
  }
  pendingParts_.push_back(content);
  pendingSections_.push_back(
      SectionInfo{content.size(),
                  hash.has_value() ? hash.value() : hashOfContent(content)});
  return {};
}

// _____________________________________________________________________________
Expected<void> SectionedFrameBuilder::copyUnit(const SectionedFrame& base,
                                               size_t u) {
  if (!canAppend_) {
    return cannotAppendError();
  }
  if (u >= base.numUnits()) {
    return Error{
        "Unit " + std::to_string(u) + " does not exist in the base frame",
        ErrorCode::InvalidArgument};
  }
  auto sections = Span<const SectionInfo>{base.index().sections_}.subspan(
      base.firstSectionOfUnit(u), base.unit(u).numSections_);
  if (entryIndependent_ != base.index().entryIndependent_) {
    // The units of the two versions cannot be mixed: an entry-independent
    // unit does not end in the start state, and a unit of version 1 needs it.
    // So the sections of the unit are decompressed and added one by one (and
    // each of them is a unit of its own in an entry-independent frame), as
    // if they were compressed from scratch.
    if (auto ended = endUnit(); !ended.hasValue()) {
      return ended;
    }
    auto content = base.decompressUnit(u);
    if (!content.hasValue()) {
      return std::move(content).error();
    }
    uint64_t offset = 0;
    for (const auto& section : sections) {
      auto part = ConstBytes{content.value()}.subspan(offset, section.size_);
      offset += section.size_;
      // The builder only keeps a view of the section, which has to outlive
      // the next compression of the pending sections (which clears the
      // `ownedParts_` that are compressed).
      UninitializedBuffer owned(part.size());
      std::copy(part.begin(), part.end(), owned.begin());
      if (auto added = addSection(owned, section.hash_); !added.hasValue()) {
        return added;
      }
      ownedParts_.push_back(std::move(owned));
      if (auto ended = endUnit(); !ended.hasValue()) {
        return ended;
      }
    }
    return {};
  }
  if (entryIndependent_) {
    if (auto ended = endUnit(); !ended.hasValue()) {
      return ended;
    }
    appendUnit(base.unitBlocks(u), base.unitLastBlockHeader(u), base.unit(u),
               sections);
    return {};
  }
  auto compressed = tryToCompressPending(false);
  if (!compressed.hasValue()) {
    return std::move(compressed).error();
  }
  if (!compressed.value()) {
    // The unit cannot follow the pending sections, so it is decompressed and
    // added to their unit.
    auto content = base.decompressUnit(u);
    if (!content.hasValue()) {
      return std::move(content).error();
    }
    ownedParts_.push_back(std::move(content).value());
    pendingParts_.push_back(ownedParts_.back());
    pendingSections_.insert(pendingSections_.end(), sections.begin(),
                            sections.end());
    return {};
  }
  appendUnit(base.unitBlocks(u), base.unitLastBlockHeader(u), base.unit(u),
             sections);
  canAppend_ = base.unit(u).endsInStartState_;
  return {};
}

// _____________________________________________________________________________
Expected<void> SectionedFrameBuilder::endUnit() {
  if (!entryIndependent_) {
    return {};
  }
  auto compressed = tryToCompressPending(true);
  if (!compressed.hasValue()) {
    return std::move(compressed).error();
  }
  return {};
}

// _____________________________________________________________________________
Expected<bool> SectionedFrameBuilder::tryToCompressPending(bool isLast) {
  // NOTE: The last unit is also ended in the start state if possible, such
  // that the compressed form of a unit only depends on its content: it can then
  // be copied to any position, and copying it gives the same result as
  // compressing it again.
  if (pendingSections_.empty()) {
    return true;
  }
  if (entryIndependent_) {
    std::vector<char> concatenation;
    ConstBytes content = pendingParts_.front();
    if (pendingParts_.size() > 1) {
      for (auto part : pendingParts_) {
        concatenation.insert(concatenation.end(), part.begin(), part.end());
      }
      content = concatenation;
    }
    auto unit = compressEntryIndependentUnit(content, compressionLevel_);
    if (!unit.hasValue()) {
      return std::move(unit).error();
    }
    auto lastHeader = lastBlockHeaderOffset(unit->blocks_);
    SZ_ASSERT(lastHeader.hasValue());
    appendUnit(unit->blocks_, lastHeader.value(),
               UnitInfo{pendingSections_.size(), unit->blocks_.size(), true},
               pendingSections_);
    pendingParts_.clear();
    pendingSections_.clear();
    ownedParts_.clear();
    return true;
  }
  // If the pending sections are already merged because the first of them
  // cannot end in the start state, then only try again if the last part has
  // the final matches. Otherwise, every section that is added to a long chain
  // of merged sections would compress the whole chain again.
  if (pendingParts_.size() > 1 && !isLast) {
    uint64_t totalSize = 0;
    for (auto part : pendingParts_) {
      totalSize += part.size();
    }
    if (!hasFinalMatchesNearEnd(pendingParts_.back(), totalSize)) {
      return false;
    }
  }
  // Concatenate the pending parts if there is more than one.
  std::vector<char> concatenation;
  ConstBytes content = pendingParts_.front();
  if (pendingParts_.size() > 1) {
    for (auto part : pendingParts_) {
      concatenation.insert(concatenation.end(), part.begin(), part.end());
    }
    content = concatenation;
  }
  auto unit = compressIndependentUnit(content, compressionLevel_, true);
  if (!unit.hasValue()) {
    return std::move(unit).error();
  }
  // Only the last unit may fail to end in the start state.
  if (!unit->endsInStartState_ && !isLast) {
    return false;
  }
  // The blocks were just written by `compressIndependentUnit`.
  auto lastHeader = lastBlockHeaderOffset(unit->blocks_);
  SZ_ASSERT(lastHeader.hasValue());
  appendUnit(unit->blocks_, lastHeader.value(),
             UnitInfo{pendingSections_.size(), unit->blocks_.size(),
                      unit->endsInStartState_},
             pendingSections_);
  pendingParts_.clear();
  pendingSections_.clear();
  ownedParts_.clear();
  return true;
}

// _____________________________________________________________________________
void SectionedFrameBuilder::appendUnit(ConstBytes blocks,
                                       size_t lastBlockHeader, UnitInfo info,
                                       Span<const SectionInfo> sections) {
  const size_t begin = frame_.size();
  frame_.insert(frame_.end(), blocks.begin(), blocks.end());
  lastBlockHeader_ = begin + lastBlockHeader;
  // The unit might have been the last unit of another frame.
  SZ_ASSERT(
      setLastBlockFlag(frame_, lastBlockHeader_.value(), false).hasValue());
  index_.units_.push_back(info);
  for (const auto& section : sections) {
    index_.sections_.push_back(section);
    contentSize_ += section.size_;
  }
}

// _____________________________________________________________________________
Expected<std::vector<char>> SectionedFrameBuilder::finish() && {
  auto compressed = tryToCompressPending(true);
  if (!compressed.hasValue()) {
    return std::move(compressed).error();
  }
  // With `isLast`, the pending sections are always compressed.
  SZ_ASSERT(compressed.value());
  if (index_.units_.empty()) {
    // A frame needs at least one block, so a frame without sections consists
    // of a single empty unit.
    auto unit = entryIndependent_
                    ? compressEntryIndependentUnit({}, compressionLevel_)
                    : compressIndependentUnit({}, compressionLevel_, false);
    if (!unit.hasValue()) {
      return std::move(unit).error();
    }
    appendUnit(unit->blocks_, lastBlockHeaderOffset(unit->blocks_).value(),
               UnitInfo{0, unit->blocks_.size(), false}, {});
  }
  SZ_ASSERT(
      setLastBlockFlag(frame_, lastBlockHeader_.value(), true).hasValue());
  std::vector<char> header;
  SingleSegmentFrame::appendHeader(header, contentSize_);
  std::copy(header.begin(), header.end(), frame_.begin());
  auto indexFrame = appendIndexFrame(frame_, index_);
  if (!indexFrame.hasValue()) {
    return std::move(indexFrame).error();
  }
  return std::move(frame_);
}

// _____________________________________________________________________________
Expected<std::vector<char>> compressSectioned(
    ConstBytes data, Span<const uint64_t> sectionSizes, int compressionLevel,
    const SectionedFrame* reusableBase, const UnitOptions& unitOptions) {
  const bool entryIndependent = unitOptions.entryIndependent_;
  if (reusableBase != nullptr &&
      reusableBase->index().entryIndependent_ != entryIndependent) {
    // The units of the base cannot be copied.
    reusableBase = nullptr;
  }
  const uint64_t maxMergedUnitSize = reusableBase != nullptr && entryIndependent
                                         ? unitOptions.maxMergedUnitSize_
                                         : 0;
  const Error sectionSizesError{
      "The section sizes must add up to the size of the data",
      ErrorCode::InvalidArgument};
  // The sections of `data`.
  std::vector<ConstBytes> contents;
  std::vector<SectionInfo> sections;
  uint64_t begin = 0;
  for (uint64_t size : sectionSizes) {
    if (size > data.size() - begin) {
      return sectionSizesError;
    }
    contents.push_back(data.subspan(begin, size));
    sections.push_back(SectionInfo{size, hashOfContent(contents.back())});
    begin += size;
  }
  if (begin != data.size()) {
    return sectionSizesError;
  }

  // The units of the `reusableBase` by their first section.
  std::map<std::pair<uint64_t, ContentHash>, std::vector<size_t>> baseUnits;
  if (reusableBase != nullptr) {
    for (size_t u = 0; u < reusableBase->numUnits(); ++u) {
      if (reusableBase->unit(u).numSections_ > 0) {
        const auto& first =
            reusableBase->section(reusableBase->firstSectionOfUnit(u));
        baseUnits[{first.size_, first.hash_}].push_back(u);
      }
    }
  }
  // Return true iff unit `u` of the `reusableBase` can be copied for the
  // sections starting at `i`.
  auto isReusable = [&sections, reusableBase, entryIndependent](size_t i,
                                                                size_t u) {
    const auto& unit = reusableBase->unit(u);
    const size_t first = reusableBase->firstSectionOfUnit(u);
    if (unit.numSections_ > sections.size() - i ||
        (!entryIndependent && !unit.endsInStartState_ &&
         i + unit.numSections_ != sections.size())) {
      return false;
    }
    for (size_t k = 0; k < unit.numSections_; ++k) {
      if (sections[i + k] != reusableBase->section(first + k)) {
        return false;
      }
    }
    return true;
  };

  // The content of all sections of the `reusableBase` (only needed for the
  // merging of units, see below).
  std::set<std::pair<uint64_t, ContentHash>> baseSections;
  if (maxMergedUnitSize > 0) {
    for (const auto& section : reusableBase->index().sections_) {
      baseSections.emplace(section.size_, section.hash_);
    }
  }
  SectionedFrameBuilder builder{compressionLevel, entryIndependent};
  if (reusableBase != nullptr) {
    // The new frame is typically about as large as the base.
    builder.reserve(reusableBase->compressedSize() +
                    reusableBase->compressedSize() / 8);
  }
  // The size of the sections that were added since the last unit, and
  // whether they are new (see below).
  uint64_t pendingSize = 0;
  bool pendingIsNew = false;
  for (size_t i = 0; i < sections.size();) {
    auto candidates = baseUnits.find({sections[i].size_, sections[i].hash_});
    std::optional<size_t> reusableUnit;
    if (candidates != baseUnits.end()) {
      for (size_t u : candidates->second) {
        if (isReusable(i, u)) {
          reusableUnit = u;
          break;
        }
      }
    }
    Expected<void> appended;
    if (reusableUnit.has_value()) {
      appended = builder.copyUnit(*reusableBase, reusableUnit.value());
      i += reusableBase->unit(reusableUnit.value()).numSections_;
      pendingSize = 0;
    } else {
      // Only NEW content is merged. A section that the base already has (but
      // in a unit that cannot be copied, typically a merged unit with another
      // section that changed) becomes a unit of its own again, so that a
      // merged unit only has to be compressed again once, and not in every
      // following version in which one of its sections changes.
      const bool isNew =
          maxMergedUnitSize > 0 &&
          baseSections.count({sections[i].size_, sections[i].hash_}) == 0;
      if (entryIndependent && pendingSize > 0 &&
          (!isNew || !pendingIsNew || pendingSize >= maxMergedUnitSize ||
           sections[i].size_ > maxMergedUnitSize - pendingSize)) {
        if (auto ended = builder.endUnit(); !ended.hasValue()) {
          return ended.error();
        }
        pendingSize = 0;
      }
      appended = builder.addSection(contents[i], sections[i].hash_);
      pendingSize += sections[i].size_;
      pendingIsNew = isNew;
      ++i;
    }
    if (!appended.hasValue()) {
      return std::move(appended).error();
    }
  }
  return std::move(builder).finish();
}

// _____________________________________________________________________________
Expected<std::vector<char>> compressWithAutomaticSections(
    ConstBytes data, const ChunkingOptions& options, int compressionLevel,
    const SectionedFrame* reusableBase,
    Span<const uint64_t> fixedSectionSizes) {
  auto sectionSizes = chooseSectionSizes(data, options, fixedSectionSizes);
  if (!sectionSizes.hasValue()) {
    return std::move(sectionSizes).error();
  }
  return compressSectioned(
      data, sectionSizes.value(), compressionLevel, reusableBase,
      UnitOptions{options.entryIndependentUnits_, options.maxMergedUnitSize_});
}

// _____________________________________________________________________________
Expected<std::vector<char>> compressWithAutomaticSections(
    ConstBytes data, const ChunkingOptions& options, int compressionLevel,
    const SectionedFrame* reusableBase,
    Span<const FixedSection> fixedSections) {
  auto sectionSizes = chooseSectionSizes(data, options, fixedSections);
  if (!sectionSizes.hasValue()) {
    return std::move(sectionSizes).error();
  }
  return compressSectioned(
      data, sectionSizes.value(), compressionLevel, reusableBase,
      UnitOptions{options.entryIndependentUnits_, options.maxMergedUnitSize_});
}

}  // namespace sectioned_zstd
