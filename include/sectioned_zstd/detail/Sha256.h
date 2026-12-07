// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_DETAIL_SHA256_H
#define SECTIONED_ZSTD_DETAIL_SHA256_H

#include <array>
#include <cstddef>
#include <cstdint>

// The compression function of SHA-256 (FIPS 180-4), which `hashOfContent` (see
// `ContentHash.h`) applies to the 64-byte blocks of the padded message. There
// are two implementations: a portable one, and one with the SHA extensions of
// x86 processors (SHA-NI), which is about five times faster and is used
// whenever the processor supports it. Both are exposed for the tests, which
// check that they give the same results.
namespace sectioned_zstd::detail {

// The eight 32-bit words of the state of SHA-256.
using Sha256State = std::array<uint32_t, 8>;

// The state before the first block.
constexpr Sha256State sha256InitialState{0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                         0xa54ff53a, 0x510e527f, 0x9b05688c,
                                         0x1f83d9ab, 0x5be0cd19};

// Process the `numBlocks` consecutive 64-byte blocks at `blocks`, with the
// portable implementation.
void sha256BlocksPortable(Sha256State& state, const unsigned char* blocks,
                          size_t numBlocks);

// Return true iff this build has the implementation with the SHA extensions,
// and the processor that runs it supports them.
bool hasSha256Extensions();

// Same as `sha256BlocksPortable`, but with the SHA extensions. Must only be
// called if `hasSha256Extensions()` is true.
void sha256BlocksWithExtensions(Sha256State& state, const unsigned char* blocks,
                                size_t numBlocks);

// Same as above, with the fastest implementation that the processor supports.
void sha256Blocks(Sha256State& state, const unsigned char* blocks,
                  size_t numBlocks);

}  // namespace sectioned_zstd::detail

#endif  // SECTIONED_ZSTD_DETAIL_SHA256_H
