// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/PatchFrom.h"

#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace sectioned_zstd {

namespace {

// Return the error for the ZSTD error code `result`, or `std::nullopt` if
// `result` is not an error code.
std::optional<Error> toError(size_t result, const char* what) {
  if (!ZSTD_isError(result)) {
    return std::nullopt;
  }
  return Error{std::string{what} + ": " + ZSTD_getErrorName(result),
               ErrorCode::ZstdFailure};
}

// Return the smallest window log (the logarithm of the window size) whose
// window covers `numBytes` bytes, clamped to the window logs that ZSTD
// supports.
int windowLogFor(size_t numBytes) {
  int log = 0;
  while (log < 63 && (uint64_t{1} << log) < numBytes) {
    ++log;
  }
  auto bounds = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
  return std::clamp(log, bounds.lowerBound, bounds.upperBound);
}

}  // namespace

// _____________________________________________________________________________
Expected<std::vector<char>> compressWithReference(ConstBytes reference,
                                                  ConstBytes data,
                                                  int compressionLevel) {
  // NOTE: ZSTD silently ignores a reference that overlaps with the data in
  // memory (it then compresses without the reference), so in that case
  // compress a copy of the data.
  if (!reference.empty() && !data.empty() &&
      reference.data() < data.data() + data.size() &&
      data.data() < reference.data() + reference.size()) {
    std::vector<char> copy{data.begin(), data.end()};
    return compressWithReference(reference, copy, compressionLevel);
  }
  // The compression context holds the parameters and the reference for the
  // `ZSTD_compress2` call below.
  std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context{
      ZSTD_createCCtx(), &ZSTD_freeCCtx};
  if (context == nullptr) {
    return Error{"Could not allocate a ZSTD compression context",
                 ErrorCode::ZstdFailure};
  }
  const std::pair<ZSTD_cParameter, int> parameters[] = {
      // The usual ZSTD compression level.
      {ZSTD_c_compressionLevel, compressionLevel},
      // The compressor can only refer to the last `2^windowLog` bytes before
      // the current position. The reference is logically placed directly
      // before the data, so the window has to cover both of them.
      {ZSTD_c_windowLog, windowLogFor(reference.size() + data.size())},
      // Long distance matching efficiently finds long matches that are far
      // back in the window, which is the typical case when the data is a
      // modified version of the reference.
      {ZSTD_c_enableLongDistanceMatching, 1},
      // Store the size of the data in the frame header.
      {ZSTD_c_contentSizeFlag, 1},
      // Append a checksum of the data to the frame (4 bytes), which the
      // decompression verifies. This in particular detects a wrong `reference`
      // during the decompression, which ZSTD otherwise could not detect.
      {ZSTD_c_checksumFlag, 1},
  };
  for (const auto& [parameter, value] : parameters) {
    if (auto error =
            toError(ZSTD_CCtx_setParameter(context.get(), parameter, value),
                    "Setting a ZSTD compression parameter failed")) {
      return std::move(error).value();
    }
  }
  // Use the `reference` as the prefix dictionary for the next frame only. The
  // `reference` is not copied, so it has to stay alive until the end of the
  // `ZSTD_compress2` call below.
  if (auto error = toError(ZSTD_CCtx_refPrefix(context.get(), reference.data(),
                                               reference.size()),
                           "Setting the ZSTD reference failed")) {
    return std::move(error).value();
  }
  // Compress into a buffer of the worst-case size, and shrink it to the
  // actual size afterwards.
  std::vector<char> result(ZSTD_compressBound(data.size()));
  const size_t compressedSize = ZSTD_compress2(
      context.get(), result.data(), result.size(), data.data(), data.size());
  if (auto error = toError(compressedSize, "ZSTD compression failed")) {
    return std::move(error).value();
  }
  result.resize(compressedSize);
  return result;
}

// _____________________________________________________________________________
Expected<size_t> decompressWithReference(ConstBytes reference,
                                         ConstBytes compressed,
                                         MutableBytes out) {
  std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context{
      ZSTD_createDCtx(), &ZSTD_freeDCtx};
  if (context == nullptr) {
    return Error{"Could not allocate a ZSTD decompression context",
                 ErrorCode::ZstdFailure};
  }
  // By default, the decompressor rejects frames with a window larger than
  // `2^27` bytes to limit its memory usage. Allow the largest window, because
  // the compressor chose the window such that it covers the reference (see
  // `compressWithReference`).
  if (auto error =
          toError(ZSTD_DCtx_setParameter(
                      context.get(), ZSTD_d_windowLogMax,
                      ZSTD_dParam_getBounds(ZSTD_d_windowLogMax).upperBound),
                  "Setting the maximal ZSTD window failed")) {
    return std::move(error).value();
  }
  // Use the `reference` as the prefix dictionary for the next frame only (it
  // is not copied, and has to be the same as during compression).
  if (auto error = toError(ZSTD_DCtx_refPrefix(context.get(), reference.data(),
                                               reference.size()),
                           "Setting the ZSTD reference failed")) {
    return std::move(error).value();
  }
  const size_t size = ZSTD_decompressDCtx(context.get(), out.data(), out.size(),
                                          compressed.data(), compressed.size());
  if (auto error =
          toError(size, "ZSTD decompression with a reference failed")) {
    return std::move(error).value();
  }
  return size;
}

}  // namespace sectioned_zstd
