// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include "sectioned_zstd/ContentHash.h"

#include <cstring>

#include "sectioned_zstd/detail/Sha256.h"

#if (defined(__x86_64__) || defined(__i386__)) && \
    (defined(__GNUC__) || defined(__clang__))
#define SECTIONED_ZSTD_HAS_SHA_NI 1
#include <cpuid.h>
#include <immintrin.h>
#else
#define SECTIONED_ZSTD_HAS_SHA_NI 0
#endif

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
// Process one 64-byte `block` of the (padded) message.
void processBlockPortable(detail::Sha256State& state,
                          const unsigned char* block) {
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
  auto [a, b, c, d, e, f, g, h] = state;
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
    state[i] += added[i];
  }
}

#if SECTIONED_ZSTD_HAS_SHA_NI
// Return true iff the processor supports the SHA extensions and the SSE4.1
// instructions that `sha256BlocksWithExtensions` uses (SSSE3 is implied by
// SSE4.1).
bool cpuSupportsShaNi() {
  unsigned int eax = 0;
  unsigned int ebx = 0;
  unsigned int ecx = 0;
  unsigned int edx = 0;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || (ecx & bit_SSE4_1) == 0) {
    return false;
  }
  if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
    return false;
  }
  // The SHA extensions are bit 29 of EBX of the leaf 7.
  return (ebx & (1u << 29)) != 0;
}
#endif

}  // namespace

namespace detail {

// _____________________________________________________________________________
void sha256BlocksPortable(Sha256State& state, const unsigned char* blocks,
                          size_t numBlocks) {
  for (size_t i = 0; i < numBlocks; ++i) {
    processBlockPortable(state, blocks + 64 * i);
  }
}

// _____________________________________________________________________________
bool hasSha256Extensions() {
#if SECTIONED_ZSTD_HAS_SHA_NI
  static const bool result = cpuSupportsShaNi();
  return result;
#else
  return false;
#endif
}

#if SECTIONED_ZSTD_HAS_SHA_NI
// _____________________________________________________________________________
// The SHA-NI instructions keep the state in two registers in the order
// `ABEF` and `CDGH` (the words `a` to `h` from the most to the least
// significant lane), and process four rounds with a pair of
// `_mm_sha256rnds2_epu32`. The message schedule is computed four words at a
// time with `_mm_sha256msg1_epu32` and `_mm_sha256msg2_epu32`.
__attribute__((target("sha,sse4.1"))) void sha256BlocksWithExtensions(
    Sha256State& state, const unsigned char* blocks, size_t numBlocks) {
  // Swap the bytes of each 32-bit word (the message words are big-endian).
  const __m128i byteSwap =
      _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
  // Convert the state from `ABCD` and `EFGH` to `ABEF` and `CDGH`.
  __m128i dcba = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[0]));
  __m128i hgfe = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[4]));
  __m128i cdab = _mm_shuffle_epi32(dcba, 0xB1);
  __m128i efgh = _mm_shuffle_epi32(hgfe, 0x1B);
  __m128i abef = _mm_alignr_epi8(cdab, efgh, 8);
  __m128i cdgh = _mm_blend_epi16(efgh, cdab, 0xF0);
  for (size_t block = 0; block < numBlocks; ++block) {
    const unsigned char* data = blocks + 64 * block;
    const __m128i abefBefore = abef;
    const __m128i cdghBefore = cdgh;
    // The last four groups of four message words.
    __m128i w[4];
    for (int group = 0; group < 16; ++group) {
      __m128i& current = w[group % 4];
      if (group < 4) {
        current = _mm_shuffle_epi8(
            _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(data + 16 * group)),
            byteSwap);
      } else {
        // `w[t] = sigma1(w[t-2]) + w[t-7] + sigma0(w[t-15]) + w[t-16]`, where
        // `current` still holds the words `t-16` to `t-13`.
        __m128i next = _mm_sha256msg1_epu32(current, w[(group + 1) % 4]);
        next = _mm_add_epi32(
            next, _mm_alignr_epi8(w[(group + 3) % 4], w[(group + 2) % 4], 4));
        current = _mm_sha256msg2_epu32(next, w[(group + 3) % 4]);
      }
      __m128i message = _mm_add_epi32(
          current, _mm_loadu_si128(reinterpret_cast<const __m128i*>(
                       &roundConstants[4 * group])));
      cdgh = _mm_sha256rnds2_epu32(cdgh, abef, message);
      message = _mm_shuffle_epi32(message, 0x0E);
      abef = _mm_sha256rnds2_epu32(abef, cdgh, message);
    }
    abef = _mm_add_epi32(abef, abefBefore);
    cdgh = _mm_add_epi32(cdgh, cdghBefore);
  }
  // Convert the state back to `ABCD` and `EFGH`.
  __m128i feba = _mm_shuffle_epi32(abef, 0x1B);
  __m128i dchg = _mm_shuffle_epi32(cdgh, 0xB1);
  dcba = _mm_blend_epi16(feba, dchg, 0xF0);
  hgfe = _mm_alignr_epi8(dchg, feba, 8);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[0]), dcba);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[4]), hgfe);
}
#else
// _____________________________________________________________________________
void sha256BlocksWithExtensions(Sha256State& state, const unsigned char* blocks,
                                size_t numBlocks) {
  // Never called (see `hasSha256Extensions`), but stay correct anyway.
  sha256BlocksPortable(state, blocks, numBlocks);
}
#endif

// _____________________________________________________________________________
void sha256Blocks(Sha256State& state, const unsigned char* blocks,
                  size_t numBlocks) {
  if (hasSha256Extensions()) {
    sha256BlocksWithExtensions(state, blocks, numBlocks);
  } else {
    sha256BlocksPortable(state, blocks, numBlocks);
  }
}

}  // namespace detail

// _____________________________________________________________________________
ContentHash hashOfContent(ConstBytes content) {
  detail::Sha256State state = detail::sha256InitialState;
  const auto* bytes = reinterpret_cast<const unsigned char*>(content.data());
  const size_t numFullBlocks = content.size() / 64;
  detail::sha256Blocks(state, bytes, numFullBlocks);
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
  detail::sha256Blocks(state, tail.data(), tailSize / 64);
  // The hash is the concatenation of the eight words in big-endian order.
  ContentHash result;
  for (size_t i = 0; i < 8; ++i) {
    for (size_t j = 0; j < 4; ++j) {
      result[4 * i + j] = static_cast<char>((state[i] >> (24 - 8 * j)) & 0xFF);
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
