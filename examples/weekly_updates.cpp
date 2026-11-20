// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// The use case of sectioned-zstd: a producer publishes a new version of a
// large compressed blob every week, and consumers update their copy by
// applying a small diff. Applying the diff copies the compressed form of the
// unchanged sections, so the consumer only decompresses and compresses the
// changed sections.
//
// Usage: weekly_updates [numWeeks] [numDictionaryValues]

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"

namespace {

using namespace sectioned_zstd;
using Bytes = std::vector<char>;

// Append the little-endian bytes of `value` to `out`.
void append(Bytes& out, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>(value >> (8 * i)));
  }
}

// The content of the blob: a large dictionary that rarely changes and a
// payload that changes every week, both arrays of 64-bit integers.
struct Content {
  std::vector<uint64_t> dictionary_;
  std::vector<uint64_t> payload_;

  // Return the bytes of the blob and the sizes of its two sections.
  std::pair<Bytes, std::vector<uint64_t>> serialize() const {
    Bytes bytes;
    for (uint64_t value : dictionary_) {
      append(bytes, value);
    }
    // NOTE: A sorted array of 64-bit integers never repeats with a period of 4
    // bytes, so its compressed form cannot end in the start state of the
    // decoder, and it would be merged with the next section into one unit (see
    // "Limitations" in `README.md`). Two zero integers at the end of the
    // section fix that.
    append(bytes, 0);
    append(bytes, 0);
    const uint64_t dictionarySize = bytes.size();
    for (uint64_t value : payload_) {
      append(bytes, value);
    }
    return {bytes, {dictionarySize, bytes.size() - dictionarySize}};
  }
};

// Return the time since `start` in milliseconds.
double millisecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now() - start)
      .count();
}

// Print the `error` and exit.
[[noreturn]] void fail(const Error& error) {
  std::fprintf(stderr, "error: %s\n", error.message_.c_str());
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  const int numWeeks = argc > 1 ? std::atoi(argv[1]) : 4;
  const uint64_t numValues =
      argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 4'000'000;
  std::mt19937_64 generator{1};
  Content content;
  uint64_t value = 0;
  for (uint64_t i = 0; i < numValues; ++i) {
    value += 1 + generator() % 8;
    content.dictionary_.push_back(value);
  }
  for (uint64_t i = 0; i < numValues / 2; ++i) {
    content.payload_.push_back(content.dictionary_[generator() % numValues]);
  }

  // Week 0: the consumer downloads the complete blob.
  auto [bytes, sizes] = content.serialize();
  auto published = compressSectioned(bytes, sizes, 3);
  if (!published) {
    fail(published.error());
  }
  Bytes consumerBlob = *published;
  std::printf("week 0: blob of %zu MB (%zu MB compressed)\n",
              bytes.size() >> 20, published->size() >> 20);

  for (int week = 1; week <= numWeeks; ++week) {
    // The payload changes every week, the dictionary every other week.
    for (int i = 0; i < 100; ++i) {
      auto& values =
          (week % 2 == 0 && i < 10) ? content.dictionary_ : content.payload_;
      values.insert(values.begin() + generator() % values.size(), generator());
      values.erase(values.begin() + generator() % values.size());
    }

    // The producer compresses the new version (reusing the unchanged units of
    // the previous version) and computes the diff.
    auto previous = SectionedFrame::read(*published);
    auto [newBytes, newSizes] = content.serialize();
    auto start = std::chrono::steady_clock::now();
    auto next = compressSectioned(newBytes, newSizes, 3, &previous.value());
    if (!next) {
      fail(next.error());
    }
    auto diff = computeDiff(*published, *next);
    if (!diff) {
      fail(diff.error());
    }
    const double produceTime = millisecondsSince(start);

    // The consumer applies the diff.
    start = std::chrono::steady_clock::now();
    auto applied = applyDiff(consumerBlob, *diff);
    if (!applied) {
      fail(applied.error());
    }
    const double applyTime = millisecondsSince(start);

    // For comparison: a consumer that gets the new content in some other way
    // has to compress all of it.
    start = std::chrono::steady_clock::now();
    auto recompressed = compressSectioned(newBytes, newSizes, 3);
    const double recompressTime = millisecondsSince(start);
    consumerBlob = std::move(*applied);
    published = std::move(next);

    std::printf("week %d: %s\n", week, describeDiff(*diff)->toString().c_str());
    std::printf(
        "        producer %.0f ms, consumer %.0f ms (compressing everything: "
        "%.0f ms), result %s the producer's blob\n",
        produceTime, applyTime, recompressTime,
        consumerBlob == *published && *recompressed == *published
            ? "equals"
            : "DIFFERS FROM");
  }
  return 0;
}
