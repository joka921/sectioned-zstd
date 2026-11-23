// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// Evaluate automatic sections (see `Chunking.h`) on your own data: simulate a
// new version of a file with random insertions and deletions, and report for
// different average section sizes the compression overhead, the size of the
// diff, and the time to apply it, compared to a single section and to
// compressing everything with ZSTD.
//
// Usage: evaluate_sections <file | --synthetic> [numEdits] [editSize] [level]
//
//   <file>         the data (for example, the content of an existing blob)
//   --synthetic    use 4 MB of generated binary data instead
//   numEdits       the number of random insertions and deletions (default 10)
//   editSize       edits insert or delete 1 to 4 times this many bytes, at
//                  positions that are multiples of it (default 8, which suits
//                  arrays of 64-bit integers)
//   level          the ZSTD compression level (default 3)

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"

namespace {

using namespace sectioned_zstd;
using Bytes = std::vector<char>;
using Clock = std::chrono::steady_clock;

// Return the value of the `expected`, or exit with its error.
template <typename T>
T valueOrFail(Expected<T> expected) {
  if (!expected) {
    std::fprintf(stderr, "error: %s\n", expected.error().message_.c_str());
    std::exit(1);
  }
  return std::move(expected).value();
}

// Return the time since `start` in milliseconds.
double millisecondsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

// Return the minimal time of three calls to `function` in milliseconds.
template <typename Function>
double minimalMilliseconds(Function function) {
  double result = 1e300;
  for (int i = 0; i < 3; ++i) {
    auto start = Clock::now();
    function();
    result = std::min(result, millisecondsSince(start));
  }
  return result;
}

// Return 4 MB of binary data: small integers in 64 bits, mixed with text.
Bytes syntheticData() {
  std::mt19937_64 generator{42};
  Bytes result;
  while (result.size() < 4'000'000) {
    uint64_t value = generator() % 1'000'000;
    for (int i = 0; i < 8; ++i) {
      result.push_back(static_cast<char>(value >> (8 * i)));
    }
    if (generator() % 16 == 0) {
      auto word = "word" + std::to_string(generator() % 1000);
      result.insert(result.end(), word.begin(), word.end());
    }
  }
  return result;
}

// Return a copy of `data` with `numEdits` random insertions and deletions of
// 1 to 4 times `editSize` bytes, at positions that are multiples of
// `editSize`.
Bytes edit(const Bytes& data, size_t numEdits, size_t editSize) {
  std::mt19937_64 generator{7};
  Bytes result = data;
  for (size_t i = 0; i < numEdits && result.size() > 8 * editSize; ++i) {
    const size_t length = editSize * (1 + generator() % 4);
    const size_t position =
        (generator() % ((result.size() - length) / editSize)) * editSize;
    auto begin = result.begin() + static_cast<ptrdiff_t>(position);
    if (generator() % 2 == 0) {
      // Insert a slightly modified copy of the data at the position.
      Bytes inserted(begin, begin + static_cast<ptrdiff_t>(length));
      for (auto& byte : inserted) {
        byte = static_cast<char>(byte ^ 1);
      }
      result.insert(begin, inserted.begin(), inserted.end());
    } else {
      result.erase(begin, begin + static_cast<ptrdiff_t>(length));
    }
  }
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "Usage: %s <file | --synthetic> [numEdits] [editSize] "
                 "[level]\n",
                 argv[0]);
    return 1;
  }
  const std::string input = argv[1];
  const size_t numEdits = argc > 2 ? std::stoul(argv[2]) : 10;
  const size_t editSize = argc > 3 ? std::max(std::stoul(argv[3]), 1ul) : 8;
  const int level = argc > 4 ? std::stoi(argv[4]) : 3;
  Bytes data;
  if (input == "--synthetic") {
    data = syntheticData();
  } else {
    std::ifstream file{input, std::ios::binary};
    if (!file) {
      std::fprintf(stderr, "error: cannot read %s\n", input.c_str());
      return 1;
    }
    data.assign(std::istreambuf_iterator<char>{file}, {});
  }
  const Bytes edited = edit(data, numEdits, editSize);

  // The baseline: compress (and decompress) the new version with ZSTD.
  Bytes plain(ZSTD_compressBound(edited.size()));
  const double plainMs = minimalMilliseconds([&plain, &edited, level]() {
    plain.resize(ZSTD_compressBound(edited.size()));
    plain.resize(ZSTD_compress(plain.data(), plain.size(), edited.data(),
                               edited.size(), level));
  });
  std::printf(
      "%zu bytes, %zu edits, level %d. ZSTD: %zu bytes, compressing "
      "everything takes %.0f ms\n\n",
      edited.size(), numEdits, level, plain.size(), plainMs);
  std::printf("%-9s %8s %6s %9s %10s %8s %8s %7s %9s\n", "sections", "count",
              "units", "overhead", "diff", "patches", "copied", "apply",
              "producer");

  for (uint64_t averageSize :
       {0ul, 16ul << 10, 64ul << 10, 256ul << 10, 1ul << 20}) {
    // An average size of 0 means a single section.
    auto compress = [averageSize, level](const Bytes& content,
                                         const SectionedFrame* base) {
      if (averageSize == 0) {
        return valueOrFail(compressSectioned(
            content, std::vector<uint64_t>{content.size()}, level, base));
      }
      return valueOrFail(compressWithAutomaticSections(
          content, ChunkingOptions{averageSize}, level, base));
    };
    const Bytes base = compress(data, nullptr);
    const auto baseFrame = valueOrFail(SectionedFrame::read(base));
    // The producer compresses the new version (reusing the units of the base)
    // and computes the diff.
    auto start = Clock::now();
    const Bytes target = compress(edited, &baseFrame);
    const Bytes diff = valueOrFail(computeDiff(base, target));
    const double producerMs = millisecondsSince(start);
    // The consumer applies the diff.
    Bytes applied;
    const double applyMs = minimalMilliseconds([&applied, &base, &diff]() {
      applied = valueOrFail(applyDiff(base, diff));
    });
    if (applied != target) {
      std::fprintf(stderr, "error: the applied diff differs from the target\n");
      return 1;
    }
    const auto frame = valueOrFail(SectionedFrame::read(target));
    const auto summary = valueOrFail(describeDiff(diff));
    const std::string name = averageSize == 0
                                 ? "single"
                                 : std::to_string(averageSize >> 10) + " KiB";
    std::printf(
        "%-9s %8zu %6zu %+8.2f%% %10zu %8zu %7.1f%% %4.0f ms %6.0f ms\n",
        name.c_str(), frame.numSections(), frame.numUnits(),
        100.0 * (static_cast<double>(target.size()) /
                     static_cast<double>(plain.size()) -
                 1),
        diff.size(), static_cast<size_t>(summary.numPatches_),
        100.0 * static_cast<double>(summary.copiedBytes_) /
            static_cast<double>(std::max<uint64_t>(summary.targetSize_, 1)),
        applyMs, producerMs);
  }
  return 0;
}
