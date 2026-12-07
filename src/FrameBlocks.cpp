// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// For the buffer-less streaming API (`ZSTD_decompressContinue`), which is
// part of the experimental API of ZSTD, but has been stable since ZSTD 1.0.
#define ZSTD_STATIC_LINKING_ONLY
#include "sectioned_zstd/FrameBlocks.h"

#include <zstd.h>

#include <memory>
#include <string>

#include "sectioned_zstd/FrameHeader.h"
#include "sectioned_zstd/detail/Assert.h"
#include "sectioned_zstd/detail/LittleEndian.h"

namespace sectioned_zstd {

namespace {
// The size of the checksum at the end of a frame with the checksum flag.
constexpr size_t checksumSize = 4;
}  // namespace

// _____________________________________________________________________________
Expected<BlockHeader> BlockHeader::read(ConstBytes bytes) {
  if (bytes.size() < size) {
    return Error{"A ZSTD block header is truncated"};
  }
  // The header is a 24-bit little-endian integer. Extract its fields: bit 0 is
  // the last-block flag, bits 1-2 are the type, and bits 3-23 are the size of
  // the block.
  const auto value = static_cast<uint32_t>(detail::readLittleEndian<3>(bytes));
  BlockHeader header{(value & 1) != 0, static_cast<Type>((value >> 1) & 3),
                     value >> 3};
  if (header.type_ == Type::Reserved) {
    return Error{"A ZSTD block has the reserved block type"};
  }
  // Also check that the complete block (not only its header) is contained in
  // `bytes`, such that the caller can safely skip to the next block.
  if (header.totalSize() > bytes.size()) {
    return Error{"A ZSTD block is truncated: it needs " +
                 std::to_string(header.totalSize()) + " bytes, but only " +
                 std::to_string(bytes.size()) + " bytes are given"};
  }
  return header;
}

// _____________________________________________________________________________
Expected<void> BlockHeader::append(std::vector<char>& out) const {
  if (blockSize_ > maxBlockSize) {
    return Error{"The size " + std::to_string(blockSize_) +
                 " of a ZSTD block does not fit into the 21 bits of its "
                 "header"};
  }
  if (type_ == Type::Reserved) {
    return Error{"A ZSTD block cannot have the reserved block type"};
  }
  // Assemble the 24-bit integer (see `read` for the layout).
  const uint32_t value = static_cast<uint32_t>(isLast_) |
                         static_cast<uint32_t>(type_) << 1 | blockSize_ << 3;
  detail::appendLittleEndian<size>(out, value);
  return {};
}

// _____________________________________________________________________________
Expected<FrameBlocks> blocksOfFrame(ConstBytes frame) {
  // The blocks start right after the frame header.
  auto header = parseFrameHeader(frame);
  if (!header.hasValue()) {
    return std::move(header).error();
  }
  // Let ZSTD check that `frame` is exactly one complete frame (no trailing
  // bytes, nothing missing).
  const size_t frameSize =
      ZSTD_findFrameCompressedSize(frame.data(), frame.size());
  if (ZSTD_isError(frameSize)) {
    return Error{std::string{"Invalid ZSTD frame: "} +
                 ZSTD_getErrorName(frameSize)};
  }
  if (frameSize != frame.size()) {
    return Error{"The data is not exactly one ZSTD frame: the frame has " +
                 std::to_string(frameSize) + " bytes, but the data has " +
                 std::to_string(frame.size()) + " bytes"};
  }
  // The blocks extend to the end of the frame, except for the checksum (if
  // any). ZSTD has checked that the frame is complete, so the subtraction
  // cannot underflow.
  const size_t blocksSize = frame.size() - header->headerSize_ -
                            (header->hasChecksum_ ? checksumSize : 0);
  auto blocks = frame.subspan(header->headerSize_, blocksSize);
  // The last of the blocks has to have the last-block flag set.
  auto lastHeader = lastBlockHeaderOffset(blocks);
  if (!lastHeader.hasValue()) {
    return std::move(lastHeader).error();
  }
  if (!BlockHeader::read(blocks.subspan(lastHeader.value()))->isLast_) {
    return Error{"The last block of a ZSTD frame has no last-block flag"};
  }
  return FrameBlocks{blocks, lastHeader.value()};
}

// _____________________________________________________________________________
Expected<size_t> lastBlockHeaderOffset(ConstBytes blocks) {
  if (blocks.empty()) {
    return Error{"A sequence of ZSTD blocks must not be empty"};
  }
  // Walk over the blocks from header to header, the only way to find the block
  // boundaries (see the comment at the top of `FrameBlocks.h`).
  size_t position = 0;
  size_t lastHeader = 0;
  while (position < blocks.size()) {
    // `read` fails if the header or the block is truncated.
    auto block = BlockHeader::read(blocks.subspan(position));
    if (!block.hasValue()) {
      return std::move(block).error();
    }
    lastHeader = position;
    position += block->totalSize();
    // A decoder stops after a block with the last-block flag, so if there are
    // more bytes after such a block, the blocks are not valid.
    if (block->isLast_ && position != blocks.size()) {
      return Error{
          "A ZSTD block with the last-block flag is followed by more data"};
    }
  }
  return lastHeader;
}

// _____________________________________________________________________________
Expected<void> setLastBlockFlag(MutableBytes blocks, size_t headerOffset,
                                bool isLast) {
  if (headerOffset > blocks.size() ||
      blocks.size() - headerOffset < BlockHeader::size) {
    return Error{"There is no ZSTD block header at offset " +
                 std::to_string(headerOffset)};
  }
  // The last-block flag is bit 0 of the 24-bit little-endian header, so it is
  // the least significant bit of the first byte of the header.
  auto& byte = blocks[headerOffset];
  byte = static_cast<char>(isLast ? (byte | 1) : (byte & ~1));
  return {};
}

// _____________________________________________________________________________
void SingleSegmentFrame::appendHeader(std::vector<char>& out,
                                      uint64_t contentSize) {
  const size_t begin = out.size();
  // The header consists of the magic number (4 bytes), the frame header
  // descriptor (1 byte), and the content size (8 bytes). There is no window
  // descriptor (because of the single segment flag), and no dictionary ID.
  //
  // The frame header descriptor (see `parseFrameHeader` for its layout): a
  // content size flag of 3, which means 8 bytes for the content size
  // (`3 << 6`), and the single segment flag (`1 << 5`); no checksum, no
  // dictionary.
  constexpr uint8_t descriptor = (3 << 6) | (1 << 5);
  detail::appendLittleEndian<4>(out, ZSTD_MAGICNUMBER);
  detail::appendLittleEndian<1>(out, descriptor);
  detail::appendLittleEndian<8>(out, contentSize);
  SZ_ASSERT(out.size() - begin == headerSize);
  // Let ZSTD and `parseFrameHeader` check that they parse the header as
  // intended.
  auto header = ConstBytes{out}.subspan(begin);
  SZ_ASSERT(ZSTD_getFrameContentSize(header.data(), header.size()) ==
            contentSize);
  SZ_ASSERT(parseFrameHeader(header).value().headerSize_ == headerSize);
}

// _____________________________________________________________________________
Expected<void> SingleSegmentFrame::decompressBlocks(ConstBytes blocks,
                                                    uint64_t contentSize,
                                                    MutableBytes out) {
  // Validate the block structure first, so that `ZSTD_decompress` never sees a
  // frame whose blocks are truncated.
  auto lastHeader = lastBlockHeaderOffset(blocks);
  if (!lastHeader.hasValue()) {
    return std::move(lastHeader).error();
  }
  if (out.size() < contentSize) {
    return Error{"The output buffer of " + std::to_string(out.size()) +
                 " bytes is too small for " + std::to_string(contentSize) +
                 " bytes of decompressed content"};
  }
  // Decompress the blocks IN PLACE with the buffer-less streaming API of ZSTD:
  // first a new frame header, then the blocks directly from `blocks`. This
  // avoids copying the blocks, and it does not depend on the last-block flag
  // of their last block (it may have been cleared to concatenate the blocks
  // with other blocks), because the decompression simply stops after the
  // last block.
  thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{
      ZSTD_createDCtx(), &ZSTD_freeDCtx};
  if (context == nullptr) {
    return Error{"Could not create a ZSTD decompression context",
                 ErrorCode::ZstdFailure};
  }
  const Error corrupted{
      "Decompressing ZSTD blocks failed: the blocks are "
      "corrupted"};
  // Feed exactly the bytes that ZSTD asks for next from the front of `input`
  // (and remove them), and add the number of decompressed bytes to
  // `numDecompressed`. Return an error if the input is corrupted.
  uint64_t numDecompressed = 0;
  auto feed = [&out, &numDecompressed, contentSize,
               &corrupted](ConstBytes& input) -> Expected<void> {
    const size_t next = ZSTD_nextSrcSizeToDecompress(context.get());
    // ZSTD asks for nothing once the frame is complete (after a block with
    // the last-block flag).
    if (next == 0 || next > input.size()) {
      return corrupted;
    }
    const size_t size = ZSTD_decompressContinue(
        context.get(), out.data() + numDecompressed,
        contentSize - numDecompressed, input.data(), next);
    if (ZSTD_isError(size)) {
      return Error{std::string{"Decompressing ZSTD blocks failed: "} +
                   ZSTD_getErrorName(size)};
    }
    numDecompressed += size;
    input = input.subspan(next);
    return {};
  };
  if (ZSTD_isError(ZSTD_decompressBegin(context.get()))) {
    return Error{"Could not initialize a ZSTD decompression context",
                 ErrorCode::ZstdFailure};
  }
  std::vector<char> header;
  appendHeader(header, contentSize);
  ConstBytes headerInput{header};
  while (!headerInput.empty()) {
    if (auto fed = feed(headerInput); !fed.hasValue()) {
      return fed;
    }
  }
  // The block structure was validated above, so each block header and block
  // is fed as a whole (two calls per block).
  ConstBytes input = blocks;
  while (!input.empty()) {
    if (auto fed = feed(input); !fed.hasValue()) {
      return fed;
    }
  }
  if (numDecompressed != contentSize) {
    return Error{"ZSTD blocks decoded to " + std::to_string(numDecompressed) +
                 " bytes instead of the expected " +
                 std::to_string(contentSize) + " bytes"};
  }
  return {};
}

}  // namespace sectioned_zstd
