// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/ContentHash.h"

#include <cstring>

namespace sectioned_zstd {

namespace {

// The round constants of SHA-256: the first 32 bits of the fractional parts of
// the cube roots of the first 64 primes.
constexpr std::array<uint32_t, 64> roundConstants{
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

// Rotate `x` right by `n` bits.
constexpr uint32_t rotateRight(uint32_t x, uint32_t n) {
  return (x >> n) | (x << (32 - n));
}

// The state of a SHA-256 computation: the eight 32-bit words of the hash,
// initialized with the first 32 bits of the fractional parts of the square
// roots of the first 8 primes.
struct State {
  std::array<uint32_t, 8> words_{0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                 0xa54ff53a, 0x510e527f, 0x9b05688c,
                                 0x1f83d9ab, 0x5be0cd19};

  // Process one 64-byte `block` of the (padded) message.
  void processBlock(const unsigned char* block) {
    // The message schedule: the 16 big-endian words of the block, extended to
    // 64 words.
    std::array<uint32_t, 64> w;
    for (size_t i = 0; i < 16; ++i) {
      w[i] = uint32_t{block[4 * i]} << 24 | uint32_t{block[4 * i + 1]} << 16 |
             uint32_t{block[4 * i + 2]} << 8 | uint32_t{block[4 * i + 3]};
    }
    for (size_t i = 16; i < 64; ++i) {
      uint32_t s0 = rotateRight(w[i - 15], 7) ^ rotateRight(w[i - 15], 18) ^
                    (w[i - 15] >> 3);
      uint32_t s1 = rotateRight(w[i - 2], 17) ^ rotateRight(w[i - 2], 19) ^
                    (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    // The 64 rounds of the compression function.
    auto [a, b, c, d, e, f, g, h] = words_;
    for (size_t i = 0; i < 64; ++i) {
      uint32_t s1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
      uint32_t choice = (e & f) ^ (~e & g);
      uint32_t temp1 = h + s1 + choice + roundConstants[i] + w[i];
      uint32_t s0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
      uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    std::array<uint32_t, 8> added{a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < 8; ++i) {
      words_[i] += added[i];
    }
  }
};

}  // namespace

// _____________________________________________________________________________
ContentHash hashOfContent(ConstBytes content) {
  State state;
  const auto* bytes = reinterpret_cast<const unsigned char*>(content.data());
  const size_t numFullBlocks = content.size() / 64;
  for (size_t i = 0; i < numFullBlocks; ++i) {
    state.processBlock(bytes + 64 * i);
  }
  // The padding: the remaining bytes, a single `1` bit, zeros, and the length
  // of the message in bits as a 64-bit big-endian integer, such that the total
  // length is a multiple of 64 bytes (one or two more blocks).
  std::array<unsigned char, 128> tail{};
  const size_t remaining = content.size() % 64;
  if (remaining > 0) {
    std::memcpy(tail.data(), bytes + 64 * numFullBlocks, remaining);
  }
  tail[remaining] = 0x80;
  const size_t tailSize = remaining + 1 + 8 <= 64 ? 64 : 128;
  const uint64_t numBits = uint64_t{content.size()} * 8;
  for (size_t i = 0; i < 8; ++i) {
    tail[tailSize - 1 - i] = static_cast<unsigned char>(numBits >> (8 * i));
  }
  for (size_t offset = 0; offset < tailSize; offset += 64) {
    state.processBlock(tail.data() + offset);
  }
  // The hash is the concatenation of the eight words in big-endian order.
  ContentHash result;
  for (size_t i = 0; i < 8; ++i) {
    for (size_t j = 0; j < 4; ++j) {
      result[4 * i + j] =
          static_cast<char>((state.words_[i] >> (24 - 8 * j)) & 0xFF);
    }
  }
  return result;
}

// _____________________________________________________________________________
std::string toHex(const ContentHash& hash) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  for (char c : hash) {
    auto byte = static_cast<unsigned char>(c);
    result.push_back(digits[byte >> 4]);
    result.push_back(digits[byte & 0xF]);
  }
  return result;
}

}  // namespace sectioned_zstd
