// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_CONTENTHASH_H
#define SECTIONED_ZSTD_CONTENTHASH_H

#include <array>
#include <cstdint>
#include <string>

#include "sectioned_zstd/Span.h"

namespace sectioned_zstd {

// The SHA-256 hash of the (decompressed) content of a section. Sections with
// equal hashes (and sizes) are treated as equal, which is what allows copying
// the compressed form of a section without decompressing it (see
// `SectionedFrame.h`). A cryptographic hash makes accidental (and deliberate)
// collisions practically impossible.
using ContentHash = std::array<char, 32>;

// Return the SHA-256 hash of `content` (FIPS 180-4). The implementation is
// self-contained, so the library does not depend on a cryptography library.
ContentHash hashOfContent(ConstBytes content);

// Return the hash as 64 lowercase hexadecimal digits (for messages and tests).
std::string toHex(const ContentHash& hash);

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_CONTENTHASH_H
