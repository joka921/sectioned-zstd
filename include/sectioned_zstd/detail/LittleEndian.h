// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_DETAIL_LITTLEENDIAN_H
#define SECTIONED_ZSTD_DETAIL_LITTLEENDIAN_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "sectioned_zstd/Span.h"
#include "sectioned_zstd/detail/Assert.h"

// Read and write little-endian integers, which are used by the ZSTD frame
// format (magic numbers, content sizes, 3-byte block headers, ...) and by the
// formats of this library. The bytes are assembled and taken apart explicitly,
// so the result does not depend on the byte order of the platform.
namespace sectioned_zstd::detail {

// Return the unsigned integer that is stored in the first `NumBytes` bytes of
// `bytes` in little-endian order (the least significant byte first). `bytes`
// has to contain at least `NumBytes` bytes.
template <size_t NumBytes>
uint64_t readLittleEndian(ConstBytes bytes) {
  static_assert(NumBytes >= 1 && NumBytes <= 8);
  SZ_ASSERT(bytes.size() >= NumBytes);
  uint64_t result = 0;
  for (size_t i = 0; i < NumBytes; ++i) {
    // Convert via `uint8_t`, because `char` may be signed, and a plain
    // conversion would sign-extend the bytes >= 128.
    result |= uint64_t{static_cast<uint8_t>(bytes[i])} << (8 * i);
  }
  return result;
}

// Append the lowest `NumBytes` bytes of `value` to `out` in little-endian order
// (the least significant byte first). `value` has to fit into `NumBytes`
// bytes.
template <size_t NumBytes>
void appendLittleEndian(std::vector<char>& out, uint64_t value) {
  static_assert(NumBytes >= 1 && NumBytes <= 8);
  if constexpr (NumBytes < 8) {
    SZ_ASSERT(value >> (8 * NumBytes) == 0);
  }
  for (size_t i = 0; i < NumBytes; ++i) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
  }
}

// Read little-endian integers and byte strings from the front of a byte
// sequence that may be too short (the reads then fail instead of reading out
// of bounds).
class ByteReader {
 private:
  ConstBytes rest_;

 public:
  explicit ByteReader(ConstBytes bytes) : rest_{bytes} {}

  // The number of bytes that have not been read yet.
  size_t remaining() const { return rest_.size(); }

  // Read a `NumBytes`-byte little-endian integer into `value`. Return false
  // (and leave `value` unchanged) if there are not enough bytes left.
  template <size_t NumBytes>
  bool read(uint64_t& value) {
    if (rest_.size() < NumBytes) {
      return false;
    }
    value = readLittleEndian<NumBytes>(rest_);
    rest_ = rest_.subspan(NumBytes);
    return true;
  }

  // Read the next `numBytes` bytes into `bytes`. Return false (and leave
  // `bytes` unchanged) if there are not enough bytes left.
  bool readBytes(size_t numBytes, ConstBytes& bytes) {
    if (rest_.size() < numBytes) {
      return false;
    }
    bytes = rest_.first(numBytes);
    rest_ = rest_.subspan(numBytes);
    return true;
  }
};

}  // namespace sectioned_zstd::detail

#endif  // SECTIONED_ZSTD_DETAIL_LITTLEENDIAN_H
