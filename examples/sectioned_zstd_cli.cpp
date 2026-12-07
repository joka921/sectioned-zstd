// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

// A command-line tool for sectioned ZSTD frames and diffs (see `usage` below).
// It is also an example of the complete API.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "sectioned_zstd/SectionedDiff.h"
#include "sectioned_zstd/SectionedFrame.h"

namespace {

using namespace sectioned_zstd;
using Bytes = std::vector<char>;

constexpr const char* usage = R"(Usage:
  sectioned-zstd compress <input> <output> [options]
      Compress <input> as a sectioned ZSTD frame. Options:
        --level <n>         the ZSTD compression level (default: 3)
        --sections <sizes>  the comma-separated sizes of the sections, which
                            must add up to the size of the input
        --chunk <n>         sections of <n> bytes each (the last one may be
                            smaller)
        --auto <n>          automatic (content-defined) sections with an
                            average size of about <n> bytes (at least 4K);
                            with --sections, these are split further, except
                            for the ones whose size is prefixed by `=`
        --base <file>       a sectioned frame whose units are copied for
                            sections with the same content
      Without --sections, --chunk, and --auto, the input is a single section.
      Sizes may have the suffix K, M, or G (powers of 1024).
  sectioned-zstd decompress <input> <output>
      Decompress a sectioned (or any single-frame) ZSTD file.
  sectioned-zstd diff <base> <target> <output> [--level <n>]
      Compute the diff from the sectioned frame <base> to <target> (the
      patches are compressed with --level, default: 19).
  sectioned-zstd apply <base> <diff> <output>
      Apply a diff to its base.
  sectioned-zstd info <file>
      Describe a sectioned frame or a diff.
)";

// Print the `message` to stderr and exit with an error.
[[noreturn]] void fail(const std::string& message) {
  std::fprintf(stderr, "sectioned-zstd: %s\n", message.c_str());
  std::exit(1);
}

// Return the value of the `expected`, or exit with its error.
template <typename T>
T valueOrFail(Expected<T> expected) {
  if (!expected) {
    fail(std::string{toString(expected.error().code_)} + ": " +
         expected.error().message_);
  }
  return std::move(expected).value();
}

// Return the content of the file at `path`.
Bytes readFile(const std::string& path) {
  std::ifstream file{path, std::ios::binary};
  if (!file) {
    fail("cannot read " + path);
  }
  return Bytes{std::istreambuf_iterator<char>{file}, {}};
}

// Write `bytes` to the file at `path`.
void writeFile(const std::string& path, ConstBytes bytes) {
  std::ofstream file{path, std::ios::binary};
  file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!file) {
    fail("cannot write " + path);
  }
}

// Parse a non-negative integer, optionally with the suffix K, M, or G (powers
// of 1024).
uint64_t parseNumber(const std::string& text) {
  char* end = nullptr;
  auto value = std::strtoull(text.c_str(), &end, 10);
  const std::string suffix{end};
  int shift = 0;
  if (suffix == "K") {
    shift = 10;
  } else if (suffix == "M") {
    shift = 20;
  } else if (suffix == "G") {
    shift = 30;
  } else if (!suffix.empty()) {
    fail("invalid number: " + text);
  }
  if (text.empty() || end == text.c_str() ||
      (value << shift) >> shift != value) {
    fail("invalid number: " + text);
  }
  return value << shift;
}

// The options and positional arguments of a command line.
struct Arguments {
  std::vector<std::string> positional_;
  std::optional<int> level_;
  std::optional<std::string> sections_;
  std::optional<uint64_t> chunk_;
  std::optional<uint64_t> auto_;
  std::optional<std::string> base_;
};

// Parse the arguments after the command.
Arguments parseArguments(int argc, char** argv) {
  Arguments result;
  for (int i = 2; i < argc; ++i) {
    std::string argument = argv[i];
    auto value = [&i, argc, argv, &argument]() -> std::string {
      if (i + 1 >= argc) {
        fail("missing value for " + argument);
      }
      return argv[++i];
    };
    if (argument == "--level") {
      result.level_ = std::atoi(value().c_str());
    } else if (argument == "--sections") {
      result.sections_ = value();
    } else if (argument == "--chunk") {
      result.chunk_ = parseNumber(value());
    } else if (argument == "--auto") {
      result.auto_ = parseNumber(value());
    } else if (argument == "--base") {
      result.base_ = value();
    } else if (argument.rfind("--", 0) == 0) {
      fail("unknown option " + argument);
    } else {
      result.positional_.push_back(argument);
    }
  }
  return result;
}

// Return the fixed sections of `--sections`: a size prefixed by `=` is not
// split by `--auto` (see `FixedSection`).
std::vector<FixedSection> fixedSections(const std::string& sections) {
  std::vector<FixedSection> result;
  std::stringstream stream{sections};
  std::string part;
  while (std::getline(stream, part, ',')) {
    const bool keep = !part.empty() && part.front() == '=';
    result.push_back(
        FixedSection{parseNumber(keep ? part.substr(1) : part), !keep});
  }
  return result;
}

// Return the section sizes for an input of `size` bytes.
std::vector<uint64_t> sectionSizes(const Arguments& arguments, uint64_t size) {
  std::vector<uint64_t> result;
  if (arguments.sections_.has_value()) {
    for (const auto& section : fixedSections(arguments.sections_.value())) {
      result.push_back(section.size_);
    }
  } else if (arguments.chunk_.has_value()) {
    if (arguments.chunk_.value() == 0) {
      fail("the chunk size must be positive");
    }
    for (uint64_t begin = 0; begin < size; begin += arguments.chunk_.value()) {
      result.push_back(std::min(arguments.chunk_.value(), size - begin));
    }
  } else {
    result.push_back(size);
  }
  return result;
}

// Print the index of a sectioned frame.
void printFrame(const SectionedFrame& frame, size_t compressedSize) {
  std::printf(
      "Sectioned ZSTD frame: %llu bytes (decompressed), %zu bytes "
      "(compressed), level %d, %zu sections in %zu units\n",
      static_cast<unsigned long long>(frame.sectionBegin(frame.numSections())),
      compressedSize, frame.index().compressionLevel_, frame.numSections(),
      frame.numUnits());
  for (size_t u = 0; u < frame.numUnits(); ++u) {
    const auto& unit = frame.unit(u);
    std::printf("  unit %zu: %zu compressed bytes%s\n", u,
                frame.unitBlocks(u).size(),
                unit.endsInStartState_ ? "" : " (does not end in start state)");
    for (size_t i = frame.firstSectionOfUnit(u);
         i < frame.firstSectionOfUnit(u + 1); ++i) {
      std::printf("    section %zu: %llu bytes, SHA-256 %s\n", i,
                  static_cast<unsigned long long>(frame.section(i).size_),
                  toHex(frame.section(i).hash_).c_str());
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fputs(usage, stderr);
    return 1;
  }
  const std::string command = argv[1];
  auto arguments = parseArguments(argc, argv);
  const auto& files = arguments.positional_;
  auto expectFiles = [&files](size_t n) {
    if (files.size() != n) {
      std::fputs(usage, stderr);
      std::exit(1);
    }
  };

  if (command == "compress") {
    expectFiles(2);
    auto input = readFile(files[0]);
    Bytes baseBytes;
    std::optional<SectionedFrame> base;
    if (arguments.base_.has_value()) {
      baseBytes = readFile(arguments.base_.value());
      base = valueOrFail(SectionedFrame::read(baseBytes));
    }
    const int level = arguments.level_.value_or(3);
    const SectionedFrame* reusableBase =
        base.has_value() ? &base.value() : nullptr;
    auto sizes = sectionSizes(arguments, input.size());
    std::vector<FixedSection> fixed;
    if (arguments.sections_.has_value()) {
      fixed = fixedSections(arguments.sections_.value());
    } else {
      for (uint64_t size : sizes) {
        fixed.push_back(FixedSection{size, true});
      }
    }
    auto compressed = valueOrFail(
        arguments.auto_.has_value()
            ? compressWithAutomaticSections(
                  input, ChunkingOptions{arguments.auto_.value()}, level,
                  reusableBase, Span<const FixedSection>{fixed})
            : compressSectioned(input, sizes, level, reusableBase));
    writeFile(files[1], compressed);
  } else if (command == "decompress") {
    expectFiles(2);
    writeFile(files[1], valueOrFail(decompressAll(readFile(files[0]))));
  } else if (command == "diff") {
    expectFiles(3);
    auto diff = valueOrFail(
        computeDiff(readFile(files[0]), readFile(files[1]),
                    arguments.level_.value_or(defaultPatchCompressionLevel)));
    writeFile(files[2], diff);
    std::printf("%s\n", valueOrFail(describeDiff(diff)).toString().c_str());
  } else if (command == "apply") {
    expectFiles(3);
    writeFile(files[2],
              valueOrFail(applyDiff(readFile(files[0]), readFile(files[1]))));
  } else if (command == "info") {
    expectFiles(1);
    auto bytes = readFile(files[0]);
    if (isSectionedDiff(bytes)) {
      std::printf("%s\n", valueOrFail(describeDiff(bytes)).toString().c_str());
    } else {
      printFrame(valueOrFail(SectionedFrame::read(bytes)), bytes.size());
    }
  } else {
    std::fputs(usage, stderr);
    return 1;
  }
  return 0;
}
