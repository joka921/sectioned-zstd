// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <random>
#include <string>
#include <utility>
#include <vector>

#include "sectioned_zstd/ContentHash.h"
#include "sectioned_zstd/detail/Sha256.h"

using namespace sectioned_zstd;

namespace {
// Return the SHA-256 hash of the `text` as hexadecimal digits.
std::string hashOf(const std::string& text) {
  return toHex(hashOfContent(text));
}
}  // namespace

// The test vectors of FIPS 180-4 (examples of the NIST).
TEST(ContentHash, nistTestVectors) {
  EXPECT_EQ(hashOf(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(hashOf("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(hashOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(hashOf(std::string(1'000'000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

// The lengths around the block size of 64 bytes, where the padding needs one or
// two additional blocks (the expected values were computed with Python's
// `hashlib`).
TEST(ContentHash, paddingBoundaries) {
  // The bytes `(7 * i + 3) % 256` for `i` in `[0, n)`.
  auto pattern = [](size_t n) {
    std::string result;
    for (size_t i = 0; i < n; ++i) {
      result.push_back(static_cast<char>((i * 7 + 3) % 256));
    }
    return result;
  };
  std::vector<std::pair<size_t, std::string>> expected{
      {0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
      {1, "084fed08b978af4d7d196a7446a86b58009e636b611db16211b65a9aadff29c5"},
      {55, "e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b"},
      {56, "4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27"},
      {63, "81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055"},
      {64, "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241"},
      {65, "aacca6ff74fdbb296d165a45cecfa04e5127bc008770fbbdd48006f2d2fae95e"},
      {119, "9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e"},
      {120, "7836b787757e95e58b3ca5aec90b1b004e8deba1e50e9675af9cabf1a13a04b5"},
      {1000,
       "1e9bc38cbf860b9ec31918b065f9b52476c549a782e0e7990bed8ce3868d2371"},
  };
  for (const auto& [n, hash] : expected) {
    EXPECT_EQ(hashOf(pattern(n)), hash) << n;
  }
}

// The implementation with the SHA extensions gives the same states as the
// portable one, for any number of blocks (the test is skipped if the processor
// does not support the extensions).
TEST(ContentHash, shaExtensionsMatchPortableImplementation) {
  using namespace sectioned_zstd::detail;
  if (!hasSha256Extensions()) {
    GTEST_SKIP() << "The processor does not support the SHA extensions";
  }
  std::mt19937_64 random{42};
  std::vector<unsigned char> data(64 * 100);
  for (auto& byte : data) {
    byte = static_cast<unsigned char>(random());
  }
  for (size_t numBlocks : {0, 1, 2, 3, 17, 100}) {
    Sha256State portable = sha256InitialState;
    Sha256State withExtensions = sha256InitialState;
    sha256BlocksPortable(portable, data.data(), numBlocks);
    sha256BlocksWithExtensions(withExtensions, data.data(), numBlocks);
    EXPECT_EQ(portable, withExtensions) << numBlocks;
    // `sha256Blocks` uses the extensions.
    Sha256State dispatched = sha256InitialState;
    sha256Blocks(dispatched, data.data(), numBlocks);
    EXPECT_EQ(dispatched, withExtensions) << numBlocks;
  }
  // Continue from a state that is not the initial one.
  Sha256State portable = sha256InitialState;
  sha256BlocksPortable(portable, data.data(), 5);
  Sha256State withExtensions = portable;
  sha256BlocksPortable(portable, data.data() + 64 * 5, 7);
  sha256BlocksWithExtensions(withExtensions, data.data() + 64 * 5, 7);
  EXPECT_EQ(portable, withExtensions);
}
